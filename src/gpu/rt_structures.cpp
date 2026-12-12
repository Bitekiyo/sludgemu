#include "gpu/rt_structures.h"

#include <string.h>

#include "common/array.h"
#include "common/log.h"
#include "gpu/address_directory.h"
#include "shader/translate.h"
#include "shaders/rt_indices_cs.h"
#include "shaders/rt_instances_cs.h"
#include "shaders/rt_leaves_cs.h"
#include "shaders/rt_node_copy_cs.h"
#include "shaders/rt_vertices_cs.h"

// Structures are suballocated from buffers of BLOCK_BYTES; larger ones get a buffer of their own.
#define BLOCK_BYTES     (64ull << 20)
#define OWN_BUFFER_FROM (16ull << 20)
#define ALIGNMENT       D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT

// Bottom-level structures' stand-in nodes (SHADER_RT_NODE_BYTES in shader/translate.h) are suballocated
// from buffers of BLOCK_BYTES too, which title code reads at title GPU addresses no title memory has: block
// k at NODE_ARENA_BASE + k * BLOCK_BYTES, mapped in the address directory. The range is reserved in the
// process, so nothing lands there; node memory of more than a block isn't made.
#define NODE_ARENA_BASE  0xFF00000000ull // below the directory's 1 TiB
#define NODE_ARENA_BYTES (4ull << 30)
#define NODE_BLOCKS      (NODE_ARENA_BYTES / BLOCK_BYTES)

enum HeapKind : u8 { HEAP_STRUCTURES, HEAP_NODES };

struct Range {
    u64 offset;
    u64 bytes;
};

struct Block {
    ID3D12Resource* buffer;
    u64 address;       // desktop GPU address
    u64 title;         // node blocks: their title GPU address
    Array<Range> free; // by offset, none adjacent
};

// Memory a dropped structure held, free once the GPU passes `point`. Dropped structures wait in `dropped`
// until the recording that dropped them is submitted (rt_structures_submitted): until then, work the queues
// haven't been given (that recording's own) may still use them, which a retire point taken earlier misses.
struct Retiring {
    HeapKind heap;
    u32 block;
    u64 offset;
    u64 bytes;
    GpuRetirePoint point;
};
struct Dropped {
    HeapKind heap;
    u32 block;
    u64 offset;
    u64 bytes;
    ID3D12Resource* own;
};

struct Structure {
    u64 address;         // the title's
    u64 title_bytes;     // title memory it covers
    u64 location;        // the desktop structure's address
    u64 capacity;        // its bytes
    ID3D12Resource* own; // its own buffer, or null: in block `block` at `offset`
    u32 block;
    u64 offset;
    RtNodes nodes; // bottom-level: its stand-in nodes (none: 0 bytes), in node block `node_block`
    u32 node_block;
    bool top;
};

static struct {
    SRWLOCK lock;
    Array<Block> blocks[2]; // by HeapKind
    bool arena_reserved;    // NODE_ARENA_BASE's range, once
    Array<Retiring> retiring;
    Array<Dropped> dropped;
    Array<Structure> structures; // by title address, none overlapping
    u64 bytes;
} g_rt = {SRWLOCK_INIT};

// The passes preparing build inputs (shaders/rt_instances.hlsl, shaders/rt_indices.hlsl), made at first use.
struct Pass {
    const void* code;
    usize bytes;
    const char* what;    // for the log: what goes without it
    volatile long state; // 0: not made yet, 1: ready, 2: failed
    ID3D12RootSignature* signature;
    ID3D12PipelineState* pipeline;
};
static Pass g_instance_pass = {k_rt_instances_cs, sizeof(k_rt_instances_cs),
                               "top-level structures are built empty"};
static Pass g_vertex_pass = {k_rt_vertices_cs, sizeof(k_rt_vertices_cs),
                             "bottom-level structures of such vertices are not built"};
static Pass g_index_pass = {k_rt_indices_cs, sizeof(k_rt_indices_cs),
                            "bottom-level structures with index buffers are not built"};
static Pass g_leaf_pass = {k_rt_leaves_cs, sizeof(k_rt_leaves_cs),
                           "title code finds no triangle data for hits"};
static Pass g_node_copy_pass = {k_rt_node_copy_cs, sizeof(k_rt_node_copy_cs),
                                "title code finds no hit data in structure copies"};

