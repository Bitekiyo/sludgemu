// The DXIL writer (shader/dxil): shaders built by hand through the module builder, wrapped in our own
// containers, checked by dxil.dll's validator (zero errors), accepted by the Agility runtime with the
// BYPASS digest and with our retail hash, and run on the GPU:
//   - compute through a root UAV (createHandleFromBinding) and through ResourceDescriptorHeap
//     (createHandleFromHeap), both storing threadId.x * 3 + 1;
//   - compute with a root constant buffer, groupshared memory, atomics, a loop with phis, a switch and
//     a wave op, against the values the CPU computes;
//   - a vertex + pixel pair whose signatures link in a graphics pipeline.
// The retail hash is also compared with the digest dxil.dll writes (on a DXC-compiled shader and on
// ours). GPU parts are skipped without a shader model 6.6 device; validation without dxil.dll.

#include <string.h>
#include <windows.h>

#include <d3d12.h>
#include <ole2.h> // dxcapi.h needs COM types the lean Windows headers leave out
#include <dxcapi.h>

#include "shader/dxil/dxil_bitstream.h"
#include "shader/dxil/dxil_container.h"
#include "shader/dxil/dxil_module.h"
#include "shader/dxil/dxil_shader.h"
#include "test.h"

#define THREADS 64

// dx.op opcodes used here (DXIL.rst).
enum : u32 {
    OP_LOAD_INPUT = 4,
    OP_STORE_OUTPUT = 5,
    OP_CBUFFER_LOAD_LEGACY = 59,
    OP_BARRIER = 80,
    OP_THREAD_ID = 93,
    OP_FLAT_THREAD_ID_IN_GROUP = 96,
    OP_WAVE_READ_LANE_FIRST = 118,
    OP_RAW_BUFFER_STORE = 140,
    OP_ANNOTATE_HANDLE = 216,
    OP_CREATE_HANDLE_FROM_BINDING = 217,
    OP_CREATE_HANDLE_FROM_HEAP = 218,
};

#define READNONE (DXIL_ATTR_NOUNWIND | DXIL_ATTR_READNONE)
#define READONLY (DXIL_ATTR_NOUNWIND | DXIL_ATTR_READONLY)
#define WRITES   DXIL_ATTR_NOUNWIND

// The types and declarations a test shader uses.
struct Builder {
    DxilModule* m;
    DxilType v, i1, i8, i32, f32, handle;
};

static Builder builder_begin() {
    Builder b;
    b.m = dxil_module_create();
    b.v = dxil_type_void(b.m);
    b.i1 = dxil_type_int(b.m, 1);
    b.i8 = dxil_type_int(b.m, 8);
    b.i32 = dxil_type_int(b.m, 32);
    b.f32 = dxil_type_float(b.m, 32);
    b.handle = dxil_type_named(b.m, DXIL_TYPE_HANDLE);
    return b;
}

static DxilValue declare(Builder& b, const char* name, u32 attrs, DxilType result, const DxilType* params,
                         u32 count) {
    return dxil_function_declare(b.m, name, dxil_type_function(b.m, result, params, count), attrs);
}

// dx.op call with the opcode constant first.
static DxilValue op(Builder& b, DxilValue fn, u32 opcode, const DxilValue* args, u32 count) {
    DxilValue all[16];
    all[0] = dxil_const_i32(b.m, opcode);
    for (u32 i = 0; i < count; i++)
        all[i + 1] = args[i];
    return dxil_call(b.m, fn, all, count + 1);
}

static DxilValue c32(Builder& b, u32 v) {
    return dxil_const_i32(b.m, v);
}

// The raw UAV handle: from the root binding u0 space0, or from heap slot 0.
static DxilValue raw_uav_handle(Builder& b, const DxilResource& uav, bool from_heap) {
    DxilType props_type = dxil_type_named(b.m, DXIL_TYPE_RESPROPS);
    DxilType annotate_params[3] = {b.i32, b.handle, props_type};
    DxilValue annotate = declare(b, "dx.op.annotateHandle", READNONE, b.handle, annotate_params, 3);
    DxilValue h;
    if (from_heap) {
        DxilType params[4] = {b.i32, b.i32, b.i1, b.i1};
        DxilValue create = declare(b, "dx.op.createHandleFromHeap", READNONE, b.handle, params, 4);
        DxilValue args[3] = {c32(b, 0), dxil_const_i1(b.m, false), dxil_const_i1(b.m, false)};
        h = op(b, create, OP_CREATE_HANDLE_FROM_HEAP, args, 3);
    } else {
        DxilType params[4] = {b.i32, dxil_type_named(b.m, DXIL_TYPE_RESBIND), b.i32, b.i1};
        DxilValue create = declare(b, "dx.op.createHandleFromBinding", READNONE, b.handle, params, 4);
        DxilValue args[3] = {dxil_resource_bind(b.m, uav), c32(b, 0), dxil_const_i1(b.m, false)};
        h = op(b, create, OP_CREATE_HANDLE_FROM_BINDING, args, 3);
    }
    DxilValue args[2] = {h, dxil_resource_properties(b.m, uav)};
    return op(b, annotate, OP_ANNOTATE_HANDLE, args, 2);
}

static DxilValue thread_id_x(Builder& b) {
    DxilType params[2] = {b.i32, b.i32};
    DxilValue fn = declare(b, "dx.op.threadId.i32", READNONE, b.i32, params, 2);
    DxilValue zero = c32(b, 0);
    return op(b, fn, OP_THREAD_ID, &zero, 1);
}

// rawBufferStore of one dword at byte `offset`.
static void store_dword(Builder& b, DxilValue handle, DxilValue offset, DxilValue value) {
    DxilType params[10] = {b.i32, b.handle, b.i32, b.i32, b.i32, b.i32, b.i32, b.i32, b.i8, b.i32};
    DxilValue fn = declare(b, "dx.op.rawBufferStore.i32", WRITES, b.v, params, 10);
    DxilValue undef = dxil_const_undef(b.m, b.i32);
    DxilValue args[9] = {handle, offset, undef, value, undef, undef, undef, dxil_const_i8(b.m, 1), c32(b, 4)};
    op(b, fn, OP_RAW_BUFFER_STORE, args, 9);
}

static DxilResource raw_uav_u0() {
    DxilResource r = {};
    r.resource_class = DXIL_CLASS_UAV;
    r.kind = DXIL_KIND_RAW_BUFFER;
    r.count = 1;
    return r;
}

