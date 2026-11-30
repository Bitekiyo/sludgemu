// Checks indirect records against desktop limits before ExecuteIndirect reads them (see
// gpu/indirect_check.h): copies up to `max_count` records (fewer when a count buffer says so) from the
// title's memory to a buffer of our own, records outside the limits zeroed, and counts what it zeroed.
// ExecuteIndirect then reads the copies and the count written here.
//
// Records whose work is empty (a zero count of indices, instances or groups) are kept as they are:
// they do nothing, and producers write them on purpose (culled work).
//
// One thread per record.

#define ROOT_SIGNATURE "RootConstants(num32BitConstants=6, b0), SRV(t0), SRV(t1), UAV(u0), UAV(u1)"

// Kinds, as IndirectCheckKind in gpu/indirect_check.h.
#define KIND_DRAW_INDEXED  0
#define KIND_DISPATCH      1
#define KIND_DISPATCH_MESH 2

// D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION, also the mesh dispatch limit per dimension.
#define MAX_GROUPS_PER_DIMENSION 65535

struct Params {
    uint kind;
    uint stride;      // bytes from one source record to the next
    uint max_count;
    uint has_count;   // t1 holds the record count
    uint index_limit; // indexed draws: indices in the bound index buffer
    uint count_out;   // where the record count goes in `dst` (bytes)
};

ConstantBuffer<Params> p : register(b0);
ByteAddressBuffer src : register(t0);       // the first record
ByteAddressBuffer count_src : register(t1); // the record count (when has_count)
RWByteAddressBuffer dst : register(u0);     // records of 20 (indexed draws) or 12 bytes, then the count
RWByteAddressBuffer zeroed : register(u1);  // records zeroed, a dword per kind

[RootSignature(ROOT_SIGNATURE)]
[numthreads(64, 1, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    uint count = p.max_count;
    if (p.has_count) {
        count = min(count_src.Load(0), count);
        if (i == 0)
            dst.Store(p.count_out, count);
    }
    if (i >= count)
        return;
    uint at = i * p.stride;
    if (p.kind == KIND_DRAW_INDEXED) {
        // Index count, instance count, first index, base vertex; first instance.
        uint4 r = src.Load4(at);
        uint first_instance = src.Load(at + 16);
        // Indices past the bound index buffer: the record isn't one the title meant (leftover data).
        bool work = r.x != 0 && r.y != 0;
        if (work && (r.z > p.index_limit || r.x > p.index_limit - r.z)) {
            r = uint4(0, 0, 0, 0);
            first_instance = 0;
            zeroed.InterlockedAdd(KIND_DRAW_INDEXED * 4, 1);
        }
        dst.Store4(i * 20, r);
        dst.Store(i * 20 + 16, first_instance);
        return;
    }
    uint3 g = src.Load3(at);
    bool outside = max(g.x, max(g.y, g.z)) > MAX_GROUPS_PER_DIMENSION;
    // Console mesh dispatches are one row of groups (see list_dispatch_mesh).
    if (p.kind == KIND_DISPATCH_MESH && g.x != 0 && g.y != 0 && g.z != 0)
        outside = outside || g.y != 1 || g.z != 1;
    if (outside) {
        g = uint3(0, 0, 0);
        zeroed.InterlockedAdd(p.kind * 4, 1);
    }
    dst.Store3(i * 12, g);
}
