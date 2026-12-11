#pragma once

#include "gpu/gpu.h"

// Desktop acceleration structures for the title's (hle/d3d12/bvh_builder.cpp). The console builder writes
// structures into title memory, in the console GPU's format; desktop GPUs build their own, which must live in
// buffers of their own (made for acceleration structures). So each title structure address has a desktop
// structure here, kept while the title builds or copies into that address again, and dropped when a build
// or copy writes over its title memory (title structures can't overlap while both are in use).
//
// Title shaders find the desktop structures through the address directory (gpu/address_directory.h): lifted
// ray queries look top-level ones up by title address, and the instance pass below bottom-level ones.
//
// Desktop structures are suballocated from large buffers of video memory; memory a dropped structure held
// is reused once the GPU is done with the work submitted until it was dropped.

// A bottom-level structure's stand-in nodes (SHADER_RT_NODE_BYTES in shader/translate.h): memory of their
// own, which passes write at `desktop` and title code reads at title GPU address `title`.
struct RtNodes {
    u64 title;
    u64 desktop;
    u64 bytes; // 0: none
};

// Top-level structures a build or copy on a list dropped from the directory's table (see
// gpu_directory_record_structure): the views their entries named, for the list to release once submitted.
#define RT_MAX_DROPPED_TOPS 4
struct RtDroppedTops {
    u64 address[RT_MAX_DROPPED_TOPS];
    u32 view[RT_MAX_DROPPED_TOPS];
    u32 count;
};

// The desktop structure title structure `address` gets for a build or copy recorded on `list` that writes
// `title_bytes` there (what the title gave it) and needs `capacity` bytes on desktop, with `node_bytes` of
// stand-in nodes (bottom-level structures): the one it has if it holds as much and of the same level
// (`top`), else a new one, every structure over its title memory dropped: out of the directory's tables,
// the top-level one's in `list`'s queue order (into `*dropped`; a top-level structure the new one replaces
// at the same address keeps its entry until the build or copy names the new one there). The new one is in
// no table yet (see gpu_directory_record_structure, gpu_directory_set_bottom). `*nodes` gets none (logged)
// if there is no room for them. False (logged) without memory.
bool rt_structure_target(ID3D12GraphicsCommandList2* list, u64 address, u64 title_bytes, u64 capacity,
                         bool top, u64 node_bytes, u64* location, RtNodes* nodes, RtDroppedTops* dropped);

// The queues were given the recordings that dropped structures so far: their memory is reused once the GPU
// is done with it. Called after submitting lists that build or copy structures.
void rt_structures_submitted();

// The desktop structure of title structure `address`: its location, capacity, title memory, level and
// (`nodes` may be null) stand-in nodes; false if it has none.
bool rt_structure_find(u64 address, u64* location, u64* capacity, u64* title_bytes, bool* top,
                       RtNodes* nodes);

// Records the copy of `count` instance descriptions at desktop address `src` (title memory) to `dst` (16-byte
// aligned unordered access memory), bottom-level structures named by desktop address, and their stand-in
// nodes to `nodes` (the title structure's memory, SHADER_RT_INSTANCE_NODE_BYTES per instance; see
// shaders/rt_instances.hlsl), on `list`: sets its compute pipeline and root signature, which the caller
// restores. The caller orders the copy with its reads. False (logged once) if the pass can't run.
bool rt_instances_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u64 nodes, u32 count);

// Records the writing of a bottom-level build's geometry's stand-in triangle nodes and its table dword (with
// `header`, the header node too) to `nodes` (the title structure's memory; see SHADER_RT_NODE_BYTES in
// shader/translate.h): `triangles` from node `first` on, for geometry `geometry` ((index << 8) | flags),
// from the index and vertex passes' copies at `indices` (0 without indices) and `vertices`, on `list`: sets
// its compute pipeline and root signature, which the caller restores. False (logged once) if the pass can't
// run.
bool rt_leaves_record(ID3D12GraphicsCommandList* list, u64 nodes, u64 vertices, u64 indices, u32 triangles,
                      u32 first, u32 geometry, bool header);

// Records the copy of a structure's `bytes` of title memory at desktop address `src` to `dst` (both 16-byte
// aligned; the stand-in nodes of a structure copy), on `list`: sets its compute pipeline and root signature,
// which the caller restores. False (logged once) if the pass can't run.
bool rt_nodes_copy_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u64 bytes);

// Index buffer formats the index pass decodes (shaders/rt_indices.hlsl).
enum RtIndexKind : u32 {
    RT_INDEX_16,
    RT_INDEX_32,
    RT_INDEX_CLUSTERS, // the console builder's clustered triangles (see the pass)
};
// Records the copy of a bottom-level build's index buffer of `kind` at desktop address `src` (title memory)
// to `dst` (4-byte aligned unordered access memory, 12 bytes per triangle) as 32-bit indices, triangles with
// an index at or past `vertices` made degenerate and, with `flip`, clustered triangles' first and last
// corners swapped (see shaders/rt_indices.hlsl), on `list`: sets its compute pipeline and root signature,
// which the caller restores. False (logged once) if the pass can't run.
bool rt_indices_record(ID3D12GraphicsCommandList* list, u64 src, RtIndexKind kind, bool flip, u32 triangles,
                       u32 vertices, u64 dst);

// Vertex position formats the vertex pass decodes (shaders/rt_vertices.hlsl).
enum RtVertexKind : u32 {
    RT_VERTEX_FLOAT3,
    RT_VERTEX_QUANTIZED, // the console builder's quantized positions, `src` at their header (see the pass)
    RT_VERTEX_HALF4,
    RT_VERTEX_HALF2,
    RT_VERTEX_SNORM4,
    RT_VERTEX_SNORM2,
};
// Records the copy of `count` vertex positions of `kind`, `stride` bytes apart from desktop address `src`
// (title memory, 2-byte aligned), to `dst` (4-byte aligned unordered access memory) as packed float3, on
// `list`: sets its compute pipeline and root signature, which the caller restores. False (logged once) if the
// pass can't run.
bool rt_vertices_record(ID3D12GraphicsCommandList* list, u64 src, u32 stride, RtVertexKind kind, u32 count,
                        u64 dst);

// Bytes of video memory held for desktop structures (memory reports).
u64 rt_structures_bytes();