// Program A/B: out[tid] = tid * 3 + 1 through a root UAV or a heap UAV.
static bool build_store_cs(bool from_heap, DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilValue main = dxil_function_define(b.m, "main");
    DxilResource uav = raw_uav_u0();
    DxilValue h = raw_uav_handle(b, uav, from_heap);
    DxilValue tid = thread_id_x(b);
    DxilValue value = dxil_binop(b.m, DXIL_ADD, dxil_binop(b.m, DXIL_MUL, tid, c32(b, 3)), c32(b, 1));
    store_dword(b, h, dxil_binop(b.m, DXIL_SHL, tid, c32(b, 2)), value);
    dxil_ret(b.m);

    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_COMPUTE;
    d.sm_minor = 6;
    d.numthreads[0] = THREADS;
    d.numthreads[1] = d.numthreads[2] = 1;
    if (from_heap) {
        d.flags = DXIL_FLAG_RESOURCE_HEAP;
    } else {
        d.flags = DXIL_FLAG_RAW_STRUCTURED_BUFFERS;
        d.resources = &uav;
        d.resource_count = 1;
    }
    char error[256] = "";
    bool ok = dxil_build_shader(b.m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the %s store shader: %s\n", from_heap ? "heap" : "root", error);
    dxil_module_destroy(b.m);
    return ok;
}

// Program F: the same stores computed in native 16-bit integers: out[tid] = zext(i16(tid) * 3) + 1.
static bool build_store16_cs(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilModule* m = b.m;
    DxilType i16 = dxil_type_int(m, 16);
    DxilValue main = dxil_function_define(m, "main");
    DxilResource uav = raw_uav_u0();
    DxilValue h = raw_uav_handle(b, uav, false);
    DxilValue tid = thread_id_x(b);
    DxilValue narrow = dxil_binop(m, DXIL_MUL, dxil_cast(m, DXIL_TRUNC, i16, tid), dxil_const_int(m, i16, 3));
    DxilValue value = dxil_binop(m, DXIL_ADD, dxil_cast(m, DXIL_ZEXT, b.i32, narrow), c32(b, 1));
    store_dword(b, h, dxil_binop(m, DXIL_SHL, tid, c32(b, 2)), value);
    dxil_ret(m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_COMPUTE;
    d.sm_minor = 6;
    d.flags = DXIL_FLAG_RAW_STRUCTURED_BUFFERS | DXIL_FLAG_LOW_PRECISION | DXIL_FLAG_NATIVE_LOW_PRECISION;
    d.numthreads[0] = THREADS;
    d.numthreads[1] = d.numthreads[2] = 1;
    d.resources = &uav;
    d.resource_count = 1;
    char error[256] = "";
    bool ok = dxil_build_shader(m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the 16-bit store shader: %s\n", error);
    dxil_module_destroy(m);
    return ok;
}

// --- vertex + pixel pair ---------------------------------------------------------------------------------

static const DxilSigElement k_vs_inputs[] = {
    {"POSITION", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_F32, DXIL_INTERP_UNDEFINED, 1, 4, 0, 0, 0},
    {"SV_VertexID", 0, DXIL_SEM_VERTEX_ID, DXIL_COMP_U32, DXIL_INTERP_UNDEFINED, 1, 1, 1, 0, 0},
};
// The VS outputs and the PS inputs: the same layout on both sides, as the translator will generate.
static const DxilSigElement k_varyings[] = {
    {"SV_Position", 0, DXIL_SEM_POSITION, DXIL_COMP_F32, DXIL_INTERP_LINEAR_NOPERSPECTIVE, 1, 4, 0, 0, 0},
    {"TEXCOORD", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_F32, DXIL_INTERP_LINEAR, 1, 4, 1, 0, 0},
};
static const DxilSigElement k_ps_outputs[] = {
    {"SV_Target", 0, DXIL_SEM_TARGET, DXIL_COMP_F32, DXIL_INTERP_UNDEFINED, 1, 4, 0, 0, 0},
};

static DxilValue load_input(Builder& b, DxilType type, u32 element, u32 col) {
    DxilType params[5] = {b.i32, b.i32, b.i32, b.i8, b.i32};
    DxilValue fn =
        declare(b, type == b.f32 ? "dx.op.loadInput.f32" : "dx.op.loadInput.i32", READNONE, type, params, 5);
    DxilValue args[4] = {c32(b, element), c32(b, 0), dxil_const_i8(b.m, (u8)col),
                         dxil_const_undef(b.m, b.i32)};
    return op(b, fn, OP_LOAD_INPUT, args, 4);
}

static void store_output(Builder& b, u32 element, u32 col, DxilValue value) {
    DxilType params[5] = {b.i32, b.i32, b.i32, b.i8, b.f32};
    DxilValue fn = declare(b, "dx.op.storeOutput.f32", WRITES, b.v, params, 5);
    DxilValue args[4] = {c32(b, element), c32(b, 0), dxil_const_i8(b.m, (u8)col), value};
    op(b, fn, OP_STORE_OUTPUT, args, 4);
}

// VS: SV_Position = POSITION, TEXCOORD = (vertex id, 0, 0, 1).
static bool build_vs(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilValue main = dxil_function_define(b.m, "main");
    DxilValue id = load_input(b, b.i32, 1, 0);
    for (u32 c = 0; c < 4; c++)
        store_output(b, 0, c, load_input(b, b.f32, 0, c));
    store_output(b, 1, 0, dxil_cast(b.m, DXIL_UITOFP, b.f32, id));
    store_output(b, 1, 1, dxil_const_f32(b.m, 0.0f));
    store_output(b, 1, 2, dxil_const_f32(b.m, 0.0f));
    store_output(b, 1, 3, dxil_const_f32(b.m, 1.0f));
    dxil_ret(b.m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_VERTEX;
    d.sm_minor = 6;
    d.inputs = {k_vs_inputs, ARRAY_COUNT(k_vs_inputs)};
    d.outputs = {k_varyings, ARRAY_COUNT(k_varyings)};
    char error[256] = "";
    bool ok = dxil_build_shader(b.m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the vertex shader: %s\n", error);
    dxil_module_destroy(b.m);
    return ok;
}

// PS: SV_Target = TEXCOORD + SV_Position (fast math, as DXC writes HLSL float math).
static bool build_ps(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilValue main = dxil_function_define(b.m, "main");
    for (u32 c = 0; c < 4; c++) {
        DxilValue t = load_input(b, b.f32, 1, c);
        DxilValue p = load_input(b, b.f32, 0, c);
        store_output(b, 0, c, dxil_binop(b.m, DXIL_ADD, t, p, DXIL_FAST));
    }
    dxil_ret(b.m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_PIXEL;
    d.sm_minor = 6;
    d.inputs = {k_varyings, ARRAY_COUNT(k_varyings)};
    d.outputs = {k_ps_outputs, ARRAY_COUNT(k_ps_outputs)};
    char error[256] = "";
    bool ok = dxil_build_shader(b.m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the pixel shader: %s\n", error);
    dxil_module_destroy(b.m);
    return ok;
}

// --- control flow, memory and the rest of the instruction set ----------------------------------------------
//
// Program C (64 threads, waves of 32, constants c[0] = FLOW_X, c[1] = FLOW_Y):
//     first = WaveReadLaneFirst(tid)                 (entry, all lanes active)
//     lds[tid] = tid * x; barrier
//     old = atomic add lds[tid ^ 1], 1; barrier      (each slot gets one add: old = (tid ^ 1) * x)
//     swapped = cmpxchg lds[tid], tid * x + 1, 5      (= tid * x + 1)
//     sum = 0 + 1 + ... + (tid & 3)                   (do-while loop: phis on a self-loop)
//     pick = switch (tid & 3) {0: 10, 1: 20, default: 30} (phi over three predecessors)
//     high = tid > 31 ? 1000 : 0                      (select)
//     out[tid] = old + swapped + sum + pick + high + first + y
// The value `twice` is defined in a block written after the block that uses it (a forward reference
// outside phis; the defining block dominates the use).
#define FLOW_X 7
#define FLOW_Y 100

static const u32 k_flow_table[4] = {3, 1, 4, 1};

static u32 flow_expected(u32 tid) {
    u32 n = tid & 3;
    u32 pick = n == 0 ? 10 : n == 1 ? 20 : 30;
    return (tid ^ 1) * FLOW_X + tid * FLOW_X + 1 + n * (n + 1) / 2 + pick + (tid > 31 ? 1000 : 0) +
           (tid & ~31u) + FLOW_Y + 2 * tid + 9 * tid + k_flow_table[tid & 3];
}

static bool build_flow_cs(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilModule* m = b.m;
    DxilType lds_type = dxil_type_array(m, b.i32, THREADS);
    DxilValue lds = dxil_global(m, "lds", lds_type, DXIL_AS_GROUPSHARED, 4, DXIL_NO_VALUE, false);
    DxilType quad = dxil_type_array(m, b.i32, 4);
    DxilValue table_values[4];
    for (u32 k = 0; k < 4; k++)
        table_values[k] = dxil_const_i32(m, k_flow_table[k]);
    DxilValue table = dxil_global(m, "table", quad, DXIL_AS_DEFAULT, 4,
                                  dxil_const_aggregate(m, quad, table_values, 4), true);
    DxilValue main = dxil_function_define(m, "main");
    DxilBlock use = dxil_block(m); // written before `def` but dominated by it
    DxilBlock def = dxil_block(m);
    DxilBlock loop = dxil_block(m);
    DxilBlock dispatch = dxil_block(m);
    DxilBlock case0 = dxil_block(m), case1 = dxil_block(m), other = dxil_block(m), merge = dxil_block(m);

    DxilResource uav = raw_uav_u0();
    DxilResource cb = {};
    cb.resource_class = DXIL_CLASS_CBV;
    cb.kind = DXIL_KIND_CBUFFER;
    cb.space = 100;
    cb.count = 1;
    cb.size = 32;
    DxilResource resources[2] = {uav, cb};

    // Entry: handles, ids, constants, the wave op, groupshared stores and atomics.
    DxilValue out_handle = raw_uav_handle(b, uav, false);
    DxilValue cb_handle;
    {
        DxilType params[4] = {b.i32, dxil_type_named(m, DXIL_TYPE_RESBIND), b.i32, b.i1};
        DxilValue create = declare(b, "dx.op.createHandleFromBinding", READNONE, b.handle, params, 4);
        DxilValue args[3] = {dxil_resource_bind(m, cb), c32(b, 0), dxil_const_i1(m, false)};
        DxilValue h = op(b, create, OP_CREATE_HANDLE_FROM_BINDING, args, 3);
        DxilType aparams[3] = {b.i32, b.handle, dxil_type_named(m, DXIL_TYPE_RESPROPS)};
        DxilValue annotate = declare(b, "dx.op.annotateHandle", READNONE, b.handle, aparams, 3);
        DxilValue aargs[2] = {h, dxil_resource_properties(m, cb)};
        cb_handle = op(b, annotate, OP_ANNOTATE_HANDLE, aargs, 2);
    }
    DxilValue tid = thread_id_x(b);
    DxilValue gi;
    {
        DxilType params[1] = {b.i32};
        DxilValue fn = declare(b, "dx.op.flattenedThreadIdInGroup.i32", READNONE, b.i32, params, 1);
        gi = op(b, fn, OP_FLAT_THREAD_ID_IN_GROUP, nullptr, 0);
    }
    DxilValue first;
    {
        DxilType params[2] = {b.i32, b.i32};
        DxilValue fn = declare(b, "dx.op.waveReadLaneFirst.i32", WRITES, b.i32, params, 2);
        first = op(b, fn, OP_WAVE_READ_LANE_FIRST, &tid, 1);
    }
    DxilValue row;
    {
        DxilType params[3] = {b.i32, b.handle, b.i32};
        DxilValue fn = declare(b, "dx.op.cbufferLoadLegacy.i32", READONLY,
                               dxil_type_named(m, DXIL_TYPE_CBUFRET_I32), params, 3);
        DxilValue args[2] = {cb_handle, c32(b, 0)};
        row = op(b, fn, OP_CBUFFER_LOAD_LEGACY, args, 2);
    }
    DxilValue x = dxil_extract(m, row, 0);
    DxilValue y = dxil_extract(m, row, 1);
    DxilValue barrier_fn;
    {
        DxilType params[2] = {b.i32, b.i32};
        barrier_fn = declare(b, "dx.op.barrier", DXIL_ATTR_NOUNWIND | DXIL_ATTR_NODUPLICATE, b.v, params, 2);
    }
    DxilValue sync_lds = c32(b, 9); // sync the group + groupshared fence
    DxilValue zero = c32(b, 0);
    DxilValue at_gi[2] = {zero, gi};
    DxilValue slot = dxil_gep(m, lds, at_gi, 2, false);
    DxilValue tx = dxil_binop(m, DXIL_MUL, tid, x);
    dxil_store(m, slot, tx, 4);
    op(b, barrier_fn, OP_BARRIER, &sync_lds, 1);
    DxilValue at_partner[2] = {zero, dxil_binop(m, DXIL_XOR, gi, c32(b, 1))};
    DxilValue partner = dxil_gep(m, lds, at_partner, 2, true);
    DxilValue old = dxil_atomic(m, DXIL_ATOMIC_ADD, partner, c32(b, 1));
    op(b, barrier_fn, OP_BARRIER, &sync_lds, 1);
    DxilValue swapped = dxil_cmpxchg(m, slot, dxil_binop(m, DXIL_ADD, tx, c32(b, 1)), c32(b, 5));
    // A local array (alloca), the constant table, i64 and float arithmetic, a negative constant:
    // extra = 5 * tid + table[tid & 3] + tid + 2 * tid + tid.
    DxilValue at_lane[2] = {zero, dxil_binop(m, DXIL_AND, tid, c32(b, 3))};
    DxilValue local = dxil_alloca(m, quad, 4);
    DxilValue element = dxil_gep(m, local, at_lane, 2, true);
    dxil_store(m, element, dxil_binop(m, DXIL_MUL, tid, c32(b, 5)), 4);
    DxilValue stored = dxil_load(m, element, 4);
    DxilValue looked_up = dxil_load(m, dxil_gep(m, table, at_lane, 2, true), 4);
    DxilType i64 = dxil_type_int(m, 64);
    DxilValue wide =
        dxil_binop(m, DXIL_MUL, dxil_cast(m, DXIL_ZEXT, i64, tid), dxil_const_i64(m, 0x100000001ull));
    DxilValue high_half =
        dxil_cast(m, DXIL_TRUNC, b.i32, dxil_binop(m, DXIL_LSHR, wide, dxil_const_i64(m, 32)));
    DxilValue doubled = dxil_cast(
        m, DXIL_FPTOUI, b.i32,
        dxil_binop(m, DXIL_MUL, dxil_cast(m, DXIL_UITOFP, b.f32, tid), dxil_const_f32(m, 2.0f), DXIL_FAST));
    DxilValue same = dxil_binop(m, DXIL_ADD, dxil_binop(m, DXIL_ADD, tid, c32(b, 0xFFFFFFFBu)), c32(b, 5));
    dxil_br(m, def);

    // `def` (placed after `use`): twice = tid * 2.
    dxil_set_block(m, def);
    DxilValue twice = dxil_binop(m, DXIL_SHL, tid, c32(b, 1));
    dxil_br(m, use);

    // `use`: reads `twice` from a later block.
    dxil_set_block(m, use);
    DxilValue partial = dxil_binop(m, DXIL_ADD, dxil_binop(m, DXIL_ADD, old, swapped), twice);
    DxilValue n1 = dxil_binop(m, DXIL_ADD, dxil_binop(m, DXIL_AND, tid, c32(b, 3)), c32(b, 1));
    dxil_br(m, loop);

    // Loop: i and sum are phis over the entry edge and the back edge.
    dxil_set_block(m, loop);
    DxilValue i = dxil_phi(m, b.i32, 2);
    DxilValue sum = dxil_phi(m, b.i32, 2);
    DxilValue sum_next = dxil_binop(m, DXIL_ADD, sum, i);
    DxilValue i_next = dxil_binop(m, DXIL_ADD, i, c32(b, 1), DXIL_FLAG_NUW | DXIL_FLAG_NSW);
    dxil_phi_incoming(m, i, 0, zero, use);
    dxil_phi_incoming(m, i, 1, i_next, loop);
    dxil_phi_incoming(m, sum, 0, zero, use);
    dxil_phi_incoming(m, sum, 1, sum_next, loop);
    dxil_cbr(m, dxil_cmp(m, DXIL_ICMP_ULT, i_next, n1), loop, dispatch);

    // Switch on tid & 3.
    dxil_set_block(m, dispatch);
    DxilValue cases[2] = {c32(b, 0), c32(b, 1)};
    DxilBlock targets[2] = {case0, case1};
    dxil_switch(m, dxil_binop(m, DXIL_AND, tid, c32(b, 3)), other, cases, targets, 2);
    dxil_set_block(m, case0);
    dxil_br(m, merge);
    dxil_set_block(m, case1);
    dxil_br(m, merge);
    dxil_set_block(m, other);
    dxil_br(m, merge);

    dxil_set_block(m, merge);
    DxilValue pick = dxil_phi(m, b.i32, 3);
    dxil_phi_incoming(m, pick, 0, c32(b, 10), case0);
    dxil_phi_incoming(m, pick, 1, c32(b, 20), case1);
    dxil_phi_incoming(m, pick, 2, c32(b, 30), other);
    DxilValue high = dxil_select(m, dxil_cmp(m, DXIL_ICMP_UGT, tid, c32(b, 31)), c32(b, 1000), zero);
    DxilValue total = partial;
    DxilValue terms[10] = {sum_next, pick, high, first, y, stored, looked_up, high_half, doubled, same};
    for (u32 t = 0; t < 10; t++)
        total = dxil_binop(m, DXIL_ADD, total, terms[t]);
    store_dword(b, out_handle, dxil_binop(m, DXIL_SHL, tid, c32(b, 2)), total);
    dxil_ret(m);

    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_COMPUTE;
    d.sm_minor = 6;
    d.flags = DXIL_FLAG_RAW_STRUCTURED_BUFFERS | DXIL_FLAG_WAVE_OPS | DXIL_FLAG_INT64;
    d.numthreads[0] = THREADS;
    d.numthreads[1] = d.numthreads[2] = 1;
    d.wave_size = 32;
    d.resources = resources;
    d.resource_count = 2;
    char error[256] = "";
    bool ok = dxil_build_shader(m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the flow shader: %s\n", error);
    dxil_module_destroy(m);
    return ok;
}

// --- samplers and root SRVs
// -----------------------------------------------------------------------------------
//
// Program E: out[tid] = asuint(heap Texture2D[1].SampleLevel(s0 space102, (0.5, 0.5), 0).x) + info[tid]
// where info is a raw root SRV (t0 space101) and heap slot 1 holds a null texture (samples are 0): the
// bindings the translator's root signatures use for static samplers and the descriptor info buffer.
enum : u32 {
    OP_SAMPLE_LEVEL = 62,
    OP_RAW_BUFFER_LOAD = 139,
};

#define INFO_VALUE(i) (1000 + (i) * 7)

static bool build_sample_cs(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilModule* m = b.m;
    DxilValue main = dxil_function_define(m, "main");
    DxilResource uav = raw_uav_u0();
    DxilResource info = {};
    info.resource_class = DXIL_CLASS_SRV;
    info.kind = DXIL_KIND_RAW_BUFFER;
    info.space = 101;
    info.count = 1;
    DxilResource sampler = {};
    sampler.resource_class = DXIL_CLASS_SAMPLER;
    sampler.kind = DXIL_KIND_SAMPLER;
    sampler.space = 102;
    sampler.count = 1;
    DxilResource texture = {}; // a heap view: only its annotation
    texture.resource_class = DXIL_CLASS_SRV;
    texture.kind = DXIL_KIND_TEXTURE2D;
    texture.component_type = DXIL_COMP_F32;
    texture.component_count = 4;
    DxilResource resources[3] = {uav, info, sampler};

    DxilType props_type = dxil_type_named(m, DXIL_TYPE_RESPROPS);
    DxilType bind_params[4] = {b.i32, dxil_type_named(m, DXIL_TYPE_RESBIND), b.i32, b.i1};
    DxilValue from_binding = declare(b, "dx.op.createHandleFromBinding", READNONE, b.handle, bind_params, 4);
    DxilType heap_params[4] = {b.i32, b.i32, b.i1, b.i1};
    DxilValue from_heap = declare(b, "dx.op.createHandleFromHeap", READNONE, b.handle, heap_params, 4);
    DxilType annotate_params[3] = {b.i32, b.handle, props_type};
    DxilValue annotate = declare(b, "dx.op.annotateHandle", READNONE, b.handle, annotate_params, 3);
    DxilType sample_params[11] = {b.i32, b.handle, b.handle, b.f32, b.f32, b.f32,
                                  b.f32, b.i32,    b.i32,    b.i32, b.f32};
    DxilValue sample_level = declare(b, "dx.op.sampleLevel.f32", READONLY,
                                     dxil_type_named(m, DXIL_TYPE_RESRET_F32), sample_params, 11);
    DxilType load_params[6] = {b.i32, b.handle, b.i32, b.i32, b.i8, b.i32};
    DxilValue raw_load = declare(b, "dx.op.rawBufferLoad.i32", READONLY,
                                 dxil_type_named(m, DXIL_TYPE_RESRET_I32), load_params, 6);

    DxilValue out_handle = raw_uav_handle(b, uav, false);
    DxilValue info_args[3] = {dxil_resource_bind(m, info), c32(b, 0), dxil_const_i1(m, false)};
    DxilValue info_raw = op(b, from_binding, OP_CREATE_HANDLE_FROM_BINDING, info_args, 3);
    DxilValue sampler_args[3] = {dxil_resource_bind(m, sampler), c32(b, 0), dxil_const_i1(m, false)};
    DxilValue sampler_raw = op(b, from_binding, OP_CREATE_HANDLE_FROM_BINDING, sampler_args, 3);
    DxilValue heap_args[3] = {c32(b, 1), dxil_const_i1(m, false), dxil_const_i1(m, false)};
    DxilValue texture_raw = op(b, from_heap, OP_CREATE_HANDLE_FROM_HEAP, heap_args, 3);
    DxilValue a0[2] = {texture_raw, dxil_resource_properties(m, texture)};
    DxilValue texture_handle = op(b, annotate, OP_ANNOTATE_HANDLE, a0, 2);
    DxilValue a1[2] = {sampler_raw, dxil_resource_properties(m, sampler)};
    DxilValue sampler_handle = op(b, annotate, OP_ANNOTATE_HANDLE, a1, 2);
    DxilValue a2[2] = {info_raw, dxil_resource_properties(m, info)};
    DxilValue info_handle = op(b, annotate, OP_ANNOTATE_HANDLE, a2, 2);

    DxilValue tid = thread_id_x(b);
    DxilValue half = dxil_const_f32(m, 0.5f);
    DxilValue fundef = dxil_const_undef(m, b.f32);
    DxilValue iundef = dxil_const_undef(m, b.i32);
    DxilValue sargs[10] = {texture_handle, sampler_handle, half,      half,   fundef,
                           fundef,         c32(b, 0),      c32(b, 0), iundef, dxil_const_f32(m, 0.0f)};
    DxilValue texel = op(b, sample_level, OP_SAMPLE_LEVEL, sargs, 10);
    DxilValue red = dxil_cast(m, DXIL_BITCAST, b.i32, dxil_extract(m, texel, 0));
    DxilValue offset = dxil_binop(m, DXIL_SHL, tid, c32(b, 2));
    DxilValue largs[5] = {info_handle, offset, iundef, dxil_const_i8(m, 1), c32(b, 4)};
    DxilValue loaded = dxil_extract(m, op(b, raw_load, OP_RAW_BUFFER_LOAD, largs, 5), 0);
    store_dword(b, out_handle, offset, dxil_binop(m, DXIL_ADD, loaded, red));
    dxil_ret(m);

    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_COMPUTE;
    d.sm_minor = 6;
    d.flags = DXIL_FLAG_RAW_STRUCTURED_BUFFERS | DXIL_FLAG_RESOURCE_HEAP;
    d.numthreads[0] = THREADS;
    d.numthreads[1] = d.numthreads[2] = 1;
    d.resources = resources;
    d.resource_count = 3;
    char error[256] = "";
    bool ok = dxil_build_shader(m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the sampling shader: %s\n", error);
    dxil_module_destroy(m);
    return ok;
}

// --- a large program
// --------------------------------------------------------------------------------------------
//
// Program D: v = tid, then `steps` arithmetic steps with a diamond (branch on v's low bit, +1 or -1 on
// each side, phi at the merge) every 16 steps; out[tid] = v. Checks that ids, relative operands and
// abbreviations hold up at the sizes translated programs reach.

static u32 big_step(u32 v, u32 k) {
    switch (k % 4) {
    case 0:
        return v * (2 * k + 3) + k;
    case 1:
        return v ^ (v >> (k % 13 + 1));
    case 2:
        return v + (v << (k % 7 + 1));
    default:
        return (v - k) | (k & 0xF0u);
    }
}

static u32 big_expected(u32 tid, u32 steps) {
    u32 v = tid;
    for (u32 k = 0; k < steps; k++) {
        v = big_step(v, k);
        if (k % 16 == 15)
            v = (v & 1) ? v + 1 : v - 1;
    }
    return v;
}

static bool build_big_cs(u32 steps, DxilBytes* out, double* build_ms) {
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    Builder b = builder_begin();
    DxilModule* m = b.m;
    DxilValue main = dxil_function_define(m, "main");
    DxilResource uav = raw_uav_u0();
    DxilValue h = raw_uav_handle(b, uav, false);
    DxilValue tid = thread_id_x(b);
    DxilValue v = tid;
    for (u32 k = 0; k < steps; k++) {
        switch (k % 4) {
        case 0:
            v = dxil_binop(m, DXIL_ADD, dxil_binop(m, DXIL_MUL, v, c32(b, 2 * k + 3)), c32(b, k));
            break;
        case 1:
            v = dxil_binop(m, DXIL_XOR, v, dxil_binop(m, DXIL_LSHR, v, c32(b, k % 13 + 1)));
            break;
        case 2:
            v = dxil_binop(m, DXIL_ADD, v, dxil_binop(m, DXIL_SHL, v, c32(b, k % 7 + 1)));
            break;
        default:
            v = dxil_binop(m, DXIL_OR, dxil_binop(m, DXIL_SUB, v, c32(b, k)), c32(b, k & 0xF0u));
            break;
        }
        if (k % 16 == 15) {
            DxilBlock odd = dxil_block(m), even = dxil_block(m), merge = dxil_block(m);
            DxilValue low = dxil_cast(m, DXIL_TRUNC, b.i1, v);
            dxil_cbr(m, low, odd, even);
            dxil_set_block(m, odd);
            DxilValue up = dxil_binop(m, DXIL_ADD, v, c32(b, 1));
            dxil_br(m, merge);
            dxil_set_block(m, even);
            DxilValue down = dxil_binop(m, DXIL_SUB, v, c32(b, 1));
            dxil_br(m, merge);
            dxil_set_block(m, merge);
            v = dxil_phi(m, b.i32, 2);
            dxil_phi_incoming(m, v, 0, up, odd);
            dxil_phi_incoming(m, v, 1, down, even);
        }
    }
    store_dword(b, h, dxil_binop(m, DXIL_SHL, tid, c32(b, 2)), v);
    dxil_ret(m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_COMPUTE;
    d.sm_minor = 6;
    d.flags = DXIL_FLAG_RAW_STRUCTURED_BUFFERS;
    d.numthreads[0] = THREADS;
    d.numthreads[1] = d.numthreads[2] = 1;
    d.resources = &uav;
    d.resource_count = 1;
    char error[256] = "";
    bool ok = dxil_build_shader(m, main, d, DXIL_HASH_BYPASS, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the large shader: %s\n", error);
    dxil_module_destroy(m);
    QueryPerformanceCounter(&t1);
    *build_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
    return ok;
}

// --- mesh + pixel
// ---------------------------------------------------------------------------------------------
//
// A mesh shader (32 threads) that outputs one triangle: threads 0-2 write a vertex position, thread 0
// the indices and a per-primitive value (PSG1). The pixel shader reads SV_Position.

enum : u32 {
    OP_SET_MESH_OUTPUT_COUNTS = 168,
    OP_EMIT_INDICES = 169,
    OP_STORE_VERTEX_OUTPUT = 171,
    OP_STORE_PRIMITIVE_OUTPUT = 172,
};

static const DxilSigElement k_ms_vertices[] = {
    {"SV_Position", 0, DXIL_SEM_POSITION, DXIL_COMP_F32, DXIL_INTERP_LINEAR_NOPERSPECTIVE, 1, 4, 0, 0, 0},
};
static const DxilSigElement k_ms_primitives[] = {
    {"PRIMITIVE_TAG", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_U32, DXIL_INTERP_CONSTANT, 1, 1, 0, 0, 0},
};
static const DxilSigElement k_mesh_ps_inputs[] = {
    {"SV_Position", 0, DXIL_SEM_POSITION, DXIL_COMP_F32, DXIL_INTERP_LINEAR_NOPERSPECTIVE, 1, 4, 0, 0, 0},
};

static bool build_ms(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilModule* m = b.m;
    DxilValue main = dxil_function_define(m, "main");
    DxilBlock vertex = dxil_block(m), after_vertex = dxil_block(m), primitive = dxil_block(m),
              done = dxil_block(m);
    DxilType counts_params[3] = {b.i32, b.i32, b.i32};
    DxilValue set_counts = declare(b, "dx.op.setMeshOutputCounts", WRITES, b.v, counts_params, 3);
    DxilType index_params[5] = {b.i32, b.i32, b.i32, b.i32, b.i32};
    DxilValue emit_indices = declare(b, "dx.op.emitIndices", WRITES, b.v, index_params, 5);
    DxilType vparams[6] = {b.i32, b.i32, b.i32, b.i8, b.f32, b.i32};
    DxilValue store_vertex = declare(b, "dx.op.storeVertexOutput.f32", WRITES, b.v, vparams, 6);
    DxilType pparams[6] = {b.i32, b.i32, b.i32, b.i8, b.i32, b.i32};
    DxilValue store_primitive = declare(b, "dx.op.storePrimitiveOutput.i32", WRITES, b.v, pparams, 6);
    DxilType tparams[1] = {b.i32};
    DxilValue flat_id = declare(b, "dx.op.flattenedThreadIdInGroup.i32", READNONE, b.i32, tparams, 1);

    DxilValue counts[2] = {c32(b, 3), c32(b, 1)};
    op(b, set_counts, OP_SET_MESH_OUTPUT_COUNTS, counts, 2);
    DxilValue tid = op(b, flat_id, OP_FLAT_THREAD_ID_IN_GROUP, nullptr, 0);
    dxil_cbr(m, dxil_cmp(m, DXIL_ICMP_ULT, tid, c32(b, 3)), vertex, after_vertex);

    // Vertex tid at (tid - 1, tid == 1 ? 1 : -1, 0, 1).
    dxil_set_block(m, vertex);
    DxilValue fx =
        dxil_binop(m, DXIL_SUB, dxil_cast(m, DXIL_UITOFP, b.f32, tid), dxil_const_f32(m, 1.0f), DXIL_FAST);
    DxilValue fy = dxil_select(m, dxil_cmp(m, DXIL_ICMP_EQ, tid, c32(b, 1)), dxil_const_f32(m, 1.0f),
                               dxil_const_f32(m, -1.0f));
    DxilValue comps[4] = {fx, fy, dxil_const_f32(m, 0.0f), dxil_const_f32(m, 1.0f)};
    for (u32 c = 0; c < 4; c++) {
        DxilValue args[5] = {c32(b, 0), c32(b, 0), dxil_const_i8(m, (u8)c), comps[c], tid};
        op(b, store_vertex, OP_STORE_VERTEX_OUTPUT, args, 5);
    }
    dxil_br(m, after_vertex);

    dxil_set_block(m, after_vertex);
    dxil_cbr(m, dxil_cmp(m, DXIL_ICMP_EQ, tid, c32(b, 0)), primitive, done);

    dxil_set_block(m, primitive);
    DxilValue indices[4] = {c32(b, 0), c32(b, 0), c32(b, 1), c32(b, 2)};
    op(b, emit_indices, OP_EMIT_INDICES, indices, 4);
    DxilValue pargs[5] = {c32(b, 0), c32(b, 0), dxil_const_i8(m, 0), c32(b, 0xC0FFEE), c32(b, 0)};
    op(b, store_primitive, OP_STORE_PRIMITIVE_OUTPUT, pargs, 5);
    dxil_br(m, done);

    dxil_set_block(m, done);
    dxil_ret(m);

    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_MESH;
    d.sm_minor = 6;
    d.numthreads[0] = 32;
    d.numthreads[1] = d.numthreads[2] = 1;
    d.outputs = {k_ms_vertices, ARRAY_COUNT(k_ms_vertices)};
    d.primitives = {k_ms_primitives, ARRAY_COUNT(k_ms_primitives)};
    d.max_vertices = 3;
    d.max_primitives = 1;
    d.mesh_topology = 2;
    char error[256] = "";
    bool ok = dxil_build_shader(m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the mesh shader: %s\n", error);
    dxil_module_destroy(m);
    return ok;
}

// PS for the mesh shader: SV_Target = SV_Position.
static bool build_mesh_ps(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilValue main = dxil_function_define(b.m, "main");
    for (u32 c = 0; c < 4; c++)
        store_output(b, 0, c, load_input(b, b.f32, 0, c));
    dxil_ret(b.m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_PIXEL;
    d.sm_minor = 6;
    d.inputs = {k_mesh_ps_inputs, ARRAY_COUNT(k_mesh_ps_inputs)};
    d.outputs = {k_ps_outputs, ARRAY_COUNT(k_ps_outputs)};
    char error[256] = "";
    bool ok = dxil_build_shader(b.m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the mesh pixel shader: %s\n", error);
    dxil_module_destroy(b.m);
    return ok;
}

// --- edge cases ------------------------------------------------------------------------------------------
//
// Program G (heap UAV, 64 threads): every operand kind as a forward reference (the defining block `def`
// is written last but runs first), constants at the edges of their encodings, and a loop with two back
// edges whose phis list their predecessors in another order than the branches reach them.

enum : u32 {
    OP_UMAX = 39,
    OP_GET_DIMENSIONS = 72,
    OP_SAMPLE_INDEX = 90,
};

static const u32 k_edge_table[4] = {11, 22, 33, 44};

static u32 edge_expected(u32 tid) {
    u32 a = tid + 5, k = tid & 3;
    bool c = tid < 32;
    u32 x1 = a * a;
    u32 terms[] = {
        x1,
        tid,               // fptoui(uitofp(tid))
        c ? a : x1,        // select
        a > 40 ? 1u : 0u,  // icmp + zext
        k_edge_table[k],   // load through a forward pointer
        a,                 // store + load through a forward pointer
        k_edge_table[k],   // gep with a forward index
        THREADS * 4,       // getDimensions of the raw UAV: bytes
        tid,               // atomic add returns the stored tid
        a > x1 ? a : x1,   // umax call with forward arguments
        tid + a,           // cmpxchg returns the old value
        a + 1,             // binop with flags
        0x80000000u,       // (zext tid + INT64_MIN) >> 32
        ~tid,              // zext tid ^ ~0
        0x7FFFFFFFu,       // (zext tid ^ INT64_MAX) >> 32
        tid + 0x80000000u, // INT32_MIN
        0x7FC00001u,       // NaN payload bits through bitcast
        0x80000000u,       // -0.0f bits
        1,                 // select on i1 true
        0u - tid,          // tid * -1
        c ? 100u : 200u,   // phi after a branch on a forward condition
        k == 0   ? 7u
        : k == 2 ? 9u
                 : 11u, // phi after a switch on a forward condition
    };
    u32 total = 0;
    for (u32 t = 0; t < ARRAY_COUNT(terms); t++)
        total += terms[t];
    u32 n = (tid & 7) + 1;
    for (u32 i = 0; i < n; i++)
        total += (i & 1) ? 3 : 5;
    return total;
}

static bool build_edge_cs(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilModule* m = b.m;
    DxilType i64 = dxil_type_int(m, 64);
    DxilType quad = dxil_type_array(m, b.i32, 4);
    DxilValue table_values[4];
    for (u32 k = 0; k < 4; k++)
        table_values[k] = c32(b, k_edge_table[k]);
    DxilValue table = dxil_global(m, "table", quad, DXIL_AS_DEFAULT, 4,
                                  dxil_const_aggregate(m, quad, table_values, 4), true);
    DxilValue lds = dxil_global(m, "lds", dxil_type_array(m, b.i32, THREADS), DXIL_AS_GROUPSHARED, 4,
                                DXIL_NO_VALUE, false);
    DxilType dims_params[3] = {b.i32, b.handle, b.i32};
    DxilValue get_dims =
        declare(b, "dx.op.getDimensions", READONLY, dxil_type_named(m, DXIL_TYPE_DIMENSIONS), dims_params, 3);
    DxilType binary_params[3] = {b.i32, b.i32, b.i32};
    DxilValue binary = declare(b, "dx.op.binary.i32", READNONE, b.i32, binary_params, 3);

    DxilValue main = dxil_function_define(m, "main");
    // Write order = creation order: everything before `def` reads its values as forward references.
    DxilBlock use = dxil_block(m);
    DxilBlock t1 = dxil_block(m), f1 = dxil_block(m), m1 = dxil_block(m);
    DxilBlock c0 = dxil_block(m), c2 = dxil_block(m), d2 = dxil_block(m), m2 = dxil_block(m);
    DxilBlock loop = dxil_block(m), done = dxil_block(m), cont_a = dxil_block(m), cont_b = dxil_block(m);
    DxilBlock def = dxil_block(m);

    DxilValue tid = thread_id_x(b);
    DxilValue local = dxil_alloca(m, quad, 4);
    dxil_br(m, def);

    dxil_set_block(m, def);
    DxilValue h = raw_uav_handle(b, raw_uav_u0(), true);
    DxilValue dims_args[2] = {h, dxil_const_undef(m, b.i32)};
    DxilValue dims = op(b, get_dims, OP_GET_DIMENSIONS, dims_args, 2);
    DxilValue a = dxil_binop(m, DXIL_ADD, tid, c32(b, 5));
    DxilValue k = dxil_binop(m, DXIL_AND, tid, c32(b, 3));
    DxilValue c = dxil_cmp(m, DXIL_ICMP_ULT, tid, c32(b, 32));
    DxilValue f = dxil_cast(m, DXIL_UITOFP, b.f32, tid);
    DxilValue zero = c32(b, 0);
    DxilValue at_k[2] = {zero, k};
    DxilValue p = dxil_gep(m, table, at_k, 2, true);
    DxilValue lp = dxil_gep(m, local, at_k, 2, true);
    DxilValue at_tid[2] = {zero, tid};
    DxilValue slot = dxil_gep(m, lds, at_tid, 2, true);
    dxil_store(m, slot, tid, 4);
    dxil_br(m, use);

    dxil_set_block(m, use);
    DxilValue x1 = dxil_binop(m, DXIL_MUL, a, a); // both operands forward
    dxil_store(m, lp, a, 4);                      // forward pointer and value
    DxilValue x6 = dxil_load(m, lp, 4);
    DxilValue max_args[2] = {a, x1};
    DxilValue terms[] = {
        x1,
        dxil_cast(m, DXIL_FPTOUI, b.i32, f),
        dxil_select(m, c, a, x1),
        dxil_cast(m, DXIL_ZEXT, b.i32, dxil_cmp(m, DXIL_ICMP_UGT, a, c32(b, 40))),
        dxil_load(m, p, 4),
        x6,
        dxil_load(m, dxil_gep(m, table, at_k, 2, true), 4),
        dxil_extract(m, dims, 0),
        dxil_atomic(m, DXIL_ATOMIC_ADD, slot, a),
        op(b, binary, OP_UMAX, max_args, 2),
        dxil_cmpxchg(m, slot, dxil_binop(m, DXIL_ADD, tid, x6), c32(b, 77)),
        dxil_binop(m, DXIL_ADD, a, c32(b, 1), DXIL_FLAG_NUW),
        DXIL_NO_VALUE, // the i64 constants, below (braced lists evaluate in order: side effects above
        DXIL_NO_VALUE, // happen in the order listed)
        DXIL_NO_VALUE,
        dxil_binop(m, DXIL_ADD, tid, c32(b, 0x80000000u)),
        dxil_cast(m, DXIL_BITCAST, b.i32, dxil_const_float(m, b.f32, 0x7FC00001u)),
        dxil_cast(m, DXIL_BITCAST, b.i32, dxil_const_f32(m, -0.0f)),
        dxil_select(m, dxil_const_i1(m, true), c32(b, 1), c32(b, 2)),
        dxil_binop(m, DXIL_MUL, tid, c32(b, 0xFFFFFFFFu)),
    };
    DxilValue wide = dxil_cast(m, DXIL_ZEXT, i64, tid);
    DxilValue shift = dxil_const_i64(m, 32);
    terms[12] =
        dxil_cast(m, DXIL_TRUNC, b.i32,
                  dxil_binop(m, DXIL_LSHR,
                             dxil_binop(m, DXIL_ADD, wide, dxil_const_i64(m, 0x8000000000000000ull)), shift));
    terms[13] = dxil_cast(m, DXIL_TRUNC, b.i32, dxil_binop(m, DXIL_XOR, wide, dxil_const_i64(m, ~0ull)));
    terms[14] =
        dxil_cast(m, DXIL_TRUNC, b.i32,
                  dxil_binop(m, DXIL_LSHR,
                             dxil_binop(m, DXIL_XOR, wide, dxil_const_i64(m, 0x7FFFFFFFFFFFFFFFull)), shift));
    DxilValue partial = zero;
    for (u32 t = 0; t < ARRAY_COUNT(terms); t++)
        partial = dxil_binop(m, DXIL_ADD, partial, terms[t]);
    dxil_cbr(m, c, t1, f1); // forward condition

    dxil_set_block(m, t1);
    dxil_br(m, m1);
    dxil_set_block(m, f1);
    dxil_br(m, m1);
    dxil_set_block(m, m1);
    DxilValue side = dxil_phi(m, b.i32, 2);
    dxil_phi_incoming(m, side, 0, c32(b, 200), f1);
    dxil_phi_incoming(m, side, 1, c32(b, 100), t1);
    DxilValue cases[2] = {zero, c32(b, 2)};
    DxilBlock targets[2] = {c0, c2};
    dxil_switch(m, k, d2, cases, targets, 2); // forward condition

    dxil_set_block(m, c0);
    dxil_br(m, m2);
    dxil_set_block(m, c2);
    dxil_br(m, m2);
    dxil_set_block(m, d2);
    dxil_br(m, m2);
    dxil_set_block(m, m2);
    DxilValue pick = dxil_phi(m, b.i32, 3);
    dxil_phi_incoming(m, pick, 0, c32(b, 9), c2);
    dxil_phi_incoming(m, pick, 1, c32(b, 11), d2);
    dxil_phi_incoming(m, pick, 2, c32(b, 7), c0);
    DxilValue n = dxil_binop(m, DXIL_ADD, dxil_binop(m, DXIL_AND, tid, c32(b, 7)), c32(b, 1));
    dxil_br(m, loop);

    // Odd iterations continue through cont_a (+3), even ones through cont_b (+5).
    dxil_set_block(m, loop);
    DxilValue i = dxil_phi(m, b.i32, 3);
    DxilValue acc = dxil_phi(m, b.i32, 3);
    DxilValue odd = dxil_cmp(m, DXIL_ICMP_NE, dxil_binop(m, DXIL_AND, i, c32(b, 1)), zero);
    dxil_cbr(m, odd, cont_a, cont_b);
    dxil_set_block(m, cont_a);
    DxilValue i_a = dxil_binop(m, DXIL_ADD, i, c32(b, 1));
    DxilValue acc_a = dxil_binop(m, DXIL_ADD, acc, c32(b, 3));
    dxil_cbr(m, dxil_cmp(m, DXIL_ICMP_ULT, i_a, n), loop, done);
    dxil_set_block(m, cont_b);
    DxilValue i_b = dxil_binop(m, DXIL_ADD, i, c32(b, 1));
    DxilValue acc_b = dxil_binop(m, DXIL_ADD, acc, c32(b, 5));
    dxil_cbr(m, dxil_cmp(m, DXIL_ICMP_ULT, i_b, n), loop, done);
    dxil_phi_incoming(m, i, 0, i_b, cont_b);
    dxil_phi_incoming(m, i, 1, zero, m2);
    dxil_phi_incoming(m, i, 2, i_a, cont_a);
    dxil_phi_incoming(m, acc, 0, acc_b, cont_b);
    dxil_phi_incoming(m, acc, 1, zero, m2);
    dxil_phi_incoming(m, acc, 2, acc_a, cont_a);

    dxil_set_block(m, done);
    DxilValue acc_out = dxil_phi(m, b.i32, 2);
    dxil_phi_incoming(m, acc_out, 0, acc_b, cont_b);
    dxil_phi_incoming(m, acc_out, 1, acc_a, cont_a);
    DxilValue total = dxil_binop(m, DXIL_ADD, partial, side);
    total = dxil_binop(m, DXIL_ADD, total, pick);
    total = dxil_binop(m, DXIL_ADD, total, acc_out);
    store_dword(b, h, dxil_binop(m, DXIL_SHL, tid, c32(b, 2)), total); // forward handle argument
    dxil_ret(m);

    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_COMPUTE;
    d.sm_minor = 6;
    d.flags = DXIL_FLAG_RESOURCE_HEAP | DXIL_FLAG_INT64;
    d.numthreads[0] = THREADS;
    d.numthreads[1] = d.numthreads[2] = 1;
    char error[256] = "";
    bool ok = dxil_build_shader(m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the edge-case shader: %s\n", error);
    dxil_module_destroy(m);
    return ok;
}

// A VS + PS pair with a row shared by two elements listed against alphabetical order (TEXCOORD before
// COLOR; DXC sorts such rows by first use and the validator compares signature parts byte for byte),
// an unallocated input (SV_SampleIndex) and an unallocated output (SV_Depth).
static const DxilSigElement k_edge_varyings[] = {
    {"SV_Position", 0, DXIL_SEM_POSITION, DXIL_COMP_F32, DXIL_INTERP_LINEAR_NOPERSPECTIVE, 1, 4, 0, 0, 0},
    {"TEXCOORD", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_F32, DXIL_INTERP_LINEAR, 1, 2, 1, 0, 0},
    {"COLOR", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_F32, DXIL_INTERP_LINEAR, 1, 2, 1, 2, 0},
};
static const DxilSigElement k_edge_ps_inputs[] = {
    {"SV_Position", 0, DXIL_SEM_POSITION, DXIL_COMP_F32, DXIL_INTERP_LINEAR_NOPERSPECTIVE, 1, 4, 0, 0, 0},
    {"TEXCOORD", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_F32, DXIL_INTERP_LINEAR, 1, 2, 1, 0, 0},
    {"COLOR", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_F32, DXIL_INTERP_LINEAR, 1, 2, 1, 2, 0},
    {"SV_SampleIndex", 0, DXIL_SEM_SAMPLE_INDEX, DXIL_COMP_U32, DXIL_INTERP_CONSTANT, 1, 1,
     DXIL_SIG_UNALLOCATED, 0, 0},
};
static const DxilSigElement k_edge_ps_outputs[] = {
    {"SV_Target", 0, DXIL_SEM_TARGET, DXIL_COMP_F32, DXIL_INTERP_UNDEFINED, 1, 4, 0, 0, 0},
    {"SV_Depth", 0, DXIL_SEM_DEPTH, DXIL_COMP_F32, DXIL_INTERP_UNDEFINED, 1, 1, DXIL_SIG_UNALLOCATED, 0, 0},
};

// VS: SV_Position = POSITION, TEXCOORD = (vertex id, 1), COLOR = (2, 3).
static bool build_edge_vs(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilValue main = dxil_function_define(b.m, "main");
    DxilValue id = load_input(b, b.i32, 1, 0);
    for (u32 c = 0; c < 4; c++)
        store_output(b, 0, c, load_input(b, b.f32, 0, c));
    store_output(b, 1, 0, dxil_cast(b.m, DXIL_UITOFP, b.f32, id));
    store_output(b, 1, 1, dxil_const_f32(b.m, 1.0f));
    store_output(b, 2, 0, dxil_const_f32(b.m, 2.0f));
    store_output(b, 2, 1, dxil_const_f32(b.m, 3.0f));
    dxil_ret(b.m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_VERTEX;
    d.sm_minor = 6;
    d.inputs = {k_vs_inputs, ARRAY_COUNT(k_vs_inputs)};
    d.outputs = {k_edge_varyings, ARRAY_COUNT(k_edge_varyings)};
    char error[256] = "";
    bool ok = dxil_build_shader(b.m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the edge-case vertex shader: %s\n", error);
    dxil_module_destroy(b.m);
    return ok;
}

// PS: SV_Target = (TEXCOORD, COLOR.x, COLOR.y + sample index), SV_Depth = 0.5.
static bool build_edge_ps(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilModule* m = b.m;
    DxilValue main = dxil_function_define(m, "main");
    DxilType sample_params[1] = {b.i32};
    DxilValue sample_index = declare(b, "dx.op.sampleIndex.i32", READNONE, b.i32, sample_params, 1);
    DxilValue si = dxil_cast(m, DXIL_UITOFP, b.f32, op(b, sample_index, OP_SAMPLE_INDEX, nullptr, 0));
    store_output(b, 0, 0, load_input(b, b.f32, 1, 0));
    store_output(b, 0, 1, load_input(b, b.f32, 1, 1));
    store_output(b, 0, 2, load_input(b, b.f32, 2, 0));
    store_output(b, 0, 3, dxil_binop(m, DXIL_ADD, load_input(b, b.f32, 2, 1), si, DXIL_FAST));
    store_output(b, 1, 0, dxil_const_f32(m, 0.5f));
    dxil_ret(m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_PIXEL;
    d.sm_minor = 6;
    d.inputs = {k_edge_ps_inputs, ARRAY_COUNT(k_edge_ps_inputs)};
    d.outputs = {k_edge_ps_outputs, ARRAY_COUNT(k_edge_ps_outputs)};
    char error[256] = "";
    bool ok = dxil_build_shader(m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the edge-case pixel shader: %s\n", error);
    dxil_module_destroy(m);
    return ok;
}

// Field encodings read back bit by bit: fixed fields across word boundaries, VBR of 32- and 64-bit
// values at chunk edges, char6 and alignment.
struct BitReader {
    const u8* data;
    u64 pos;
};

static u64 read_fixed(BitReader& r, u32 width) {
    u64 v = 0;
    for (u32 i = 0; i < width; i++, r.pos++)
        v |= (u64)((r.data[r.pos >> 3] >> (r.pos & 7)) & 1) << i;
    return v;
}

static u64 read_vbr(BitReader& r, u32 width) {
    u64 v = 0;
    for (u32 shift = 0;; shift += width - 1) {
        u64 chunk = read_fixed(r, width);
        v |= (chunk & ((1ull << (width - 1)) - 1)) << shift;
        if (!(chunk >> (width - 1)))
            return v;
    }
}

static void test_bit_fields() {
    static const u64 k_values[] = {0,          1,          31,         32,   0x7FFFFFFFull, 0xFFFFFFFFull,
                                   1ull << 32, 1ull << 63, ~0ull >> 1, ~0ull};
    static const u32 k_widths[] = {2, 4, 6, 8, 32};
    DxilBitWriter w;
    w.fixed(5, 3); // misalign everything that follows
    for (u32 v = 0; v < ARRAY_COUNT(k_values); v++) {
        w.fixed(k_values[v], 64);
        for (u32 k = 0; k < ARRAY_COUNT(k_widths); k++)
            w.vbr(k_values[v], k_widths[k]);
    }
    w.fixed(0x1FFFFFFFFull, 33);
    w.char6('z');
    w.char6('_');
    w.char6('7');
    w.align32();
    CHECK(!w.failed());
    CHECK(w.out.size % 4 == 0);
    BitReader r = {w.out.data, 0};
    CHECK(read_fixed(r, 3) == 5);
    for (u32 v = 0; v < ARRAY_COUNT(k_values); v++) {
        CHECK(read_fixed(r, 64) == k_values[v]);
        for (u32 k = 0; k < ARRAY_COUNT(k_widths); k++) {
            u64 got = read_vbr(r, k_widths[k]);
            if (got != k_values[v])
                printf("FAIL dxil writer: vbr%u of 0x%llx read back as 0x%llx\n", k_widths[k],
                       (unsigned long long)k_values[v], (unsigned long long)got);
            CHECK(got == k_values[v]);
        }
    }
    CHECK(read_fixed(r, 33) == 0x1FFFFFFFFull);
    CHECK(read_fixed(r, 6) == 25);
    CHECK(read_fixed(r, 6) == 63);
    CHECK(read_fixed(r, 6) == 59);
    CHECK(r.pos <= (u64)w.out.size * 8 && (u64)w.out.size * 8 - r.pos < 32);
    w.release();
}

// --- dxil.dll
// ------------------------------------------------------------------------------------------------

// A blob over memory we own, for the validator.
struct MemoryBlob : IDxcBlob {
    void* data;
    SIZE_T size;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDxcBlob)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return data; }
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return size; }
};

static DxcCreateInstanceProc dxc_entry(const wchar_t* dll) {
    HMODULE module = LoadLibraryW(dll);
    return module ? (DxcCreateInstanceProc)GetProcAddress(module, "DxcCreateInstance") : nullptr;
}

// Validates a container with dxil.dll; with `sign`, in place (dxil.dll then writes its digest). True
// if valid; prints the validator's messages otherwise.
static bool validate(IDxcValidator* validator, const char* what, DxilBytes& container, bool sign = false) {
    MemoryBlob blob;
    blob.data = container.data;
    blob.size = container.size;
    IDxcOperationResult* result = nullptr;
    HRESULT status = E_FAIL;
    UINT32 flags = sign ? DxcValidatorFlags_InPlaceEdit : DxcValidatorFlags_Default;
    if (SUCCEEDED(validator->Validate(&blob, flags, &result)) && result)
        result->GetStatus(&status);
    if (FAILED(status)) {
        IDxcBlobEncoding* errors = nullptr;
        if (result)
            result->GetErrorBuffer(&errors);
        printf("FAIL dxil writer: %s does not validate:\n%.*s\n", what,
               errors ? (int)errors->GetBufferSize() : 0,
               errors ? (const char*)errors->GetBufferPointer() : "");
        if (errors)
            errors->Release();
    }
    if (result)
        result->Release();
    return SUCCEEDED(status);
}

// The retail hash against dxil.dll: DXC output (signed by dxil.dll) must carry our digest.
static void check_retail_hash_on_dxc_output() {
    DxcCreateInstanceProc create = dxc_entry(L"dxcompiler.dll");
    IDxcCompiler3* compiler = nullptr;
    if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
        printf("skip dxil writer retail hash vs DXC: no dxcompiler.dll\n");
        return;
    }
    static const char k_source[] = "RWByteAddressBuffer o : register(u0);\n"
                                   "[numthreads(64, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {\n"
                                   "    o.Store(t.x * 4, t.x * 3 + 1);\n}\n";
    DxcBuffer source = {k_source, sizeof(k_source) - 1, DXC_CP_UTF8};
    const wchar_t* args[] = {L"-E", L"main", L"-T", L"cs_6_6"};
    IDxcResult* result = nullptr;
    IDxcBlob* object = nullptr;
    if (SUCCEEDED(compiler->Compile(&source, args, ARRAY_COUNT(args), nullptr, IID_PPV_ARGS(&result))))
        result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
    CHECK(object != nullptr);
    if (object) {
        const u8* p = (const u8*)object->GetBufferPointer();
        u32 size = (u32)object->GetBufferSize();
        u8 digest[16];
        dxil_hash_retail(p + 20, size - 20, digest);
        static const u8 k_zero[16] = {};
        if (memcmp(p + 4, k_zero, 16) == 0)
            printf("skip dxil writer retail hash vs DXC: DXC did not sign (no dxil.dll)\n");
        else
            CHECK(memcmp(digest, p + 4, 16) == 0);
        object->Release();
    }
    if (result)
        result->Release();
    compiler->Release();
}

// --- GPU
// ------------------------------------------------------------------------------------------------------

struct Gpu {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12CommandAllocator* allocator;
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    u64 fence_value;
    ID3D12Resource* output; // UAV, THREADS dwords
    ID3D12Resource* readback;
    ID3D12Resource* info;       // upload buffer read through a root SRV: INFO_VALUE(i)
    ID3D12DescriptorHeap* heap; // slot 0: raw UAV of `output`, slot 1: null Texture2D
    bool bypass;                // the runtime accepts the BYPASS digest
    bool wave32;                // compute can run waves of 32 lanes ([WaveSize(32)])
    bool mesh;                  // mesh shaders are supported
    bool native16;              // native 16-bit shader operations are supported
};

static void release(IUnknown* object) {
    if (object)
        object->Release();
}

static ID3D12Resource* make_buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags,
                                   D3D12_RESOURCE_STATES state, u32 bytes) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                               IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}

static bool gpu_init(Gpu& g, const char** why) {
    memset(&g, 0, sizeof(g));
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)))) {
        *why = "no D3D12 device";
        return false;
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_6};
    if (FAILED(g.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) ||
        sm.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
        *why = "no shader model 6.6";
        return false;
    }
    D3D12_FEATURE_DATA_BYTECODE_BYPASS_HASH_SUPPORTED bypass = {};
    g.bypass = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_BYTECODE_BYPASS_HASH_SUPPORTED, &bypass,
                                                       sizeof(bypass))) &&
               bypass.Supported;
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
    g.wave32 = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1))) &&
               o1.WaveOps && o1.WaveLaneCountMin <= 32 && o1.WaveLaneCountMax >= 32;
    D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4 = {};
    g.native16 = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof(o4))) &&
                 o4.Native16BitShaderOpsSupported;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7 = {};
    g.mesh = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7))) &&
             o7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g.output = make_buffer(g.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COMMON, THREADS * 4);
    g.readback = make_buffer(g.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_COPY_DEST, THREADS * 4);
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    g.info = make_buffer(g.device, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                         D3D12_RESOURCE_STATE_GENERIC_READ, THREADS * 4);
    if (!g.output || !g.readback || !g.info ||
        FAILED(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))) ||
        FAILED(
            g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator))) ||
        FAILED(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator, nullptr,
                                           IID_PPV_ARGS(&g.list))) ||
        FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence))) ||
        FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.heap)))) {
        *why = "cannot create D3D12 objects";
        return false;
    }
    g.list->Close();
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = THREADS;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    D3D12_CPU_DESCRIPTOR_HANDLE slot = g.heap->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateUnorderedAccessView(g.output, nullptr, &uav, slot);
    D3D12_SHADER_RESOURCE_VIEW_DESC null_texture = {};
    null_texture.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    null_texture.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    null_texture.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null_texture.Texture2D.MipLevels = 1;
    slot.ptr += g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g.device->CreateShaderResourceView(nullptr, &null_texture, slot);
    u32* p = nullptr;
    if (FAILED(g.info->Map(0, nullptr, (void**)&p))) {
        *why = "cannot map the upload buffer";
        return false;
    }
    for (u32 i = 0; i < THREADS; i++)
        p[i] = INFO_VALUE(i);
    g.info->Unmap(0, nullptr);
    return true;
}

