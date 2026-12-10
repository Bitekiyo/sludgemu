// Copies a bottom-level build's vertex positions from title memory as tightly packed float3 for the desktop
// build (see gpu/rt_structures.h), decoded from the formats DXR takes. A position that isn't finite, or is
// farther out than any scene (MAX_COORDINATE), becomes NaN in X, which makes its triangles inactive: desktop
// builders compute bounds in 32-bit floats, and such values overflow them (a build can then outlive the GPU's
// timeout).
//
// One thread per vertex.

#define ROOT_SIGNATURE "RootConstants(num32BitConstants=4, b0), SRV(t0), UAV(u0)"

// Kinds, as RtVertexKind in gpu/rt_structures.h.
#define KIND_FLOAT3 0
#define KIND_FLOAT2 1
#define KIND_HALF4  2
#define KIND_HALF2  3
#define KIND_SNORM4 4
#define KIND_SNORM2 5

#define MAX_COORDINATE 1e18f

struct Params {
    uint count;
    uint stride;
    uint kind;
    uint bias; // bytes from the source view's start to the first vertex
};

ConstantBuffer<Params> p : register(b0);
ByteAddressBuffer src : register(t0);
RWByteAddressBuffer dst : register(u0);

// The 32 bits at byte `at` (2-byte aligned).
uint load_at(uint at) {
    uint lo = src.Load(at & ~3u);
    if ((at & 3) == 0)
        return lo;
    uint hi = src.Load((at & ~3u) + 4);
    return (lo >> 16) | (hi << 16);
}

float snorm16(uint v) {
    int s = int(v << 16) >> 16;
    return max(float(s) / 32767.0, -1.0);
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(64, 1, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    uint i = id.x;
    if (i >= p.count)
        return;
    uint at = p.bias + i * p.stride;
    float3 v = float3(0, 0, 0);
    if (p.kind == KIND_FLOAT3) {
        v = asfloat(uint3(load_at(at), load_at(at + 4), load_at(at + 8)));
    } else if (p.kind == KIND_FLOAT2) {
        v.xy = asfloat(uint2(load_at(at), load_at(at + 4)));
    } else if (p.kind == KIND_HALF4 || p.kind == KIND_HALF2) {
        uint xy = load_at(at);
        v.xy = f16tof32(uint2(xy, xy >> 16));
        if (p.kind == KIND_HALF4)
            v.z = f16tof32(load_at(at + 4));
    } else {
        uint xy = load_at(at);
        v.xy = float2(snorm16(xy), snorm16(xy >> 16));
        if (p.kind == KIND_SNORM4)
            v.z = snorm16(load_at(at + 4));
    }
    // On the bits: infinities and NaNs compare above every finite value (the compiler may assume no NaNs).
    if (any((asuint(v) & 0x7FFFFFFFu) > asuint(MAX_COORDINATE)))
        v.x = asfloat(0x7FC00000u);
    dst.Store3(i * 12, asuint(v));
}
