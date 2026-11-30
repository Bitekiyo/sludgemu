// Indirect record checks (gpu/indirect_check.h) on the GPU: good and bad records of each checked kind go
// through the check and ExecuteIndirect with the desktop signatures the command signatures make (records
// at their own size), and the test compares what the desktop GPU ran and the zeroed counts with what the
// limits allow.

#include <string.h>

#include "dxil_test_gpu.h"
#include "gpu/indirect_check.h"
#include "shaders/indirect_test_cs.h"
#include "shaders/indirect_test_ms.h"
#include "shaders/indirect_test_vs.h"
#include "test.h"

// Bytes of the title's records area (upload heap) and of the check's destination.
#define RECORDS_BYTES KiB(4)
#define SCRATCH_BYTES KiB(64)

struct IndirectTest {
    Gpu g;
    ID3D12GraphicsCommandList7* list;
    ID3D12Resource* records; // upload heap: the title's records, then counts
    u8* mapped;
    ID3D12Resource* title; // `records` copied on the GPU, as titles' GPU work writes them
    ID3D12Resource* scratch;
    ID3D12Resource* counter; // u0 of the test shaders
    ID3D12Resource* readback;
    u32* read;
    ID3D12QueryHeap* stats;
    ID3D12RootSignature* signature;
    ID3D12PipelineState* compute;
    ID3D12PipelineState* mesh;
    ID3D12PipelineState* draw;
    ID3D12Resource* indices; // INDEX_COUNT 16-bit indices
};

#define INDEX_COUNT 100

static void release(IUnknown* object) {
    if (object)
        object->Release();
}

static ID3D12Resource* buffer(ID3D12Device* device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_FLAGS flags,
                              D3D12_RESOURCE_STATES state, u64 bytes) {
    D3D12_HEAP_PROPERTIES heap = {type};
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
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                               IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}

static void begin(IndirectTest& t) {
    t.g.allocator->Reset();
    t.list->Reset(t.g.allocator, nullptr);
}

static bool finish(IndirectTest& t) {
    t.list->Close();
    ID3D12CommandList* lists[] = {t.list};
    t.g.queue->ExecuteCommandLists(1, lists);
    t.g.queue->Signal(t.g.fence, ++t.g.fence_value);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    t.g.fence->SetEventOnCompletion(t.g.fence_value, done);
    WaitForSingleObject(done, 10000);
    CloseHandle(done);
    return t.g.fence->GetCompletedValue() >= t.g.fence_value;
}

static void buffer_barrier(ID3D12GraphicsCommandList7* list, ID3D12Resource* r,
                           D3D12_BARRIER_SYNC sync_before, D3D12_BARRIER_ACCESS access_before,
                           D3D12_BARRIER_SYNC sync_after, D3D12_BARRIER_ACCESS access_after) {
    D3D12_BUFFER_BARRIER b = {sync_before, sync_after, access_before, access_after, r, 0, UINT64_MAX};
    D3D12_BARRIER_GROUP group = {D3D12_BARRIER_TYPE_BUFFER, 1};
    group.pBufferBarriers = &b;
    list->Barrier(1, &group);
}

