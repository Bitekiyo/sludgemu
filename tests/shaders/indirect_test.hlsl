// Work the indirect record check test runs through ExecuteIndirect: compute and mesh groups count
// themselves into u0[0]; draws are counted by the pipeline statistics (IA vertices).

#define ROOT_SIGNATURE "RootFlags(0), UAV(u0)"

RWByteAddressBuffer counter : register(u0);

[RootSignature(ROOT_SIGNATURE)]
[numthreads(1, 1, 1)]
void cs_main() {
    counter.InterlockedAdd(0, 1);
}

struct Vertex {
    float4 position : SV_Position;
};

[RootSignature(ROOT_SIGNATURE)]
[outputtopology("triangle")]
[numthreads(1, 1, 1)]
void ms_main(out vertices Vertex v[1], out indices uint3 t[1]) {
    // One degenerate triangle (nothing rasterizes).
    SetMeshOutputCounts(1, 1);
    v[0].position = float4(0, 0, 0, 1);
    t[0] = uint3(0, 0, 0);
    counter.InterlockedAdd(0, 1);
}

[RootSignature(ROOT_SIGNATURE)]
float4 vs_main(uint id : SV_VertexID) : SV_Position {
    return float4(0, 0, 0, 1);
}
