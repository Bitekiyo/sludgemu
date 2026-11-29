// The IR front end (shader/translate_ir.h) on small console compute programs (assembled from the RDNA 2
// source in the comments): what the module looks like after ir_optimize where the model promises folding
// (vector writes under a full EXEC are plain, SCC results nobody reads cost no wave operation), the shader
// description, and the failures that send a program to the HLSL path. Whether the modules compute the
// right thing is for the GPU tests once they are lowered to DXIL; shader_lanes_test checks every program
// it runs through the front end for structure.

#include <string.h>

#include "shader/rdna.h"
#include "shader/text.h"
#include "shader/translate_ir.h"
#include "test.h"

// One console wave of 64 lanes (two per desktop thread), user data s[0:1] a root UAV.
static ShaderInfo wave64_info() {
    ShaderInfo info;
    memset(&info, 0, sizeof(info));
    info.stage = SHADER_COMPUTE;
    info.user_sgprs = 2;
    info.parameter_count = 1;
    info.parameters[0].kind = USER_DATA_ROOT_UAV;
    info.parameters[0].sgpr = 0;
    info.parameters[0].dwords = 2;
    info.resource_heap_sgpr = NO_HEAP_SGPR;
    info.sampler_heap_sgpr = NO_HEAP_SGPR;
    info.threads[0] = 64;
    info.threads[1] = info.threads[2] = 1;
    info.thread_id_count = 1;
    info.wave_size = 64;
    return info;
}

#define STORE_V4  0xe0701000, 0x80000402 // buffer_store_dword v4, v2, s[0:3], 0 offen
#define END       0xbf810000             // s_endpgm
#define ADD_V4_V0 0x4a0800ff, 0x000003e8 // v_add_nc_u32_e32 v4, 0x3e8, v0

// A vector write while EXEC is the starting one is a plain value: no select survives.
static const u32 k_full_exec[] = {ADD_V4_V0, STORE_V4, END};

// Under a partial EXEC whose other lanes are read later (the store after EXEC is all set again), the write
// keeps the other lanes: a select.
static const u32 k_partial_exec[] = {
    0xbefe0391, // s_mov_b32 exec_lo, 17
    ADD_V4_V0,  // v_add_nc_u32_e32 v4, 0x3e8, v0
    0xbefe04c1, // s_mov_b64 exec, -1
    STORE_V4,   END,
};

// A bitwise operation on masks writes SCC = any lane set (a wave operation). Nothing reads it here...
static const u32 k_dead_scc[] = {
    0x7d8800a8,             // v_cmp_gt_u32_e32 vcc, 40, v0
    0x878a7e6a,             // s_and_b64 s[10:11], vcc, exec
    0xd5010004, 0x00290280, // v_cndmask_b32_e64 v4, 0, 1, s[10:11]
    STORE_V4,   END,
};

// ... and here a branch does.
static const u32 k_live_scc[] = {
    0x7d8800a8,             // v_cmp_gt_u32_e32 vcc, 40, v0
    0x878a7e6a,             // s_and_b64 s[10:11], vcc, exec
    0xbf850001,             // s_cbranch_scc1 1 (over the v_mov)
    0x7e080280,             // v_mov_b32_e32 v4, 0
    0xd5010004, 0x00290280, // v_cndmask_b32_e64 v4, 0, 1, s[10:11]
    STORE_V4,   END,
};

// Cross-lane instructions. v1 = v0 * 4 (the lane's byte address) for the permutes, M0 = 0 for the counters.
#define LANE_ADDRESS 0x34020082 // v_lshlrev_b32_e32 v1, 2, v0
#define M0_ZERO      0xbefc0380 // s_mov_b32 m0, 0

// ds_bpermute_b32: a lane read whose half (two lanes per thread) depends on the address.
static const u32 k_bpermute[] = {
    LANE_ADDRESS,
    0xdacc0004, 0x04000001, // ds_bpermute_b32 v4, v1, v0 offset:4
    STORE_V4,   END,
};

