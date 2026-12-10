#include "gpu/rt_structures.h"

#include <string.h>

#include "common/array.h"
#include "common/log.h"
#include "gpu/address_directory.h"
#include "shader/translate.h"
#include "shaders/rt_indices_cs.h"
#include "shaders/rt_instances_cs.h"
#include "shaders/rt_vertices_cs.h"

// Structures are suballocated from buffers of BLOCK_BYTES; larger ones get a buffer of their own.
#define BLOCK_BYTES     (64ull << 20)
#define OWN_BUFFER_FROM (16ull << 20)
#define ALIGNMENT       D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT

struct Range {
    u64 offset;
    u64 bytes;
};

struct Block {
    ID3D12Resource* buffer;
    u64 address;
    Array<Range> free; // by offset, none adjacent
};

// Memory a dropped structure held, free once the GPU passes `point`. Dropped structures wait in `dropped`
// until the recording that dropped them is submitted (rt_structures_submitted): until then, work the queues
// haven't been given (that recording's own) may still use them, which a retire point taken earlier misses.
struct Retiring {
    u32 block;
    u64 offset;
    u64 bytes;
    GpuRetirePoint point;
};
struct Dropped {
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
    bool top;
};

static struct {
    SRWLOCK lock;
    Array<Block> blocks;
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
            free_range(g_rt.blocks[r.block], r.offset, r.bytes);
        else
            g_rt.retiring[kept++] = r;
    }
    g_rt.retiring.count = kept;
}

// `bytes` (aligned) from a block, the first range that holds them; a new block if none does. Lock held.
static bool block_alloc(u64 bytes, u32* block, u64* offset) {
    collect_retired();
    for (u32 pass = 0; pass < 2; pass++) {
        for (u32 bi = 0; bi < g_rt.blocks.count; bi++) {
            Block& b = g_rt.blocks[bi];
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
        ID3D12Resource* buffer = create_structure_buffer(BLOCK_BYTES);
        if (!buffer)
            return false;
        Block* b = g_rt.blocks.grow(1);
        memset(b, 0, sizeof(*b));
        b->buffer = buffer;
        b->address = buffer->GetGPUVirtualAddress();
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

// Drops structure `i`: out of the directory's tables, its memory retired. Lock held.
static void drop(u32 i) {
    Structure& s = g_rt.structures[i];
    if (s.top)
        gpu_directory_set_structure(s.address, 0);
    else
        gpu_directory_set_bottom(s.address, 0);
    g_rt.dropped.push({s.block, s.offset, s.capacity, s.own});
    memmove(&g_rt.structures[i], &g_rt.structures[i + 1],
            (g_rt.structures.count - i - 1) * sizeof(Structure));
    g_rt.structures.count--;
}

bool rt_structure_target(u64 address, u64 title_bytes, u64 capacity, bool top, u64* location) {
    capacity = (capacity + ALIGNMENT - 1) & ~(u64)(ALIGNMENT - 1);
    if (!capacity)
        capacity = ALIGNMENT;
    if (title_bytes < ALIGNMENT)
        title_bytes = ALIGNMENT;
    AcquireSRWLockExclusive(&g_rt.lock);
    u32 i = lower_bound(address);
    if (i < g_rt.structures.count) {
        Structure& s = g_rt.structures[i];
        if (s.address == address && s.capacity >= capacity && s.top == top) {
            s.title_bytes = title_bytes;
            *location = s.location;
            ReleaseSRWLockExclusive(&g_rt.lock);
            return true;
        }
    }
    // Structures over the title memory the new one takes.
    if (i > 0 && g_rt.structures[i - 1].address + g_rt.structures[i - 1].title_bytes > address)
        drop(--i);
    while (i < g_rt.structures.count && g_rt.structures[i].address < address + title_bytes)
        drop(i);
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
        ok = block_alloc(capacity, &s.block, &s.offset);
        if (ok)
            s.location = g_rt.blocks[s.block].address + s.offset;
    }
    if (ok) {
        g_rt.structures.grow(1);
        memmove(&g_rt.structures[i + 1], &g_rt.structures[i],
                (g_rt.structures.count - 1 - i) * sizeof(Structure));
        g_rt.structures[i] = s;
        *location = s.location;
    }
    ReleaseSRWLockExclusive(&g_rt.lock);
    return ok;
}

bool rt_structure_find(u64 address, u64* location, u64* capacity, u64* title_bytes, bool* top) {
    AcquireSRWLockShared(&g_rt.lock);
    u32 i = lower_bound(address);
    bool found = i < g_rt.structures.count && g_rt.structures[i].address == address;
    if (found) {
        *location = g_rt.structures[i].location;
        *capacity = g_rt.structures[i].capacity;
        *title_bytes = g_rt.structures[i].title_bytes;
        *top = g_rt.structures[i].top;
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

bool rt_instances_record(ID3D12GraphicsCommandList* list, u64 src, u64 dst, u32 count) {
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
    list->Dispatch((count + 63) / 64, 1, 1);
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
