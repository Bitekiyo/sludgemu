// Lifted ray queries (see translate_rt.h): each liftable traversal region becomes one desktop inline ray
// query at its header block, which then goes straight to where the region exits. The region's live-outs
// get what the console traversal leaves in them, from the desktop query's committed hit: the hit distance,
// barycentrics, hit kind and pointers to the hit's instance and triangle nodes, stand-ins builds write into
// the title structures' memory (see SHADER_RT_NODE_BYTES in shader/translate.h); where it misses they keep
// their values, as the console traversal leaves them.
//
// Each desktop thread runs a console lane per half (two for wave64 programs on wave32 desktop waves), so
// each query has a desktop ray query object per half, allocated in the prologue (where it dominates every
// use) as DXIL requires.

#include "shader/translate_ir_internal.h"
#include "shader/translate_rt.h"

// D3D12_RAY_FLAG values.
#define RAY_FLAG_FORCE_OPAQUE 0x1u

// DXIL's COMMITTED_STATUS: COMMITTED_TRIANGLE_HIT.
#define COMMITTED_TRIANGLE_HIT 1u

static bool query_lifted(const IrTranslator& x, u32 q) {
    const RtAnalysis* rt = x.t.rt;
    return rt && q < rt->query_count && !rt->queries[q].failure[0] && rt->queries[q].loop != ~0u;
}

void ti_rt_redirect(IrTranslator& x) {
    const RtAnalysis* rt = x.t.rt;
    if (!rt)
        return;
    for (u32 q = 0; q < rt->query_count; q++) {
        if (!query_lifted(x, q))
            continue;
        Block& header = x.t.program.blocks[rt->queries[q].header];
        header.next[0] = (s32)rt->queries[q].exit;
        header.next[1] = -1;
    }
}

bool ti_rt_lifted_header(const IrTranslator& x, u32 block, u32* query) {
    const RtAnalysis* rt = x.t.rt;
    if (!rt)
        return false;
    for (u32 q = 0; q < rt->query_count; q++)
        if (query_lifted(x, q) && rt->queries[q].header == block) {
            *query = q;
            return true;
        }
    return false;
}

void ti_rt_prologue(IrTranslator& x) {
    const RtAnalysis* rt = x.t.rt;
    if (!rt)
        return;
    for (u32 q = 0; q < rt->query_count; q++) {
        if (!query_lifted(x, q))
            continue;
        // Any-hit code in the region isn't lifted yet: every triangle counts as opaque.
        for (u32 h = 0; h < x.t.lanes; h++)
            x.rt_query[q][h] = x.dx(DXOP_AllocateRayQuery, IR_VOID, x.k(RAY_FLAG_FORCE_OPAQUE));
    }
}

// A register read where the region starts (RegSet numbering), as a value of the half being emitted.
static IrVal input_value(IrTranslator& x, u32 reg) {
    return reg >= REG_VGPR(0) ? ti_vgpr_data(x, reg - REG_VGPR(0)) : ti_sgpr_data(x, reg);
}

static IrVal as_float(IrTranslator& x, IrVal v) {
    return ir_cast(x.m, IR_BITCAST, IR_F32, v);
}

static IrVal as_bits(IrTranslator& x, IrVal f) {
    return ir_cast(x.m, IR_BITCAST, IR_I32, f);
}

