#pragma once

#include "gpu/console_layout.h"
#include "gpu/gpu.h"

// Detiling console textures on the GPU (shaders/untile.hlsl): a compute pass reads a subresource's
// elements from title memory where the console layout puts them and writes them in the desktop
// footprint layout, for a copy into the desktop texture. Nothing touches texel data on the CPU.

// Records detiling one subresource. `source` is the desktop GPU address the subresource's addressing
// counts from (the texture's start in title memory, through a window); `destination` receives rows of
// `row_pitch` bytes, depth slices `slice_pitch` apart (4-byte aligned). The list must allow compute
// work; the root signature and pipeline are set here, so callers set theirs again afterwards.
// Destination writes are unordered accesses: a barrier must follow before the data is read.
bool gpu_untile_begin(ID3D12GraphicsCommandList* list);
bool gpu_untile_dispatch(ID3D12GraphicsCommandList* list, u64 source, const ConsoleSubresourceAddressing& a,
                         u64 destination, u32 row_pitch, u32 slice_pitch, u64* bound_source = nullptr);
bool gpu_untile(ID3D12GraphicsCommandList* list, u64 source, const ConsoleSubresourceAddressing& a,
                u64 destination, u32 row_pitch, u32 slice_pitch);

// How gpu_retile turns the texels a view reads back into the bits of the format's elements.
enum RetileKind : u8 {
    RETILE_BITS,   // the value's bits: unsigned integer views, and float views of 32-bit channels
    RETILE_UNORM,  // float view of a normalized unsigned format
    RETILE_SNORM,  // float view of a normalized signed format
    RETILE_FLOAT16 // float view of a 16-bit float format
};
struct RetileFormat {
    bool float_view; // the view reads floats (else unsigned integers)
    RetileKind kind;
    u8 channels;     // 1, 2 or 4, in memory order
    u8 channel_bits; // 8, 16 or 32
};

// The other way: records writing mip 0 of slice 0 of a desktop texture, read through the shader resource
// view `view` (of a shader-visible heap the caller set on the list: a 2D array view of the texture's
// format as `format` describes it), into title memory where the console layout `a` puts each element.
// `destination` is the desktop GPU address the addressing counts from (the texture's start in title memory,
// writable). The root signature and pipeline are set here; destination writes are unordered accesses.
bool gpu_retile(ID3D12GraphicsCommandList* list, D3D12_GPU_DESCRIPTOR_HANDLE view, const RetileFormat& format,
                const ConsoleSubresourceAddressing& a, u64 destination);