static ID3D12Resource* create_structure_buffer(u64 bytes) {
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC1 desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags =
        D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* buffer = nullptr;
    HRESULT hr = gpu_device()->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                        nullptr, IID_PPV_ARGS(&buffer));
    if (FAILED(hr)) {
        if (!gpu_device_lost(hr))
            LOG_E("gpu", "cannot make %llu MiB for acceleration structures (0x%08lx)",
                  (unsigned long long)(bytes >> 20), (unsigned long)hr);
        return nullptr;
    }
    gpu_set_name(buffer, "acceleration structures");
    return buffer;
}

// A node block (the `index`th): a buffer of BLOCK_BYTES that passes write and title code reads, mapped in the
// address directory at its title address. Null (logged) without memory or the arena's range. Lock held.
static ID3D12Resource* create_node_block(u32 index, u64* title) {
    if (index >= NODE_BLOCKS) {
        LOG_W_ONCE("gpu",
                   "acceleration structure hit data takes all of its %llu MiB; title code finds none for "
                   "further structures",
                   (unsigned long long)(NODE_ARENA_BYTES >> 20));
        return nullptr;
    }
    if (!g_rt.arena_reserved) {
        if (!VirtualAlloc((void*)NODE_ARENA_BASE, NODE_ARENA_BYTES, MEM_RESERVE, PAGE_NOACCESS)) {
            LOG_W_ONCE("gpu",
                       "the address range for acceleration structure hit data is taken (%lu); title code "
                       "finds none",
                       GetLastError());
            return nullptr;
        }
        g_rt.arena_reserved = true;
    }
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC1 desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = BLOCK_BYTES;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* buffer = nullptr;
    HRESULT hr = gpu_device()->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                        nullptr, IID_PPV_ARGS(&buffer));
    if (FAILED(hr)) {
        if (!gpu_device_lost(hr))
            LOG_E("gpu", "cannot make %llu MiB for acceleration structure hit data (0x%08lx)",
                  (unsigned long long)(BLOCK_BYTES >> 20), (unsigned long)hr);
        return nullptr;
    }
    gpu_set_name(buffer, "acceleration structure hit data");
    *title = NODE_ARENA_BASE + index * BLOCK_BYTES;
    for (u64 page = 0; page < BLOCK_BYTES; page += 1ull << SHADER_DIRECTORY_PAGE_SHIFT)
        gpu_directory_set(*title + page, buffer, page);
    return buffer;
}

// --- block memory ------------------------------------------------------------------------------------

// Gives a range back to its block's free list, joined with its neighbours. Lock held.
static void free_range(Block& b, u64 offset, u64 bytes) {
    u32 i = 0;
    while (i < b.free.count && b.free[i].offset < offset)
        i++;
    bool joins_before = i > 0 && b.free[i - 1].offset + b.free[i - 1].bytes == offset;
    bool joins_after = i < b.free.count && offset + bytes == b.free[i].offset;
    if (joins_before && joins_after) {
        b.free[i - 1].bytes += bytes + b.free[i].bytes;
        memmove(&b.free[i], &b.free[i + 1], (b.free.count - i - 1) * sizeof(Range));
        b.free.count--;
    } else if (joins_before) {
        b.free[i - 1].bytes += bytes;
    } else if (joins_after) {
        b.free[i].offset = offset;
        b.free[i].bytes += bytes;
    } else {
        b.free.grow(1);
        memmove(&b.free[i + 1], &b.free[i], (b.free.count - 1 - i) * sizeof(Range));
        b.free[i] = {offset, bytes};
    }
}

// Ranges the GPU is done with go back to their blocks. Lock held.
static void collect_retired() {
    u32 kept = 0;
    for (u32 i = 0; i < g_rt.retiring.count; i++) {
        Retiring& r = g_rt.retiring[i];
        if (gpu_retire_point_reached(r.point))
            free_range(g_rt.blocks[r.heap][r.block], r.offset, r.bytes);
        else
            g_rt.retiring[kept++] = r;
    }
    g_rt.retiring.count = kept;
}

