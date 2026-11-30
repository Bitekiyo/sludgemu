// Lowering the shader IR (shader/ir.h) to a DXIL container.
//
// The IR already is DXIL's instruction set (scalar LLVM 3.7 instructions and dx.op calls), so lowering
// is one walk over the optimized module that writes each instruction through the module writer
// (dxil_module.h): types and dx.op declarations are made on first use and cached, constants are mapped
// up front, phis get their incoming values once every block is written, and the container comes from
// the same DxilShaderDesc that writes the metadata (dxil_container.h).
//
// Blocks keep the IR's layout order in the output, but they are filled in reverse post order, so every
// non-phi operand (defined in a dominating block) already has its DXIL value when it is used; phis are
// the only forward references the writer needs.
//
// Shader flags the instructions imply (64-bit integers, doubles, native 16-bit types, wave ops, heap
// indexing, msad, residency checks, advanced texture ops incl. register texel offsets, derivatives in
// mesh and amplification shaders, ray queries, ...) are added to the description's flags: the validator
// recomputes them from the module and rejects any difference, and only the lowering sees every instruction.
// Flags that follow from the description itself (resources, signatures) stay the front end's.
//
// One DxilLowering per worker: it keeps its module and pools between programs, so lowering allocates
// nothing per instruction once warm. Not thread safe.

#pragma once

#include "common/types.h"
#include "shader/dxil/dxil_buffer.h"
#include "shader/dxil/dxil_container.h"
#include "shader/dxil/dxil_shader.h"

struct IrModule;
struct DxilLowering;

DxilLowering* dxil_lowering_create();
void dxil_lowering_destroy(DxilLowering* l);

// Float binops carry DXC's default fast-math flags ("fast", what HLSL without `precise` compiles to,
// and what the HLSL path produces); precise mode writes them without flags and marks float dx.op calls
// dx.precise, as DXC does with -Gis. Default: fast.
void dxil_lowering_set_precise(DxilLowering* l, bool precise);

// Lowers `ir` (after ir_optimize) into a container appended to `out`. False with a reason in `error`
// (an unoptimized or failed module, an operation the writer cannot express, a description the
// container writer rejects); `out` is then left as it was.
bool dxil_from_ir(DxilLowering* l, const IrModule* ir, const DxilShaderDesc& desc, DxilHashMode hash,
                  DxilBytes* out, char* error, u32 error_size);

// What the last successful dxil_from_ir produced, for measurements and tests.
struct DxilLoweringStats {
    u32 instructions; // DXIL instructions written (cmpxchg counts its extractvalue)
    u32 blocks;
    u32 functions;     // dx.op declarations
    u64 implied_flags; // DXIL_FLAG_* the instructions added to the description's
    u32 bitcode_bytes; // the DXIL program, without the container
};
DxilLoweringStats dxil_lowering_stats(const DxilLowering* l);

// The constant fields of %dx.types.ResBind and %dx.types.ResourceProperties for ir_const_struct, so
// the front end can make handles without knowing the encodings:
//     u32 bind[4];  dxil_resource_bind_fields(resource, bind);  ir_const_struct(m, IR_RESBIND, bind, 4)
//     u32 props[2]; dxil_resource_properties_fields(resource, props); ir_const_struct(m, IR_RESPROPS, ...)
// (declared in dxil_shader.h, which this header includes).