// The heap slot of the desktop structure the title's structure at address >> 8 `key` names (see
// SHADER_RT_TABLE_OFFSET): the first of the probed entries holding the key, else the empty structure's.
static IrVal structure_slot(IrTranslator& x, IrVal key) {
    IrVal view = x.k(SHADER_RT_EMPTY_VIEW);
    IrVal start = x.lshri(x.mul(key, x.k(SHADER_DIRECTORY_MISS_HASH)), 32 - SHADER_RT_TABLE_BITS);
    IrVal found = x.kbool(false);
    for (u32 p = 0; p < SHADER_RT_PROBES; p++) {
        IrVal entry = x.band(x.add(start, x.k(p)), x.k(SHADER_RT_TABLE_ENTRIES - 1));
        IrVal at = x.add(x.k(SHADER_RT_TABLE_OFFSET), x.shli(entry, 3));
        IrVal match = x.land(x.lnot(found), x.eq(ti_directory_dword(x, at), key));
        view = x.sel(match, ti_directory_dword(x, x.add(at, x.k(4))), view);
        found = x.lor(found, match);
    }
    // Directory dword 0: the heap slot of view 0.
    return x.add(ti_directory_dword(x, x.k(0)), view);
}

static DxilResource structure_shape() {
    DxilResource r = {};
    r.resource_class = DXIL_CLASS_SRV;
    r.kind = DXIL_KIND_RT_ACCELERATION_STRUCTURE;
    return r;
}