// `bytes` (aligned) from a block of `heap`, the first range that holds them; a new block if none does. Lock
// held.
static bool block_alloc(HeapKind heap, u64 bytes, u32* block, u64* offset) {
    collect_retired();
    Array<Block>& blocks = g_rt.blocks[heap];
    for (u32 pass = 0; pass < 2; pass++) {
        for (u32 bi = 0; bi < blocks.count; bi++) {
            Block& b = blocks[bi];
            for (u32 i = 0; i < b.free.count; i++) {
                Range& r = b.free[i];
                if (r.bytes < bytes)
                    continue;
                *block = bi;
                *offset = r.offset;
                r.offset += bytes;
                r.bytes -= bytes;
                if (!r.bytes) {
                    memmove(&b.free[i], &b.free[i + 1], (b.free.count - i - 1) * sizeof(Range));
                    b.free.count--;
                }
                return true;
            }
        }
        if (pass)
            break;
        u64 title = 0;
        ID3D12Resource* buffer = heap == HEAP_NODES ? create_node_block(blocks.count, &title)
                                                    : create_structure_buffer(BLOCK_BYTES);
        if (!buffer)
            return false;
        Block* b = blocks.grow(1);
        memset(b, 0, sizeof(*b));
        b->buffer = buffer;
        b->address = buffer->GetGPUVirtualAddress();
        b->title = title;
        b->free.push({0, BLOCK_BYTES});
        g_rt.bytes += BLOCK_BYTES;
    }
    return false;
}

// --- structures --------------------------------------------------------------------------------------

