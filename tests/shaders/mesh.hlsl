// SPDX-License-Identifier: GPL-3.0-or-later
// Mesh pipeline test shaders (DXIL, shader model 6.5), compiled into
// tests/dxil_shaders.h by tools/dxil_shaders.ps1.
struct Payload { uint base; float scale; };
struct Vertex { float4 position : SV_Position; float2 uv : TEXCOORD0; };

// Amplification shader writing an 8-byte payload.
groupshared Payload shared_payload;
[numthreads(1, 1, 1)]
void as_main(uint group : SV_GroupID) {
    shared_payload.base = group;
    shared_payload.scale = 0.5;
    DispatchMesh(1, 1, 1, shared_payload);
}

// Mesh shader reading that payload; its outputs feed ps_main.
[outputtopology("triangle")] [numthreads(3, 1, 1)]
void ms_payload(uint t : SV_GroupThreadID, in payload Payload p, out vertices Vertex v[3], out indices uint3 tri[1]) {
    SetMeshOutputCounts(3, 1);
    v[t].position = float4(float(t) * p.scale, float(p.base), 0, 1);
    v[t].uv = float2(t, 0);
    if (t == 0) tri[0] = uint3(0, 1, 2);
}

// Mesh shader without a payload writing only a position (no pixel shader links: depth only).
struct Position { float4 position : SV_Position; };
[outputtopology("line")] [numthreads(2, 1, 1)]
void ms_alone(uint t : SV_GroupThreadID, out vertices Position v[2], out indices uint2 edge[1]) {
    SetMeshOutputCounts(2, 1);
    v[t].position = float4(t, 0, 0, 1);
    if (t == 0) edge[0] = uint2(0, 1);
}

Texture2D tex : register(t0);
SamplerState smp : register(s0);
float4 ps_main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return tex.Sample(smp, uv);
}
