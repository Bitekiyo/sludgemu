// Copies a top-level build's instance descriptions from title memory for the desktop build (see
// gpu/rt_structures.h): each names its bottom-level structure by title address, which becomes the desktop
// structure's address through the address directory's bottom-level table (gpu/address_directory.h).
// Instances of structures the table doesn't hold are left out: inactive (a null structure and no mask bit).
//
// One thread per instance description (64 bytes: the transform, then the dwords holding InstanceID and
// InstanceMask, the hit group contribution and flags, then the structure's address).

#define ROOT_SIGNATURE "RootConstants(num32BitConstants=5, b0), SRV(t0), SRV(t1), UAV(u0)"

struct Params {
    uint count;
    uint table;  // where the bottom-level table starts in the directory (bytes)
    uint bits;   // log2 of its entries
    uint probes; // entries looked at from the first
    uint hash;   // the multiplier hashing address >> 8
};

ConstantBuffer<Params> p : register(b0);
ByteAddressBuffer directory : register(t0);
ByteAddressBuffer src : register(t1);
RWByteAddressBuffer dst : register(u0);

#define FREED 1u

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
    uint2 desktop = uint2(0, 0);
    uint key = (title.x >> 8) | (title.y << 24);
    uint start = (key * p.hash) >> (32 - p.bits);
    for (uint k = 0; k < p.probes; k++) {
        uint e = (start + k) & ((1u << p.bits) - 1);
        uint4 entry = directory.Load4(p.table + e * 16);
        if (entry.x == title.x && entry.y == title.y && (title.x | title.y) != 0) {
            desktop = entry.zw;
            break;
        }
        if (entry.x == 0 && entry.y == 0)
            break;
    }
    if ((desktop.x | desktop.y) == 0)
        d3.x &= 0x00FFFFFFu; // InstanceMask (the top byte of InstanceID's dword): no ray can hit it
    d3.zw = desktop;
    dst.Store4(at, d0);
    dst.Store4(at + 16, d1);
    dst.Store4(at + 32, d2);
    dst.Store4(at + 48, d3);
}