// The first structure at or after title address `address`. Lock held.
static u32 lower_bound(u64 address) {
    u32 lo = 0, hi = g_rt.structures.count;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (g_rt.structures[mid].address < address)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

// Drops structure `i` for a build or copy on `list` into `address`, of a top-level structure if `top`: out of
// the directory's tables (see rt_structure_target), its memory retired. Lock held.
static void drop(u32 i, u64 address, bool top, ID3D12GraphicsCommandList2* list, RtDroppedTops* dropped) {
    Structure& s = g_rt.structures[i];
    if (!s.top) {
        gpu_directory_set_bottom(s.address, 0, 0);
    } else if (s.address != address || !top) {
        u32 view = gpu_directory_record_structure(list, s.address, 0);
        if (dropped->count < RT_MAX_DROPPED_TOPS) {
            dropped->address[dropped->count] = s.address;
            dropped->view[dropped->count++] = view;
        } else if (view) {
            LOG_W_ONCE("gpu",
                       "a build dropped more than %u top-level acceleration structures; the views of "
                       "further ones are never reused",
                       RT_MAX_DROPPED_TOPS);
        }
    }
    g_rt.dropped.push({HEAP_STRUCTURES, s.block, s.offset, s.capacity, s.own});
    if (s.nodes.bytes)
        g_rt.dropped.push({HEAP_NODES, s.node_block,
                           s.nodes.desktop - g_rt.blocks[HEAP_NODES][s.node_block].address, s.nodes.bytes,
                           nullptr});
    memmove(&g_rt.structures[i], &g_rt.structures[i + 1],
            (g_rt.structures.count - i - 1) * sizeof(Structure));
    g_rt.structures.count--;
}

bool rt_structure_target(ID3D12GraphicsCommandList2* list, u64 address, u64 title_bytes, u64 capacity,
                         bool top, u64 node_bytes, u64* location, RtNodes* nodes, RtDroppedTops* dropped) {
    capacity = (capacity + ALIGNMENT - 1) & ~(u64)(ALIGNMENT - 1);
    if (!capacity)
        capacity = ALIGNMENT;
    if (title_bytes < ALIGNMENT)
        title_bytes = ALIGNMENT;
    node_bytes = (node_bytes + ALIGNMENT - 1) & ~(u64)(ALIGNMENT - 1);
    *nodes = {};
    dropped->count = 0;
    AcquireSRWLockExclusive(&g_rt.lock);
    u32 i = lower_bound(address);
    bool replaced_top = false; // a top-level structure at `address` dropped, whose entry still names it
    if (i < g_rt.structures.count) {
        Structure& s = g_rt.structures[i];
        if (s.address == address && s.capacity >= capacity && s.top == top && s.nodes.bytes >= node_bytes) {
            s.title_bytes = title_bytes;
            *location = s.location;
            *nodes = s.nodes;
            ReleaseSRWLockExclusive(&g_rt.lock);
            return true;
        }
        replaced_top = s.address == address && s.top && top;
    }
    // Structures over the title memory the new one takes.
    if (i > 0 && g_rt.structures[i - 1].address + g_rt.structures[i - 1].title_bytes > address)
        drop(--i, address, top, list, dropped);
    while (i < g_rt.structures.count && g_rt.structures[i].address < address + title_bytes)
        drop(i, address, top, list, dropped);
    Structure s = {};
    s.address = address;
    s.title_bytes = title_bytes;
    s.capacity = capacity;
    s.top = top;
    bool ok;
    if (capacity >= OWN_BUFFER_FROM) {
        s.own = create_structure_buffer(capacity);
        ok = s.own != nullptr;
        if (ok) {
            s.location = s.own->GetGPUVirtualAddress();
            g_rt.bytes += capacity;
        }
    } else {
        ok = block_alloc(HEAP_STRUCTURES, capacity, &s.block, &s.offset);
        if (ok)
            s.location = g_rt.blocks[HEAP_STRUCTURES][s.block].address + s.offset;
    }
    // Its nodes: none (logged) where there is no room, which leaves its instances out of top-level builds.
    u64 node_offset;
    if (ok && node_bytes && node_bytes <= BLOCK_BYTES &&
        block_alloc(HEAP_NODES, node_bytes, &s.node_block, &node_offset)) {
        const Block& b = g_rt.blocks[HEAP_NODES][s.node_block];
        s.nodes = {b.title + node_offset, b.address + node_offset, node_bytes};
    } else if (ok && node_bytes) {
        LOG_W_ONCE("gpu",
                   "no hit data for acceleration structure 0x%llx (%llu bytes); its instances are left out",
                   (unsigned long long)address, (unsigned long long)node_bytes);
    }
    if (ok) {
        g_rt.structures.grow(1);
        memmove(&g_rt.structures[i + 1], &g_rt.structures[i],
                (g_rt.structures.count - 1 - i) * sizeof(Structure));
        g_rt.structures[i] = s;
        *location = s.location;
        *nodes = s.nodes;
    } else if (replaced_top && dropped->count < RT_MAX_DROPPED_TOPS) {
        // No new one to name in the entry of the one it replaces: out of the table now.
        dropped->address[dropped->count] = address;
        dropped->view[dropped->count++] = gpu_directory_record_structure(list, address, 0);
    }
    ReleaseSRWLockExclusive(&g_rt.lock);
    return ok;
}

bool rt_structure_find(u64 address, u64* location, u64* capacity, u64* title_bytes, bool* top,
                       RtNodes* nodes) {
    AcquireSRWLockShared(&g_rt.lock);
    u32 i = lower_bound(address);
    bool found = i < g_rt.structures.count && g_rt.structures[i].address == address;
    if (found) {
        *location = g_rt.structures[i].location;
        *capacity = g_rt.structures[i].capacity;
        *title_bytes = g_rt.structures[i].title_bytes;
        *top = g_rt.structures[i].top;
        if (nodes)
            *nodes = g_rt.structures[i].nodes;
    }
    ReleaseSRWLockShared(&g_rt.lock);
    return found;
}

void rt_structures_submitted() {
    AcquireSRWLockExclusive(&g_rt.lock);
    for (u32 i = 0; i < g_rt.dropped.count; i++) {
        const Dropped& d = g_rt.dropped[i];
        if (d.own) {
            gpu_retire(d.own);
            g_rt.bytes -= d.bytes;
            continue;
        }
        Retiring* r = g_rt.retiring.grow(1);
        r->heap = d.heap;
        r->block = d.block;
        r->offset = d.offset;
        r->bytes = d.bytes;
        gpu_retire_point(&r->point); // work submitted until now may still use it
    }
    g_rt.dropped.clear();
    ReleaseSRWLockExclusive(&g_rt.lock);
}

u64 rt_structures_bytes() {
    return g_rt.bytes;
}

// --- the instance pass -------------------------------------------------------------------------------

static bool pass_ready(Pass& pass) {
    if (pass.state)
        return pass.state == 1;
    AcquireSRWLockExclusive(&g_rt.lock);
    if (!pass.state) {
        ID3D12Device13* device = gpu_device();
        HRESULT hr = device->CreateRootSignature(0, pass.code, pass.bytes, IID_PPV_ARGS(&pass.signature));
        if (SUCCEEDED(hr)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = pass.signature;
            d.CS = {pass.code, pass.bytes};
            hr = device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pass.pipeline));
        }
        if (FAILED(hr) && !gpu_device_lost(hr))
            LOG_E("gpu", "cannot make an acceleration structure input pipeline (0x%08lx); %s",
                  (unsigned long)hr, pass.what);
        InterlockedExchange(&pass.state, SUCCEEDED(hr) ? 1 : 2);
    }
    ReleaseSRWLockExclusive(&g_rt.lock);
    return pass.state == 1;
}