static void gpu_release(Gpu& g) {
    release(g.heap);
    release(g.info);
    release(g.readback);
    release(g.output);
    release(g.fence);
    release(g.list);
    release(g.allocator);
    release(g.queue);
    release(g.device);
}

static ID3D12RootSignature* make_root(Gpu& g, const D3D12_ROOT_PARAMETER1* params, u32 count,
                                      D3D12_ROOT_SIGNATURE_FLAGS flags,
                                      const D3D12_STATIC_SAMPLER_DESC* sampler = nullptr) {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs = {};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = count;
    rs.Desc_1_1.pParameters = params;
    rs.Desc_1_1.Flags = flags;
    rs.Desc_1_1.NumStaticSamplers = sampler ? 1 : 0;
    rs.Desc_1_1.pStaticSamplers = sampler;
    ID3DBlob* blob = nullptr;
    ID3D12RootSignature* root = nullptr;
    if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&rs, &blob, nullptr)))
        g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                      IID_PPV_ARGS(&root));
    release(blob);
    return root;
}

static void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES before,
                    D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER rb = {};
    rb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    rb.Transition.pResource = r;
    rb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    rb.Transition.StateBefore = before;
    rb.Transition.StateAfter = after;
    list->ResourceBarrier(1, &rb);
}