// ds_append under the starting EXEC (all 64 lanes): the count and the first lane fold, one atomic add of
// 64 at dword (0 + 8) / 4 by lane 0; ds_consume subtracts.
static const u32 k_append[] = {
    M0_ZERO,
    0xd8f80008, 0x04000000, // ds_append v4 offset:8
    STORE_V4,   END,
};
static const u32 k_consume[] = {
    M0_ZERO,
    0xd8f40000, 0x04000000, // ds_consume v4
    STORE_V4,   END,
};

// Not translated (as in the HLSL front end): ds_swizzle_b32, and the counters in GDS.
static const u32 k_swizzle[] = {
    0xd8d4041f, 0x04000000, // ds_swizzle_b32 v4, v0 offset:swizzle(SWAP,1)
    STORE_V4,   END,
};
static const u32 k_gds_append[] = {
    M0_ZERO,
    0xd8fa0000, 0x04000000, // ds_append v4 gds
    STORE_V4,   END,
};

// Two DPP reads of the same register with the same pattern, without FI: the source lanes' EXEC test is
// known (every lane runs) and the second read is the first one's.
static const u32 k_dpp_twice[] = {
    0x4a0800fa, 0xff00b100, // v_add_nc_u32_dpp v4, v0, v0 quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf
    0x4a0a00fa, 0xff00b100, // v_add_nc_u32_dpp v5, v0, v0 quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf
    0x4a080b04,             // v_add_nc_u32_e32 v4, v4, v5
    STORE_V4,   END,
};

// Counting the active lanes under the starting EXEC folds to 64.
static const u32 k_count_exec[] = {
    0xbe84107e, // s_bcnt1_i32_b64 s4, exec
    0x7e080204, // v_mov_b32_e32 v4, s4
    STORE_V4,   END,
};

static bool translate_with(IrModule* ir, const u32* code, u32 size, const ShaderInfo& info, bool stub_memory,
                           IrShaderDesc* desc, TranslatedShader* out, Text* dump) {
    IrTranslateOptions options = {};
    options.stub_memory = stub_memory;
    bool ok = shader_translate_ir(code, size, info, {32, 32}, ir, desc, out, &options);
    if (!ok)
        return false;
    char error[256];
    if (!ir_verify(ir, error, sizeof(error))) {
        printf("FAIL shader IR front end: ir_verify: %s\n", error);
        g_failures++;
    }
    dump->clear();
    ir_dump(ir, dump);
    return true;
}

static bool translate(IrModule* ir, const u32* code, u32 size, bool stub_memory, IrShaderDesc* desc,
                      TranslatedShader* out, Text* dump) {
    return translate_with(ir, code, size, wave64_info(), stub_memory, desc, out, dump);
}

static u32 count_text(const char* text, const char* what) {
    u32 n = 0;
    for (const char* p = strstr(text, what); p; p = strstr(p + 1, what))
        n++;
    return n;
}