static bool setup(IndirectTest& t) {
    ID3D12Device* d = t.g.device;
    if (FAILED(t.g.list->QueryInterface(IID_PPV_ARGS(&t.list))))
        return false;
    t.records = buffer(d, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                       RECORDS_BYTES);
    t.indices = buffer(d, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                       INDEX_COUNT * 2);
    t.title = buffer(d, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON,
                     RECORDS_BYTES);
    t.scratch = buffer(d, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COMMON, SCRATCH_BYTES);
    t.counter = buffer(d, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COMMON, 256);
    t.readback =
        buffer(d, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, 256);
    if (!t.records || !t.title || !t.indices || !t.scratch || !t.counter || !t.readback ||
        FAILED(t.records->Map(0, nullptr, (void**)&t.mapped)) ||
        FAILED(t.readback->Map(0, nullptr, (void**)&t.read)))
        return false;
    u16* idx = nullptr;
    if (FAILED(t.indices->Map(0, nullptr, (void**)&idx)))
        return false;
    for (u32 i = 0; i < INDEX_COUNT; i++)
        idx[i] = (u16)i;
    D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1, 0};
    if (FAILED(d->CreateQueryHeap(&qd, IID_PPV_ARGS(&t.stats))) ||
        FAILED(d->CreateRootSignature(0, k_indirect_test_cs, sizeof(k_indirect_test_cs),
                                      IID_PPV_ARGS(&t.signature))))
        return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
    cd.pRootSignature = t.signature;
    cd.CS = {k_indirect_test_cs, sizeof(k_indirect_test_cs)};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {};
    gd.pRootSignature = t.signature;
    gd.VS = {k_indirect_test_vs, sizeof(k_indirect_test_vs)};
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gd.SampleMask = 0xffffffffu;
    gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    gd.SampleDesc.Count = 1;
    if (FAILED(d->CreateComputePipelineState(&cd, IID_PPV_ARGS(&t.compute))) ||
        FAILED(d->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&t.draw))))
        return false;
    if (t.g.mesh) {
        // A mesh pipeline with no pixel shader and no targets, through a pipeline state stream.
        struct alignas(void*) Stream {
            alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE root_type;
            ID3D12RootSignature* root;
            alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE ms_type;
            D3D12_SHADER_BYTECODE ms;
            alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE raster_type;
            D3D12_RASTERIZER_DESC raster;
        } stream = {};
        stream.root_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
        stream.root = t.signature;
        stream.ms_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
        stream.ms = {k_indirect_test_ms, sizeof(k_indirect_test_ms)};
        stream.raster_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
        stream.raster.FillMode = D3D12_FILL_MODE_SOLID;
        stream.raster.CullMode = D3D12_CULL_MODE_NONE;
        stream.raster.DepthClipEnable = TRUE;
        D3D12_PIPELINE_STATE_STREAM_DESC sd = {sizeof(stream), &stream};
        ID3D12Device2* d2 = nullptr;
        bool made = SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&d2))) &&
                    SUCCEEDED(d2->CreatePipelineState(&sd, IID_PPV_ARGS(&t.mesh)));
        release(d2);
        if (!made)
            return false;
    }
    return true;
}

static void teardown(IndirectTest& t) {
    release(t.indices);
    release(t.mesh);
    release(t.draw);
    release(t.compute);
    release(t.signature);
    release(t.stats);
    release(t.readback);
    release(t.counter);
    release(t.scratch);
    release(t.title);
    release(t.records);
    release(t.list);
}

// The desktop signature the command signatures make for a checked kind: records at their own size.
static ID3D12CommandSignature* signature_for(ID3D12Device* d, IndirectCheckKind kind) {
    D3D12_INDIRECT_ARGUMENT_DESC argument = {};
    argument.Type = kind == INDIRECT_CHECK_DRAW_INDEXED ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
                    : kind == INDIRECT_CHECK_DISPATCH   ? D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH
                                                        : D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.ByteStride = gpu_indirect_check_record_bytes(kind);
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &argument;
    ID3D12CommandSignature* s = nullptr;
    d->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&s));
    return s;
}