// How a compute test binds its resources.
enum Binding { BIND_ROOT_UAV, BIND_HEAP, BIND_ROOT_UAV_AND_CONSTANTS, BIND_SAMPLE };

// Creates the pipeline (false if the runtime refuses it), runs one group and reads the output back.
static bool run_compute(Gpu& g, const char* what, const DxilBytes& code, Binding binding,
                        const u32* constants, u32* out) {
    D3D12_ROOT_PARAMETER1 params[2] = {};
    u32 count = 0;
    D3D12_ROOT_SIGNATURE_FLAGS flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.RegisterSpace = 102;
    if (binding == BIND_HEAP) {
        flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    } else if (binding == BIND_SAMPLE) {
        flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor.RegisterSpace = 101;
        count = 2;
    } else {
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        count = 1;
        if (binding == BIND_ROOT_UAV_AND_CONSTANTS) {
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[1].Constants.RegisterSpace = 100;
            params[1].Constants.Num32BitValues = 8;
            count = 2;
        }
    }
    ID3D12RootSignature* root =
        make_root(g, params, count, flags, binding == BIND_SAMPLE ? &sampler : nullptr);
    if (!root) {
        printf("FAIL dxil writer: %s: cannot create the root signature\n", what);
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = root;
    pd.CS.pShaderBytecode = code.data;
    pd.CS.BytecodeLength = code.size;
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        printf("FAIL dxil writer: %s: pipeline creation failed (0x%08lx)\n", what, (unsigned long)hr);
        release(root);
        return false;
    }
    g.allocator->Reset();
    g.list->Reset(g.allocator, pso);
    barrier(g.list, g.output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->SetComputeRootSignature(root);
    if (binding == BIND_HEAP) {
        g.list->SetDescriptorHeaps(1, &g.heap);
    } else if (binding == BIND_SAMPLE) {
        g.list->SetDescriptorHeaps(1, &g.heap);
        g.list->SetComputeRootUnorderedAccessView(0, g.output->GetGPUVirtualAddress());
        g.list->SetComputeRootShaderResourceView(1, g.info->GetGPUVirtualAddress());
    } else {
        g.list->SetComputeRootUnorderedAccessView(0, g.output->GetGPUVirtualAddress());
        if (binding == BIND_ROOT_UAV_AND_CONSTANTS)
            g.list->SetComputeRoot32BitConstants(1, 8, constants, 0);
    }
    g.list->Dispatch(1, 1, 1);
    barrier(g.list, g.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->CopyResource(g.readback, g.output);
    barrier(g.list, g.output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    g.list->Close();
    ID3D12CommandList* lists[] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.fence_value);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g.fence->SetEventOnCompletion(g.fence_value, done);
    WaitForSingleObject(done, 10000);
    CloseHandle(done);
    release(pso);
    release(root);
    if (g.fence->GetCompletedValue() < g.fence_value) {
        printf("FAIL dxil writer: %s: the GPU did not finish\n", what);
        return false;
    }
    u32* p = nullptr;
    D3D12_RANGE range = {0, THREADS * 4};
    if (FAILED(g.readback->Map(0, &range, (void**)&p)))
        return false;
    memcpy(out, p, THREADS * 4);
    D3D12_RANGE none = {0, 0};
    g.readback->Unmap(0, &none);
    return true;
}

// With `depth`, the pipeline has a D32 depth target (for pixel shaders that write SV_Depth).
static bool make_graphics_pipeline(Gpu& g, const DxilBytes& vs, const DxilBytes& ps, bool depth = false) {
    ID3D12RootSignature* root =
        make_root(g, nullptr, 0, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    if (!root)
        return false;
    D3D12_INPUT_ELEMENT_DESC input = {
        "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = root;
    pd.VS = {vs.data, vs.size};
    pd.PS = {ps.data, ps.size};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.InputLayout = {&input, 1};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    if (depth) {
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    }
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = g.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(hr))
        printf("FAIL dxil writer: graphics pipeline creation failed (0x%08lx)\n", (unsigned long)hr);
    release(pso);
    release(root);
    return SUCCEEDED(hr);
}

static u32 g_validated, g_pipelines, g_runs;

// SLUDGE_DXIL_TEST_DUMP=<dir> writes every container there (for dxc -dumpbin / dxv).
static void dump(const char* name, const DxilBytes& code) {
    char dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("SLUDGE_DXIL_TEST_DUMP", dir, sizeof(dir));
    if (n == 0 || n >= sizeof(dir))
        return;
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s\\%s.dxil", dir, name);
    FILE* f = fopen(path, "wb");
    if (f) {
        fwrite(code.data, 1, code.size, f);
        fclose(f);
    }
}

// A mesh + pixel pipeline through a pipeline state stream.
static bool make_mesh_pipeline(Gpu& g, const DxilBytes& ms, const DxilBytes& ps) {
    ID3D12Device2* device2 = nullptr;
    if (FAILED(g.device->QueryInterface(IID_PPV_ARGS(&device2))))
        return false;
    ID3D12RootSignature* root = make_root(g, nullptr, 0, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    // Subobjects are pointer-aligned: the type, then the payload.
    struct alignas(void*) RootSub {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        ID3D12RootSignature* root;
    };
    struct alignas(void*) ShaderSub {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        D3D12_SHADER_BYTECODE code;
    };
    struct alignas(void*) TargetsSub {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        D3D12_RT_FORMAT_ARRAY formats;
    };
    struct alignas(void*) RasterSub {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        D3D12_RASTERIZER_DESC desc;
    };
    struct Stream {
        RootSub root;
        ShaderSub ms;
        ShaderSub ps;
        TargetsSub targets;
        RasterSub raster;
    } stream = {};
    stream.root.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
    stream.root.root = root;
    stream.ms.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
    stream.ms.code = {ms.data, ms.size};
    stream.ps.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
    stream.ps.code = {ps.data, ps.size};
    stream.targets.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    stream.targets.formats.NumRenderTargets = 1;
    stream.targets.formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    stream.raster.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
    stream.raster.desc.FillMode = D3D12_FILL_MODE_SOLID;
    stream.raster.desc.CullMode = D3D12_CULL_MODE_NONE;
    stream.raster.desc.DepthClipEnable = TRUE;
    D3D12_PIPELINE_STATE_STREAM_DESC sd = {sizeof(stream), &stream};
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = root ? device2->CreatePipelineState(&sd, IID_PPV_ARGS(&pso)) : E_FAIL;
    if (FAILED(hr))
        printf("FAIL dxil writer: mesh pipeline creation failed (0x%08lx)\n", (unsigned long)hr);
    release(pso);
    release(root);
    release(device2);
    return SUCCEEDED(hr);
}

static void check_store_output(const char* what, const u32* out) {
    u32 wrong = 0;
    for (u32 i = 0; i < THREADS; i++)
        if (out[i] != i * 3 + 1 && wrong++ < 4)
            printf("FAIL dxil writer: %s: out[%u] = %u, expected %u\n", what, i, out[i], i * 3 + 1);
    CHECK(wrong == 0);
}

// Large programs: one the GPU checks, one for build throughput and validation at scale.
static void test_large(Gpu* g) {
    DxcCreateInstanceProc create_validator = dxc_entry(L"dxil.dll");
    IDxcValidator* validator = nullptr;
    if (!create_validator || FAILED(create_validator(CLSID_DxcValidator, IID_PPV_ARGS(&validator))))
        validator = nullptr;
    static const u32 k_steps[2] = {2000, 60000};
    for (u32 i = 0; i < 2; i++) {
        DxilBytes code;
        double ms = 0;
        bool built = build_big_cs(k_steps[i], &code, &ms);
        CHECK(built);
        if (!built) {
            code.release();
            continue;
        }
        printf("dxil writer: program of %u steps: %u bytes, built in %.2f ms\n", k_steps[i], code.size, ms);
        char what[64];
        snprintf(what, sizeof(what), "program of %u steps", k_steps[i]);
        if (validator) {
            bool valid = validate(validator, what, code);
            CHECK(valid);
            g_validated += valid;
        }
        if (i == 0 && g && g->bypass) {
            u32 out[THREADS];
            bool ran = run_compute(*g, what, code, BIND_ROOT_UAV, nullptr, out);
            CHECK(ran);
            u32 wrong = 0;
            for (u32 t = 0; ran && t < THREADS; t++)
                if (out[t] != big_expected(t, k_steps[i]) && wrong++ < 4)
                    printf("FAIL dxil writer: %s: out[%u] = %u, expected %u\n", what, t, out[t],
                           big_expected(t, k_steps[i]));
            CHECK(wrong == 0);
            g_runs += ran;
        }
        code.release();
    }
    if (validator)
        validator->Release();
}

// --- the test
// ---------------------------------------------------------------------------------------------------

void test_dxil_writer() {
    test_bit_fields();
    // Bitstream basics: VBR and fixed fields round to whole words, blocks patch their length.
    {
        DxilBitWriter w;
        w.magic('B', 'C', 0xC0, 0xDE);
        w.enter_block(8, 3);
        u64 ops[2] = {1, 1000};
        w.record(7, ops, 2);
        w.end_block();
        CHECK(!w.failed());
        CHECK(w.out.size % 4 == 0 && w.out.size >= 12);
        u32 length = 0;
        memcpy(&length, w.out.data + 8, 4);
        CHECK(length * 4 + 12 == w.out.size);
        w.release();
    }

    // Build every shader with both digests.
    enum : u32 {
        S_STORE_ROOT,
        S_STORE_HEAP,
        S_VS,
        S_PS,
        S_FLOW,
        S_MS,
        S_MESH_PS,
        S_SAMPLE,
        S_STORE16,
        S_EDGE_CS,
        S_EDGE_VS,
        S_EDGE_PS,
        S_COUNT
    };
    static const char* const k_names[S_COUNT] = {"store_root", "store_heap", "vs",      "ps",
                                                 "flow",       "ms",         "mesh_ps", "sample",
                                                 "store16",    "edge_cs",    "edge_vs", "edge_ps"};
    DxilBytes code[S_COUNT][2];
    bool built = true;
    for (u32 h = 0; h < 2; h++) {
        DxilHashMode hash = h ? DXIL_HASH_RETAIL : DXIL_HASH_BYPASS;
        built &= build_store_cs(false, hash, &code[S_STORE_ROOT][h]);
        built &= build_store_cs(true, hash, &code[S_STORE_HEAP][h]);
        built &= build_vs(hash, &code[S_VS][h]);
        built &= build_ps(hash, &code[S_PS][h]);
        built &= build_flow_cs(hash, &code[S_FLOW][h]);
        built &= build_ms(hash, &code[S_MS][h]);
        built &= build_mesh_ps(hash, &code[S_MESH_PS][h]);
        built &= build_sample_cs(hash, &code[S_SAMPLE][h]);
        built &= build_store16_cs(hash, &code[S_STORE16][h]);
        built &= build_edge_cs(hash, &code[S_EDGE_CS][h]);
        built &= build_edge_vs(hash, &code[S_EDGE_VS][h]);
        built &= build_edge_ps(hash, &code[S_EDGE_PS][h]);
    }
    CHECK(built);

    // dxil.dll: zero validation errors, and the digest it writes equals our retail hash.
    check_retail_hash_on_dxc_output();
    DxcCreateInstanceProc create_validator = dxc_entry(L"dxil.dll");
    IDxcValidator* validator = nullptr;
    if (built && create_validator &&
        SUCCEEDED(create_validator(CLSID_DxcValidator, IID_PPV_ARGS(&validator)))) {
        for (u32 s = 0; s < S_COUNT; s++) {
            dump(k_names[s], code[s][0]);
            bool valid = validate(validator, k_names[s], code[s][0]);
            CHECK(valid);
            g_validated += valid;
            DxilBytes signed_copy;
            signed_copy.append(code[s][1].data, code[s][1].size);
            if (validate(validator, k_names[s], signed_copy, true))
                CHECK(memcmp(signed_copy.data + 4, code[s][1].data + 4, 16) == 0);
            signed_copy.release();
        }
        validator->Release();
    } else if (built) {
        printf("skip dxil writer validation: no dxil.dll\n");
    }

    // The runtime and the GPU.
    Gpu g = {};
    const char* why = "";
    bool gpu = built && gpu_init(g, &why);
    if (gpu) {
        u32 out[THREADS];
        for (u32 h = 0; h < 2; h++) {
            if (h == 0 && !g.bypass) {
                printf("skip dxil writer BYPASS digest: not supported by this runtime\n");
                continue;
            }
            const char* hash = h ? "retail hash" : "BYPASS";
            char what[64];
            snprintf(what, sizeof(what), "root UAV compute (%s)", hash);
            bool ran = run_compute(g, what, code[S_STORE_ROOT][h], BIND_ROOT_UAV, nullptr, out);
            CHECK(ran);
            if (ran)
                check_store_output(what, out);
            g_runs += ran;

            snprintf(what, sizeof(what), "heap compute (%s)", hash);
            ran = run_compute(g, what, code[S_STORE_HEAP][h], BIND_HEAP, nullptr, out);
            CHECK(ran);
            if (ran)
                check_store_output(what, out);
            g_runs += ran;

            if (g.native16) {
                snprintf(what, sizeof(what), "16-bit compute (%s)", hash);
                ran = run_compute(g, what, code[S_STORE16][h], BIND_ROOT_UAV, nullptr, out);
                CHECK(ran);
                if (ran)
                    check_store_output(what, out);
                g_runs += ran;
            } else if (h == 1) {
                printf("skip dxil writer 16-bit compute: no native 16-bit shader ops\n");
            }

            snprintf(what, sizeof(what), "sampling compute (%s)", hash);
            ran = run_compute(g, what, code[S_SAMPLE][h], BIND_SAMPLE, nullptr, out);
            CHECK(ran);
            u32 sample_wrong = 0;
            for (u32 t = 0; ran && t < THREADS; t++)
                if (out[t] != INFO_VALUE(t) && sample_wrong++ < 4)
                    printf("FAIL dxil writer: %s: out[%u] = %u, expected %u\n", what, t, out[t],
                           INFO_VALUE(t));
            CHECK(sample_wrong == 0);
            g_runs += ran;

            if (g.wave32) {
                snprintf(what, sizeof(what), "flow compute (%s)", hash);
                u32 constants[8] = {FLOW_X, FLOW_Y};
                ran = run_compute(g, what, code[S_FLOW][h], BIND_ROOT_UAV_AND_CONSTANTS, constants, out);
                CHECK(ran);
                u32 wrong = 0;
                for (u32 t = 0; ran && t < THREADS; t++)
                    if (out[t] != flow_expected(t) && wrong++ < 4)
                        printf("FAIL dxil writer: %s: out[%u] = %u, expected %u\n", what, t, out[t],
                               flow_expected(t));
                CHECK(wrong == 0);
                g_runs += ran;
            } else if (h == 1) {
                printf("skip dxil writer flow compute: no waves of 32 lanes\n");
            }

            snprintf(what, sizeof(what), "edge-case compute (%s)", hash);
            ran = run_compute(g, what, code[S_EDGE_CS][h], BIND_HEAP, nullptr, out);
            CHECK(ran);
            u32 edge_wrong = 0;
            for (u32 t = 0; ran && t < THREADS; t++)
                if (out[t] != edge_expected(t) && edge_wrong++ < 4)
                    printf("FAIL dxil writer: %s: out[%u] = 0x%x, expected 0x%x\n", what, t, out[t],
                           edge_expected(t));
            CHECK(edge_wrong == 0);
            g_runs += ran;

            bool linked = make_graphics_pipeline(g, code[S_VS][h], code[S_PS][h]);
            CHECK(linked);
            g_pipelines += linked;
            linked = make_graphics_pipeline(g, code[S_EDGE_VS][h], code[S_EDGE_PS][h], true);
            CHECK(linked);
            g_pipelines += linked;
            if (g.mesh) {
                linked = make_mesh_pipeline(g, code[S_MS][h], code[S_MESH_PS][h]);
                CHECK(linked);
                g_pipelines += linked;
            } else if (h == 1) {
                printf("skip dxil writer mesh pipeline: no mesh shaders\n");
            }
        }
    } else if (built) {
        printf("skip dxil writer GPU runs: %s\n", why);
    }
    test_large(gpu ? &g : nullptr);
    gpu_release(g);
    printf("dxil writer: %u shaders validated, %u compute runs, %u graphics pipelines\n", g_validated, g_runs,
           g_pipelines);
    for (u32 s = 0; s < S_COUNT; s++)
        for (u32 h = 0; h < 2; h++)
            code[s][h].release();
}