static void test_cross_lane(IrModule* ir, IrShaderDesc* desc, TranslatedShader* out, Text* dump) {
    // ds_bpermute_b32 with two lanes per thread: per half, reads of both halves' register at the named
    // lane, picked by the reader's address (lane 31 of the first half names lane 32 here), and of both
    // EXEC dwords, which fold: every lane runs.
    CHECK(translate(ir, k_bpermute, sizeof(k_bpermute), true, desc, out, dump));
    CHECK(count_text(dump->data, "waveReadLaneAt") == 4);
    // Waves of 32: one read; the EXEC test reads a constant (every lane runs) and folds.
    ShaderInfo info32 = wave64_info();
    info32.wave_size = 32;
    info32.threads[0] = 32;
    CHECK(translate_with(ir, k_bpermute, sizeof(k_bpermute), info32, true, desc, out, dump));
    CHECK(count_text(dump->data, "waveReadLaneAt") == 1);

    ShaderInfo lds = wave64_info();
    lds.lds_bytes = 64;
    CHECK(translate_with(ir, k_append, sizeof(k_append), lds, true, desc, out, dump));
    CHECK(strstr(dump->data, "atomicrmw add @lds0[2], i32 64") != nullptr);
    CHECK(count_text(dump->data, "waveReadLaneAt") == 1);
    CHECK(strstr(dump->data, "waveActiveBallot") == nullptr);
    CHECK(translate_with(ir, k_consume, sizeof(k_consume), lds, true, desc, out, dump));
    CHECK(strstr(dump->data, "atomicrmw add @lds0[0], i32 -64") != nullptr);
    // The counters are not memory instructions to the IR front end: only the store fails unstubbed.
    CHECK(!translate_with(ir, k_append, sizeof(k_append), lds, false, desc, out, dump));
    CHECK(strstr(out->error, "buffer_store_dword") != nullptr);

    CHECK(!translate_with(ir, k_swizzle, sizeof(k_swizzle), lds, true, desc, out, dump));
    CHECK(strstr(out->error, "unsupported ds_swizzle_b32") != nullptr);
    CHECK(!translate_with(ir, k_gds_append, sizeof(k_gds_append), lds, true, desc, out, dump));
    CHECK(strstr(out->error, "GDS access") != nullptr);

    // One read per half (two lanes per thread): the EXEC tests fold, the second instruction reuses them.
    CHECK(translate(ir, k_dpp_twice, sizeof(k_dpp_twice), true, desc, out, dump));
    CHECK(count_text(dump->data, "waveReadLaneAt") == 2);

    CHECK(translate(ir, k_count_exec, sizeof(k_count_exec), true, desc, out, dump));
    CHECK(strstr(dump->data, "store i32 64") != nullptr);
    CHECK(strstr(dump->data, "unaryBits") == nullptr);
}

void test_shader_translate_ir() {
    rdna_init();
    IrModule* ir = ir_create();
    IrShaderDesc desc;
    TranslatedShader out = {};
    Text dump = {};

    CHECK(translate(ir, k_full_exec, sizeof(k_full_exec), true, &desc, &out, &dump));
    CHECK(strstr(dump.data, "add i32") != nullptr);
    CHECK(strstr(dump.data, "select") == nullptr);
    // A wave64 program's console wave is one desktop wave of 32 threads.
    CHECK(desc.desc.kind == DXIL_SHADER_COMPUTE && desc.desc.wave_size == 32);
    CHECK(desc.desc.numthreads[0] == 32 && desc.desc.numthreads[1] == 1 && desc.desc.numthreads[2] == 1);
    CHECK(desc.insts_final <= desc.insts_built);

    CHECK(translate(ir, k_partial_exec, sizeof(k_partial_exec), true, &desc, &out, &dump));
    CHECK(strstr(dump.data, "select") != nullptr);

    CHECK(translate(ir, k_dead_scc, sizeof(k_dead_scc), true, &desc, &out, &dump));
    CHECK(strstr(dump.data, "waveAnyTrue") == nullptr);
    CHECK(translate(ir, k_live_scc, sizeof(k_live_scc), true, &desc, &out, &dump));
    CHECK(strstr(dump.data, "waveAnyTrue") != nullptr);
    CHECK((desc.desc.flags & DXIL_FLAG_WAVE_OPS) != 0);

    test_cross_lane(ir, &desc, &out, &dump);

    // Memory instructions aren't ported: the program takes the HLSL path, and says why.
    CHECK(!translate(ir, k_full_exec, sizeof(k_full_exec), false, &desc, &out, &dump));
    CHECK(strstr(out.error, "buffer_store_dword") != nullptr);
    // Only compute programs so far.
    ShaderInfo info = wave64_info();
    info.stage = SHADER_PIXEL;
    CHECK(!shader_translate_ir(k_full_exec, sizeof(k_full_exec), info, {32, 32}, ir, &desc, &out));

    dump.release();
    out.hlsl.release();
    ir_destroy(ir);
}
