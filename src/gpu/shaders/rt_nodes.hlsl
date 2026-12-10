// Stand-in console nodes in title structures' memory, which title code reads after its queries (see
// SHADER_RT_NODE_BYTES in shader/translate.h).
//
// cs_leaves: a bottom-level build's geometry's triangle nodes, from the index and vertex passes' copies
// (32-bit indices, or none: triangle t is vertices 3t to 3t + 2; packed float3 vertices), the geometry's
// dword of the structure's table and, for the build's first geometry, the zeroed header node. One thread per
// triangle.
//
// cs_copy: a copy of a structure's nodes to the title memory of a copy of the structure, 16 bytes per
// thread from 16-byte unit `first` on.

#define ROOT_SIGNATURE "RootConstants(num32BitConstants=4, b0), SRV(t0), SRV(t1), UAV(u0)"

#define NODE_BYTES 64 // SHADER_RT_NODE_BYTES
#define LEAF_ORDER 1u // SHADER_RT_LEAF_ORDER

struct Params {
    uint count;    // triangles (cs_leaves) or 16-byte units (cs_copy)
    uint first;    // the node index of the geometry's first triangle (cs_copy: the first unit)
    uint geometry; // (geometry index << 8) | geometry flags
    uint options;  // bit 0: the triangles have indices; bit 1: write the header node
};

ConstantBuffer<Params> p : register(b0);
ByteAddressBuffer vertices : register(t0); // cs_copy: the source nodes
ByteAddressBuffer indices : register(t1);
RWByteAddressBuffer nodes : register(u0); // the title structure's memory

[RootSignature(ROOT_SIGNATURE)]
[numthreads(64, 1, 1)]
void cs_leaves(uint3 id : SV_DispatchThreadID) {
    uint t = id.x;
    if (t >= p.count)
        return;
    uint3 v = (p.options & 1) ? indices.Load3(t * 12) : uint3(3 * t, 3 * t + 1, 3 * t + 2);
    uint3 c = vertices.Load3(v.z * 12);
    uint node = (p.first + t) * NODE_BYTES;
    nodes.Store3(node, vertices.Load3(v.x * 12));
    nodes.Store3(node + 12, vertices.Load3(v.y * 12));
    nodes.Store3(node + 24, c);
    nodes.Store3(node + 36, c);
    nodes.Store4(node + 48, uint4(p.geometry, t, t, LEAF_ORDER));
    if (t == 0) {
        nodes.Store(NODE_BYTES + (p.geometry >> 8) * 4, p.first);
        if (p.options & 2)
            for (uint h = 0; h < NODE_BYTES; h += 16)
                nodes.Store4(h, uint4(0, 0, 0, 0));
    }
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(64, 1, 1)]
void cs_copy(uint3 id : SV_DispatchThreadID) {
    uint i = p.first + id.x;
    if (id.x < p.count)
        nodes.Store4(i * 16, vertices.Load4(i * 16));
}