bool rt_instances_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u64 nodes, u32 count) {
    u64 directory = gpu_directory_address();
    if (!directory) {
        LOG_W_ONCE("gpu", "no address directory: top-level acceleration structures are built empty");
        return false;
    }
    if (!pass_ready(g_instance_pass))
        return false;
    u32 params[5] = {count, (u32)gpu_directory_bottom_offset(), GPU_DIRECTORY_BOTTOM_BITS,
                     GPU_DIRECTORY_BOTTOM_PROBES, SHADER_DIRECTORY_MISS_HASH};
    list->SetComputeRootSignature(g_instance_pass.signature);
    list->SetPipelineState(g_instance_pass.pipeline);
    list->SetComputeRoot32BitConstants(0, 5, params, 0);
    list->SetComputeRootShaderResourceView(1, directory);
    list->SetComputeRootShaderResourceView(2, src);
    list->SetComputeRootUnorderedAccessView(3, dst);
    list->SetComputeRootUnorderedAccessView(4, nodes);
    list->Dispatch((count + 63) / 64, 1, 1);
    return true;
}

bool rt_leaves_record(ID3D12GraphicsCommandList* list, u64 nodes, u64 vertices, u64 indices, u32 triangles,
                      u32 first, u32 geometry, bool header) {
    if (!triangles)
        return true;
    if (!pass_ready(g_leaf_pass))
        return false;
    u32 params[4] = {triangles, first, geometry, (indices ? 1u : 0u) | (header ? 2u : 0u)};
    list->SetComputeRootSignature(g_leaf_pass.signature);
    list->SetPipelineState(g_leaf_pass.pipeline);
    list->SetComputeRoot32BitConstants(0, 4, params, 0);
    list->SetComputeRootShaderResourceView(1, vertices);
    list->SetComputeRootShaderResourceView(2, indices ? indices : vertices);
    list->SetComputeRootUnorderedAccessView(3, nodes);
    list->Dispatch((triangles + 63) / 64, 1, 1);
    return true;
}

bool rt_nodes_copy_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u64 bytes) {
    if (!bytes)
        return true;
    if (!pass_ready(g_node_copy_pass))
        return false;
    list->SetComputeRootSignature(g_node_copy_pass.signature);
    list->SetPipelineState(g_node_copy_pass.pipeline);
    list->SetComputeRootShaderResourceView(1, src);
    list->SetComputeRootShaderResourceView(2, src);
    list->SetComputeRootUnorderedAccessView(3, dst);
    // 16 bytes a thread, at most 65535 groups a dispatch.
    const u64 per_dispatch = 65535ull * 64;
    u64 units = bytes / 16;
    for (u64 at = 0; at < units; at += per_dispatch) {
        u64 n = units - at < per_dispatch ? units - at : per_dispatch;
        u32 params[4] = {(u32)n, (u32)at, 0, 0};
        list->SetComputeRoot32BitConstants(0, 4, params, 0);
        list->Dispatch((u32)((n + 63) / 64), 1, 1);
    }
    return true;
}

bool rt_vertices_record(ID3D12GraphicsCommandList* list, u64 src, u32 stride, RtVertexKind kind, u32 count,
                        u64 dst) {
    if (!count)
        return true;
    if (!pass_ready(g_vertex_pass))
        return false;
    u32 params[4] = {count, stride, (u32)kind, (u32)(src & 3)};
    list->SetComputeRootSignature(g_vertex_pass.signature);
    list->SetPipelineState(g_vertex_pass.pipeline);
    list->SetComputeRoot32BitConstants(0, 4, params, 0);
    list->SetComputeRootShaderResourceView(1, src & ~3ull);
    list->SetComputeRootUnorderedAccessView(2, dst);
    list->Dispatch((count + 63) / 64, 1, 1);
    return true;
}

bool rt_indices_record(ID3D12GraphicsCommandList* list, u64 src, RtIndexKind kind, bool flip, u32 triangles,
                       u32 vertices, u64 dst) {
    if (!triangles)
        return true;
    if (!pass_ready(g_index_pass))
        return false;
    u32 params[5] = {triangles, vertices, (u32)kind, (u32)(src & 3), flip ? 1u : 0u};
    list->SetComputeRootSignature(g_index_pass.signature);
    list->SetPipelineState(g_index_pass.pipeline);
    list->SetComputeRoot32BitConstants(0, 5, params, 0);
    list->SetComputeRootShaderResourceView(1, src & ~3ull);
    list->SetComputeRootUnorderedAccessView(2, dst);
    list->Dispatch((triangles + 63) / 64, 1, 1);
    return true;
}
