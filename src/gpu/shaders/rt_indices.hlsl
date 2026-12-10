// Copies a bottom-level build's index buffer from title memory as 32-bit indices for the desktop build (see
// gpu/rt_structures.h). A triangle with an index at or past the vertex count becomes (0, 0, 0): a degenerate
// triangle, which no ray hits. DXR leaves such indices undefined (desktop GPUs may read past the vertex
// buffer and fault); console builders take them.
//
// One thread per triangle.

#define ROOT_SIGNATURE "RootConstants(num32BitConstants=4, b0), SRV(t0), UAV(u0)"

struct Params {
    uint triangles;
    uint vertices;
    uint wide; // 32-bit indices (else 16-bit)
    uint bias; // bytes from the source view's start to the first index (16-bit indices may start mid-dword)
};

ConstantBuffer<Params> p : register(b0);
ByteAddressBuffer src : register(t0);
RWByteAddressBuffer dst : register(u0);

uint read_index(uint i) {
    if (p.wide)
        return src.Load(p.bias + i * 4);
    uint at = p.bias + i * 2;
    uint word = src.Load(at & ~3u);
    return (at & 2) ? word >> 16 : word & 0xFFFFu;
}

[RootSignature(ROOT_SIGNATURE)]
[numthreads(64, 1, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    uint t = id.x;
    if (t >= p.triangles)
        return;
    uint3 v = uint3(read_index(t * 3), read_index(t * 3 + 1), read_index(t * 3 + 2));
    if (any(v >= p.vertices))
        v = uint3(0, 0, 0);
    dst.Store3(t * 12, v);
}