void ti_rt_emit(IrTranslator& x, u32 index) {
    Translator& t = x.t;
    const RtQuery& q = t.rt->queries[index];
    t.tags = t.block_entry[q.header];
    x.block = q.header;
    x.lazy_count = 0;
    x.lazy_vgpr_ok = false;
    for (u32 h = 0; h < t.lanes && !t.failed; h++) {
        t.half = h;
        IrVal live = ti_exec_cond(x);
        IrVal origin[3], direction[3];
        for (u32 k = 0; k < 3; k++) {
            origin[k] = as_float(x, input_value(x, q.origin[k]));
            direction[k] = as_float(x, input_value(x, q.direction[k]));
        }
        IrVal tmax = as_float(x, input_value(x, q.tmax));
        IrVal tmin =
            q.tmin_reg != 0xFFFF ? as_float(x, input_value(x, q.tmin_reg)) : ir_const_f32(x.m, q.tmin_value);
        IrVal mask = q.mask_reg != 0xFFFF ? x.band(input_value(x, q.mask_reg), x.k(0xFF)) : x.k(q.mask_value);
        IrVal key = input_value(x, q.tlas);
        IrVal structure = ti_heap_handle(x, structure_slot(x, key), structure_shape(), true);
        // Old values of the outputs, for the lanes that miss.
        IrVal old[RT_MAX_OUTPUTS];
        for (u32 o = 0; o < q.output_count; o++)
            old[o] = q.outputs[o].kind == RT_OUT_KEEP ? IR_NONE : ti_vgpr(x, q.outputs[o].reg - REG_VGPR(0));
        // What leaf pointers are made of: its bottom-level structure's nodes' address >> 8 (in the desktop
        // instance), geometry and primitive.
        bool leaf = false;
        for (u32 o = 0; o < q.output_count; o++)
            leaf |= q.outputs[o].kind == RT_OUT_LEAF;
        IrVar leaf_key = IR_NONE, leaf_geometry = IR_NONE, leaf_primitive = IR_NONE;
        if (leaf) {
            leaf_key = ir_var(x.m, IR_I32);
            leaf_geometry = ir_var(x.m, IR_I32);
            leaf_primitive = ir_var(x.m, IR_I32);
            ir_var_write(x.m, leaf_key, x.k(0));
            ir_var_write(x.m, leaf_geometry, x.k(0));
            ir_var_write(x.m, leaf_primitive, x.k(0));
        }
        // The query, for the lanes that run it; then what it committed, read only where it committed a
        // triangle (committed hit data is undefined otherwise, and drivers may read through null records).
        IrVar committed = ir_var(x.m, IR_I32);
        ir_var_write(x.m, committed, x.k(0));
        ti_begin_guard(x, live);
        IrVal rq = x.rt_query[index][h];
        IrVal args[12] = {rq,        structure, x.k(0),       mask,         origin[0],    origin[1],
                          origin[2], tmin,      direction[0], direction[1], direction[2], tmax};
        ir_dxop(x.m, DXOP_RayQuery_TraceRayInline, IR_VOID, args, 12);
        x.dx(DXOP_RayQuery_Proceed, IR_I1, rq);
        ir_var_write(
            x.m, committed,
            x.bool32(x.eq(x.dx(DXOP_RayQuery_CommittedStatus, IR_I32, rq), x.k(COMMITTED_TRIANGLE_HIT))));
        ti_end_guard(x);
        IrVal hit = x.ne(ir_var_read(x.m, committed), x.k(0));
        ti_begin_guard(x, hit);
        for (u32 o = 0; o < q.output_count; o++) {
            const RtOutput& out = q.outputs[o];
            IrVal v = IR_NONE;
            switch (out.kind) {
            case RT_OUT_KEEP:
            case RT_OUT_LEAF: // after the guard
                continue;
            case RT_OUT_T:
                v = as_bits(x, x.dx(DXOP_RayQuery_CommittedRayT, IR_F32, rq));
                break;
            case RT_OUT_INSTANCE:
                // Instance i's node is the (i + 1)th of SHADER_RT_INSTANCE_NODE_BYTES (pointer units: 8
                // bytes).
                v = x.bor(x.shli(x.add(x.dx(DXOP_RayQuery_CommittedInstanceIndex, IR_I32, rq), x.k(1)), 4),
                          x.k(SHADER_RT_INSTANCE_TYPE));
                break;
            case RT_OUT_BARY_I:
            case RT_OUT_BARY_J:
                v = as_bits(x, x.dx(DXOP_RayQuery_CommittedTriangleBarycentrics, IR_F32, rq,
                                    ir_const_i8(x.m, out.kind == RT_OUT_BARY_J ? 1 : 0)));
                break;
            case RT_OUT_HIT_KIND:
                v = x.sel(x.dx(DXOP_RayQuery_CommittedTriangleFrontFace, IR_I1, rq), x.k(0xFE), x.k(0xFF));
                break;
            }
            ir_var_write(x.m, x.vgpr_var[out.reg - REG_VGPR(0)][t.lanes == 2 ? h : 0], v);
        }
        if (leaf) {
            IrVal id = x.dx(DXOP_RayQuery_CommittedInstanceID, IR_I32, rq);
            IrVal high = x.dx(DXOP_RayQuery_CommittedInstanceContributionToHitGroupIndex, IR_I32, rq);
            ir_var_write(x.m, leaf_key, x.bor(x.band(id, x.k(0xFFFFFFu)), x.shli(high, 24)));
            ir_var_write(x.m, leaf_geometry, x.dx(DXOP_RayQuery_CommittedGeometryIndex, IR_I32, rq));
            ir_var_write(x.m, leaf_primitive, x.dx(DXOP_RayQuery_CommittedPrimitiveIndex, IR_I32, rq));
        }
        ti_end_guard(x);
        if (leaf) {
            // The triangle's node: its geometry's first one (the structure's table dword) plus the primitive.
            IrVal key = ir_var_read(x.m, leaf_key);
            IrVal lo = x.add(x.shli(key, 8),
                             x.add(x.shli(ir_var_read(x.m, leaf_geometry), 2), x.k(SHADER_RT_NODE_BYTES)));
            IrVal hi = x.add(x.lshri(key, 24), x.bool32(x.icmp(IR_ICMP_ULT, lo, x.shli(key, 8))));
            IrVal first;
            ti_directory_load(x, lo, hi, 1, hit, &first);
            IrVal pointer = x.shli(x.add(first, ir_var_read(x.m, leaf_primitive)), 3);
            for (u32 o = 0; o < q.output_count; o++)
                if (q.outputs[o].kind == RT_OUT_LEAF)
                    ir_var_write(x.m, x.vgpr_var[q.outputs[o].reg - REG_VGPR(0)][t.lanes == 2 ? h : 0],
                                 x.sel(hit, pointer, old[o]));
        }
    }
    t.half = 0;
}
