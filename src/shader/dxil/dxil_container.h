// DXBC container writer for DXIL shaders.
//
// A container is a header ('DXBC', a 16-byte digest, version 1.0, total size, part offsets) followed by
// four-character-code parts. The runtime needs SFI0 (feature bits), ISG1/OSG1 (input/output
// signatures, also for compute, empty), PSG1 for mesh shaders with per-primitive outputs, PSV0
// (pipeline state validation: stage facts, the root-bound resources it checks the root signature
// against, signature tables) and DXIL (program header + bitcode). Everything comes from the same
// DxilShaderDesc that wrote the module's metadata (dxil_shader.h).
//
// The digest: Agility SDK 1.615+ accepts the documented BYPASS value (16 bytes of 0x01) and then does
// not check it, regardless of developer mode; the alternative is the "retail" hash dxil.dll writes when
// it validates, re-implemented here from DXC's open-source DxilHash.cpp (see THIRD_PARTY.md), for
// runtimes that lack the bypass (D3D12_FEATURE_BYTECODE_BYPASS_HASH_SUPPORTED).
//
// PSV0 is written as version 3 (what validator version 1.8, dx.valver of our modules, implies).

#pragma once

#include "common/types.h"
#include "shader/dxil/dxil_buffer.h"
#include "shader/dxil/dxil_shader.h"

enum DxilHashMode : u8 {
    DXIL_HASH_BYPASS,
    DXIL_HASH_RETAIL,
};

// DXC's retail container hash (a modified MD5) of `data`; containers hash bytes [20, size).
void dxil_hash_retail(const u8* data, u32 size, u8 digest[16]);

// Writes the container for `desc` around `bitcode` (from dxil_module_write) into `out` (appended).
// `groupshared_bytes` is dxil_groupshared_bytes of the module (mesh shaders report it in PSV0).
// False with a reason in `error` for descriptions the writer does not support.
bool dxil_write_container(const DxilShaderDesc& desc, const u8* bitcode, u32 bitcode_size,
                          u32 groupshared_bytes, DxilHashMode hash, DxilBytes* out, char* error,
                          u32 error_size);

// The part `fourcc` ("ISG1", "OSG1", "PSV0", ...) of a container (ours or DXC's): its data and size, false
// if the container has none or is malformed. For comparisons in tests and tools.
bool dxil_container_part(const u8* container, u32 size, const char* fourcc, const u8** part, u32* part_size);

// The whole path: shader metadata into `m` for its definition `entry`, bitcode, container.
bool dxil_build_shader(DxilModule* m, DxilValue entry, const DxilShaderDesc& desc, DxilHashMode hash,
                       DxilBytes* out, char* error, u32 error_size);