// One ExecuteIndirect of `records` (dwords, `stride` bytes apart) through the check. `count` is the count
// buffer's value (~0u: none). Returns what the desktop GPU ran: groups for dispatches, IA vertices for
// draws (~0u if the GPU didn't finish).
static u32 run(IndirectTest& t, IndirectCheckKind kind, const u32* records, u32 record_count, u32 stride,
               u32 max_count, u32 count) {
    ID3D12CommandSignature* sig = signature_for(t.g.device, kind);
    if (!sig)
        return ~0u;
    memset(t.mapped, 0, RECORDS_BYTES);
    for (u32 r = 0; r < record_count; r++)
        memcpy(t.mapped + r * stride, records + r * (gpu_indirect_check_record_bytes(kind) / 4),
               gpu_indirect_check_record_bytes(kind));
    u32 count_at = RECORDS_BYTES - 256;
    memcpy(t.mapped + count_at, &count, 4);
    u64 base = t.title->GetGPUVirtualAddress();

    begin(t);
    // The records reach the title's buffer by GPU work, then a barrier to indirect argument reads, which
    // barriers.cpp extends to the check's reads.
    buffer_barrier(t.list, t.title, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_ACCESS_NO_ACCESS,
                   D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST);
    t.list->CopyBufferRegion(t.title, 0, t.records, 0, RECORDS_BYTES);
    buffer_barrier(
        t.list, t.title, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST,
        (D3D12_BARRIER_SYNC)(D3D12_BARRIER_SYNC_EXECUTE_INDIRECT | D3D12_BARRIER_SYNC_COMPUTE_SHADING),
        (D3D12_BARRIER_ACCESS)(D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT |
                               D3D12_BARRIER_ACCESS_SHADER_RESOURCE));
    // Zero the counter.
    buffer_barrier(t.list, t.counter, D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_ACCESS_NO_ACCESS,
                   D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST);
    t.list->CopyBufferRegion(t.counter, 0, t.records, RECORDS_BYTES - 128, 4); // zeros
    buffer_barrier(t.list, t.counter, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_DEST,
                   D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);

    IndirectCheck c;
    c.kind = kind;
    c.records = base;
    c.stride = stride;
    c.max_count = max_count;
    c.count = count == ~0u ? 0 : base + count_at;
    c.index_limit = INDEX_COUNT;
    c.destination = t.scratch;
    c.offset = 256; // not at the start, as from an allocator's chunk
    bool checked = gpu_indirect_check(t.list, c);
    CHECK(checked);
    u64 count_out = c.offset + (u64)max_count * gpu_indirect_check_record_bytes(kind);
    ID3D12Resource* count_buffer = count == ~0u ? nullptr : t.scratch;
    if (kind == INDIRECT_CHECK_DISPATCH) {
        t.list->SetComputeRootSignature(t.signature);
        t.list->SetPipelineState(t.compute);
        t.list->SetComputeRootUnorderedAccessView(0, t.counter->GetGPUVirtualAddress());
    } else {
        t.list->SetGraphicsRootSignature(t.signature);
        t.list->SetPipelineState(kind == INDIRECT_CHECK_DRAW_INDEXED ? t.draw : t.mesh);
        t.list->SetGraphicsRootUnorderedAccessView(0, t.counter->GetGPUVirtualAddress());
        D3D12_INDEX_BUFFER_VIEW ib = {t.indices->GetGPUVirtualAddress(), INDEX_COUNT * 2,
                                      DXGI_FORMAT_R16_UINT};
        t.list->IASetIndexBuffer(&ib);
        t.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
        D3D12_VIEWPORT vp = {0, 0, 1, 1, 0, 1};
        D3D12_RECT sc = {0, 0, 1, 1};
        t.list->RSSetViewports(1, &vp);
        t.list->RSSetScissorRects(1, &sc);
    }
    if (checked) {
        t.list->BeginQuery(t.stats, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
        t.list->ExecuteIndirect(sig, max_count, t.scratch, c.offset, count_buffer,
                                count_buffer ? count_out : 0);
        t.list->EndQuery(t.stats, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
    }
    buffer_barrier(t.list, t.counter, D3D12_BARRIER_SYNC_ALL_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS,
                   D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COPY_SOURCE);
    t.list->CopyBufferRegion(t.readback, 0, t.counter, 0, 4);
    if (checked)
        t.list->ResolveQueryData(t.stats, D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 1, t.readback, 64);
    gpu_indirect_check_report(t.list, true);
    bool done = finish(t);
    sig->Release();
    if (!done)
        return ~0u;
    if (kind != INDIRECT_CHECK_DRAW_INDEXED)
        return t.read[0];
    D3D12_QUERY_DATA_PIPELINE_STATISTICS s;
    memcpy(&s, (const u8*)t.read + 64, sizeof(s));
    return (u32)s.IAVertices;
}

// Records zeroed per kind since `before`.
static void zeroed_since(const u32* before, u32* out) {
    u32 now[INDIRECT_CHECK_KINDS];
    gpu_indirect_check_counts(now);
    for (u32 k = 0; k < INDIRECT_CHECK_KINDS; k++)
        out[k] = now[k] - before[k];
}

// Runs `records` and checks what ran and how many records of `kind` were zeroed (nothing of other kinds).
static void expect(IndirectTest& t, const char* what, IndirectCheckKind kind, const u32* records,
                   u32 record_count, u32 stride, u32 max_count, u32 count, u32 ran, u32 zeroed) {
    u32 before[INDIRECT_CHECK_KINDS], delta[INDIRECT_CHECK_KINDS];
    gpu_indirect_check_counts(before);
    u32 got = run(t, kind, records, record_count, stride, max_count, count);
    zeroed_since(before, delta);
    if (got != ran || delta[kind] != zeroed) {
        printf("FAIL indirect check: %s ran %u (expected %u), zeroed %u (expected %u)\n", what, got, ran,
               delta[kind], zeroed);
        g_failures++;
    }
    for (u32 k = 0; k < INDIRECT_CHECK_KINDS; k++)
        CHECK(k == kind || delta[k] == 0);
}

void test_indirect_check() {
    IndirectTest t = {};
    const char* why = nullptr;
    if (!gpu_init(t.g, &why)) {
        printf("indirect check: skipped (%s)\n", why);
        gpu_release(t.g);
        return;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12 = {};
    if (FAILED(t.g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12))) ||
        !o12.EnhancedBarriersSupported) {
        printf("indirect check: skipped (no enhanced barriers)\n");
        gpu_release(t.g);
        return;
    }
    bool ready = setup(t) && gpu_indirect_check_init(t.g.device);
    CHECK(ready);
    if (!ready) {
        teardown(t);
        gpu_indirect_check_shutdown();
        gpu_release(t.g);
        return;
    }
    const u32 big = 0x33800000; // float bit patterns, as left over in live runs

    // Dispatches, records 16 bytes apart (a title stride larger than the record).
    const u32 dispatches[] = {
        2,      3,     1,   // 6 groups
        0x38f4, big,   big, // zeroed
        65536,  1,     1,   // zeroed: one past the limit
        65535,  1,     1,   // the limit
        0,      70000, 1,   // zeroed: no groups, but a dimension past the limit
    };
    expect(t, "dispatches", INDIRECT_CHECK_DISPATCH, dispatches, 5, 16, 5, ~0u, 6 + 65535, 3);
    // A count buffer: only counted records are checked (and run), and the count is clamped to max_count.
    const u32 counted[] = {1, 1, 1, 0x38f4, big, big, 0x38f4, big, big, 0x38f4, big, big};
    expect(t, "dispatches with a count", INDIRECT_CHECK_DISPATCH, counted, 4, 12, 4, 2, 1, 1);
    const u32 clamped[] = {1, 1, 1, 1, 2, 1, 0x38f4, big, big};
    expect(t, "dispatches with a count past max_count", INDIRECT_CHECK_DISPATCH, clamped, 3, 12, 2, 100, 3,
           0);
    expect(t, "dispatches with a count of 0", INDIRECT_CHECK_DISPATCH, clamped, 3, 12, 3, 0, 0, 0);

    // Indexed draws: index count, instances, first index, base vertex, first instance.
    const u32 draws[] = {
        100,        1,      0,          0, 0, // 100 vertices
        50,         2,      50,         0, 0, // 100 vertices
        0x34800000, 0x38f4, 0,          0, 0, // zeroed
        60,         1,      50,         0, 0, // zeroed: one index past the end
        10,         1,      0xfffffff8, 0, 0, // zeroed: the sum wraps
        0x7fffffff, 0,      0,          0, 0, // no instances: no work, kept
    };
    expect(t, "indexed draws", INDIRECT_CHECK_DRAW_INDEXED, draws, 6, 24, 6, ~0u, 200, 3);

    if (t.g.mesh) {
        const u32 meshes[] = {
            5,      1,   1,   // 5 groups
            0x38f4, big, big, // zeroed
            3,      2,   1,   // zeroed: two rows
            70000,  1,   1,   // zeroed: a row longer than desktop dispatches take
            0,      4,   4,   // no groups: kept
            65535,  1,   1,   // the limit
        };
        expect(t, "mesh dispatches", INDIRECT_CHECK_DISPATCH_MESH, meshes, 6, 12, 6, ~0u, 5 + 65535, 3);
    }

    u32 total[INDIRECT_CHECK_KINDS];
    gpu_indirect_check_counts(total);
    printf("indirect check: zeroed dispatch %u, mesh %u, draw %u as expected%s\n",
           total[INDIRECT_CHECK_DISPATCH], total[INDIRECT_CHECK_DISPATCH_MESH],
           total[INDIRECT_CHECK_DRAW_INDEXED], t.g.mesh ? "" : " (no mesh shaders)");
    teardown(t);
    gpu_indirect_check_shutdown();
    gpu_release(t.g);
}
