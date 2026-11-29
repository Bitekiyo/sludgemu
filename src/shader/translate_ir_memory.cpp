// Console shader translation to the IR: memory instructions (scalar and buffer loads, images, LDS, global
// memory). Not ported yet: programs using them take the HLSL path. The port mirrors translate_memory.cpp
// with the resource helpers of translate_ir_internal.h.

#include <string.h>

#include "shader/translate_ir_internal.h"

// Development stand-in (IrTranslateOptions::stub_memory) with the data flow of a memory access, so that
// coverage reports see the rest of the program and its instruction counts mean something: every source
// register is stored to a sink (a side effect, which keeps what computes it alive) and every destination
// register gets a value read from it (unknown, so nothing folds through it).
static bool stub(IrTranslator& x, const RdnaInst& in) {
    if (x.stub_sink == ~0u)
        x.stub_sink = ir_array(x.m, IR_ARRAY_GROUPSHARED, 64);
    // Vector registers read, store data (in dst[0]) included.
    u8 read[256] = {};
    vector_registers_read(in, read);
    for (u32 r = 0; r < 256; r++)
        if (read[r])
            ir_store(x.m, x.stub_sink, x.k(0), ti_vgpr(x, r));
    for (u32 i = 0; i < in.num_src; i++) {
        const RdnaOperand& o = in.src[i];
        u32 count = o.count ? o.count : 1u;
        for (u32 k = 0; k < count && k < 16 && is_scalar_register(o); k++)
            ir_store(x.m, x.stub_sink, x.k(0), ti_sgpr(x, o.reg + k));
    }
    if (strstr(rdna_op_name(in.op), "store"))
        return true; // writes no register
    for (u32 d = 0; d < 2; d++) {
        const RdnaOperand& o = in.dst[d];
        u32 count = o.count ? o.count : 1u;
        for (u32 k = 0; k < count; k++) {
            IrVal v = ir_load(x.m, x.stub_sink, x.k((d * 16 + k + 1) & 63));
            if (o.kind == OPND_VGPR)
                ti_write_vgpr(x, in, o.reg + k, v);
            else if (o.kind == OPND_SGPR || (o.kind == OPND_SPECIAL && o.reg < 128))
                ti_write_sgpr(x, o, k, v);
        }
    }
    return true;
}

bool ti_emit_memory(IrTranslator& x, const RdnaInst& in) {
    if (x.stub_memory)
        return stub(x, in);
    translator_fail(x.t, "IR: %s at 0x%x (memory instructions are not ported yet)", rdna_op_name(in.op),
                    in.offset);
    return false;
}
