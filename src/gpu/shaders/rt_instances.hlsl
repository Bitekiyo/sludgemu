// Copies a top-level build's instance descriptions from title memory for the desktop build (see
// gpu/rt_structures.h): each names its bottom-level structure by title address, which becomes the desktop
// structure's address through the address directory's bottom-level table (gpu/address_directory.h).
// Instances of structures the table doesn't hold, or that have no stand-in nodes, are left out: inactive (a
// null structure and no mask bit). Desktop instances hold the title GPU address >> 8 of their structure's
// stand-in nodes in InstanceID and the hit group contribution, and only the flags DXR knows; the title
// structure's memory gets the instances' stand-in nodes (see SHADER_RT_INSTANCE_NODE_BYTES in
// shader/translate.h), which name the bottom-level structures' nodes in place of the structures.
//
// One thread per instance description (64 bytes: the transform, then the dwords holding InstanceID and
// InstanceMask, the hit group contribution and flags, then the structure's address).

#define ROOT_SIGNATURE "RootConstants(num32BitConstants=5, b0), SRV(t0), SRV(t1), UAV(u0), UAV(u1)"

struct Params {
    uint count;
    uint table;  // where the bottom-level table starts in the directory (bytes; entries of 32)
    uint bits;   // log2 of its entries
    uint probes; // entries looked at from the first
    uint hash;   // the multiplier hashing address >> 8
};

ConstantBuffer<Params> p : register(b0);
ByteAddressBuffer directory : register(t0);
ByteAddressBuffer src : register(t1);
RWByteAddressBuffer dst : register(u0);
RWByteAddressBuffer nodes : register(u1); // the title structure's memory

#define NODE_BYTES   128 // SHADER_RT_INSTANCE_NODE_BYTES
#define DXR_FLAGS    0x0Fu // D3D12_RAYTRACING_INSTANCE_FLAGS desktop GPUs take (consoles add more)
// The header's root node pointer (SHADER_RT_ROOT_OFFSET, SHADER_RT_ROOT_POINTER).
#define ROOT_OFFSET  48
#define ROOT_POINTER 0x15u

// The inverse of the affine transform with rows r0-r2 (a 3x3 matrix and the translation in .w).
void invert(float4 r0, float4 r1, float4 r2, out float4 o0, out float4 o1, out float4 o2) {
    float3x3 m = float3x3(r0.xyz, r1.xyz, r2.xyz);
    float3 c0 = cross(m[1], m[2]), c1 = cross(m[2], m[0]), c2 = cross(m[0], m[1]);
    float det = dot(m[0], c0);
    float s = det != 0 ? 1.0 / det : 0.0;
    float3x3 inv = transpose(float3x3(c0, c1, c2)) * s;
    float3 t = -mul(inv, float3(r0.w, r1.w, r2.w));
    o0 = float4(inv[0], t.x);
    o1 = float4(inv[1], t.y);
    o2 = float4(inv[2], t.z);
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(64, 1, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= p.count)
        return;
    uint at = i * 64;
    uint4 d0 = src.Load4(at);
    uint4 d1 = src.Load4(at + 16);
    uint4 d2 = src.Load4(at + 32);
    uint4 d3 = src.Load4(at + 48);
    uint2 title = d3.zw;
    uint2 desktop = uint2(0, 0), leaves = uint2(0, 0);
    uint key = (title.x >> 8) | (title.y << 24);
    uint start = (key * p.hash) >> (32 - p.bits);
    for (uint k = 0; k < p.probes; k++) {
        uint e = (start + k) & ((1u << p.bits) - 1);
        uint4 entry = directory.Load4(p.table + e * 32);
        if (entry.x == title.x && entry.y == title.y && (title.x | title.y) != 0) {
            desktop = entry.zw;
            leaves = directory.Load2(p.table + e * 32 + 16);
            break;
        }
        if (entry.x == 0 && entry.y == 0)
            break;
    }
    // The stand-in node: the transform, the title's InstanceID and mask, contribution and flags, then the
    // structure's nodes' address >> 8, the inverse transform and the instance's index.
    uint nodes_key = (leaves.x >> 8) | (leaves.y << 24);
    float4 w0, w1, w2;
    invert(asfloat(d0), asfloat(d1), asfloat(d2), w0, w1, w2);
    uint node = (i + 1) * NODE_BYTES; // past the header
    if (i == 0) {
        for (uint h = 0; h < NODE_BYTES; h += 16)
            nodes.Store4(h, uint4(0, 0, 0, 0));
        nodes.Store(ROOT_OFFSET, ROOT_POINTER);
    }
    nodes.Store4(node, d0);
    nodes.Store4(node + 16, d1);
    nodes.Store4(node + 32, d2);
    nodes.Store4(node + 48, uint4(d3.x, d3.y, 0, nodes_key));
    nodes.Store4(node + 64, asuint(w0));
    nodes.Store4(node + 80, asuint(w1));
    nodes.Store4(node + 96, asuint(w2));
    nodes.Store4(node + 112, uint4(i, 0, 0, 0));

    uint mask = d3.x & 0xFF000000u; // InstanceMask (the top byte of InstanceID's dword)
    if ((desktop.x | desktop.y) == 0 || nodes_key == 0) {
        mask = 0; // no ray can hit it
        desktop = uint2(0, 0);
    }
    d3.x = mask | (nodes_key & 0x00FFFFFFu);
    d3.y = ((d3.y >> 24) & DXR_FLAGS) << 24 | (nodes_key >> 24);
    d3.zw = desktop;
    dst.Store4(at, d0);
    dst.Store4(at + 16, d1);
    dst.Store4(at + 32, d2);
    dst.Store4(at + 48, d3);
}
