// SPDX-License-Identifier: GPL-3.0-or-later
// D3D12 pipeline build from a scanned store (tessera_warm --d3d12) on WARP:
// a vertex/pixel pair with a root signature made from its bindings, a pixel
// shader no vertex shader feeds (generated feeder), compute shaders with an
// embedded root signature, with a serialized game root signature and with a
// made one, a geometry shader fed by a vertex shader without a position, and
// a domain shader with its hull shader and their vertex shader, and a compute
// shader without reflection (bindings from its declarations). Where the
// device has mesh shaders (WARP from the toolchain, copied to WARP\ next to
// the test), DXIL mesh pipelines too: an amplification shader with the mesh
// shader reading its payload and the pixel shader it feeds, and a mesh shader
// alone, depth only. A geometry shader without a position is built with stream
// output. Where the device runs ray tracing, two DXIL libraries as
// collections: one on the serialized game root signature, one needing the
// serialized local root signature. Exit 0 pass, 77 no D3D12 device, anything
// else fail.
#define wmain tessera_warm_main
#include "../src/warm/main.cpp"
#undef wmain
#include <span>
#include "dxil_shaders.h"

namespace {
Microsoft::WRL::ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* target) {
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, strlen(source), "warm-d3d12-test", nullptr, nullptr, entry, target, 0, 0, &code,
                          &errors))) {
        if (errors) fprintf(stderr, "%s\n", static_cast<const char*>(errors->GetBufferPointer()));
        return nullptr;
    }
    return code;
}

// Store and index in the layer's format (see shader_store_format.h).
using Dxil = std::pair<uint16_t, std::span<const uint8_t>>;
bool write_store(const std::wstring& base, const std::vector<std::pair<uint16_t, ID3DBlob*>>& entries,
                 const std::vector<Dxil>& dxil = {}) {
    std::vector<uint8_t> store(sizeof(TesseraShaderHeader)), index(sizeof(TesseraShaderHeader));
    TesseraShaderHeader h{};
    memcpy(h.magic, TESSERA_SHADER_MAGIC, 8);
    h.version = TESSERA_SHADER_VERSION;
    h.header_size = sizeof h;
    h.entry_size = sizeof(TesseraShaderEntry);
    memcpy(store.data(), &h, sizeof h);
    memcpy(h.magic, TESSERA_SHADER_INDEX_MAGIC, 8);
    h.entry_size = sizeof(TesseraShaderIndexEntry);
    memcpy(index.data(), &h, sizeof h);
    uint64_t hash = 0x1000;
    auto add = [&](uint16_t stage, std::span<const uint8_t> code, uint16_t flags) {
        TesseraShaderEntry e{++hash, static_cast<uint32_t>(code.size()), stage, flags};
        const auto* p = reinterpret_cast<const uint8_t*>(&e);
        store.insert(store.end(), p, p + sizeof e);
        store.insert(store.end(), code.begin(), code.end());
        store.resize((store.size() + 7) & ~size_t{7});
        TesseraShaderIndexEntry ie{e.hash, store.size()};
        const auto* q = reinterpret_cast<const uint8_t*>(&ie);
        index.insert(index.end(), q, q + sizeof ie);
    };
    for (auto [stage, blob] : entries)
        add(stage, {static_cast<const uint8_t*>(blob->GetBufferPointer()), blob->GetBufferSize()}, TESSERA_SHADER_DXBC);
    for (auto [stage, code] : dxil) add(stage, code, TESSERA_SHADER_DXIL);
    for (auto [suffix, bytes] : {std::pair{L".tshd", &store}, std::pair{L".tshi", &index}}) {
        FILE* f = _wfopen((base + suffix).c_str(), L"wb");
        if (!f) return false;
        const bool ok = fwrite(bytes->data(), 1, bytes->size(), f) == bytes->size();
        fclose(f);
        if (!ok) return false;
    }
    return true;
}
}  // namespace

int wmain() {
    // The toolchain's WARP (mesh shaders), loaded by full path before the
    // device; without it the system WARP.
    wchar_t self[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (len && len < MAX_PATH) {
        std::wstring warp(self, len);
        warp.resize(warp.find_last_of(L'\\') + 1);
        LoadLibraryW((warp + L"WARP\\d3d10warp.dll").c_str());
    }
    WarmD3d12 device;
    if (!device.init(true)) return 77;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
    const bool mesh = SUCCEEDED(device.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof options7)) &&
                      options7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    if (!mesh) printf("warm d3d12: no mesh shaders on this device, mesh pipelines skipped\n");
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
    const bool rt = SUCCEEDED(device.dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof options5)) &&
                    options5.RaytracingTier != D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
    if (!rt) printf("warm d3d12: no ray tracing on this device, collections skipped\n");
    const char* vs_src =
        "cbuffer C : register(b0) { float4x4 m; };\n"
        "struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
        "O main(float3 p : POSITION, float2 uv : TEXCOORD0) { O o; o.p = mul(m, float4(p, 1)); o.uv = uv; return o; }";
    const char* ps_src =
        "Texture2D t : register(t0); SamplerState s : register(s0);\n"
        "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target { return t.Sample(s, uv); }";
    const char* lonely_src =
        "float4 main(float4 p : SV_Position, nointerpolation uint id : INSTANCE_DATA3) : SV_Target1 { return id; }";
    const char* cs_src =
        "RWBuffer<uint> u : register(u0); [numthreads(8, 1, 1)] void main(uint i : SV_DispatchThreadID) { u[i] = i; }";
    const char* cs_own_src =
        "#define RS \"DescriptorTable(UAV(u1))\"\n"
        "RWBuffer<uint> u : register(u1); [RootSignature(RS)] [numthreads(4, 1, 1)] void main(uint i : SV_DispatchThreadID) { u[i] = 1; }";
    const char* cs_game_src =
        "Texture2D<float> t[4] : register(t0, space1); RWBuffer<float> u : register(u0);\n"
        "[numthreads(1, 1, 1)] void main(uint i : SV_DispatchThreadID) { u[i] = t[i & 3].Load(int3(0, 0, 0)); }";
    // A vertex shader that only feeds a geometry shader (no SV_Position).
    const char* vs_gs_src = "float3 main(float3 p : POSITION) : WORLDPOS { return p; }";
    const char* gs_src =
        "struct O { float4 p : SV_Position; };\n"
        "[maxvertexcount(3)] void main(triangle float3 w[3] : WORLDPOS, inout TriangleStream<O> s) {\n"
        "  for (int i = 0; i < 3; ++i) { O o; o.p = float4(w[i], 1); s.Append(o); } }";
    // A geometry shader writing no position: stream output only.
    const char* gs_so_src =
        "struct O { float3 w : WORLDPOS; float id : PRIM; };\n"
        "[maxvertexcount(3)] void main(triangle float3 w[3] : WORLDPOS, uint p : SV_PrimitiveID, inout TriangleStream<O> s) {\n"
        "  for (int i = 0; i < 3; ++i) { O o; o.w = w[i] * 2; o.id = p; s.Append(o); } }";
    // Tessellation: a vertex shader feeding a tri-domain hull shader (3 control
    // points), and a domain shader that writes the position.
    const char* vs_hs_src = "float3 main(float3 p : POSITION) : CPOS { return p; }";
    const char* hs_src =
        "struct C { float3 p : CPOS; }; struct K { float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; };\n"
        "K patch(InputPatch<C, 3> ip) { K k; k.e[0] = k.e[1] = k.e[2] = k.i = 4; return k; }\n"
        "[domain(\"tri\")] [partitioning(\"integer\")] [outputtopology(\"triangle_cw\")] [outputcontrolpoints(3)]\n"
        "[patchconstantfunc(\"patch\")] C main(InputPatch<C, 3> ip, uint i : SV_OutputControlPointID) { return ip[i]; }";
    const char* ds_src =
        "struct C { float3 p : CPOS; }; struct K { float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; };\n"
        "[domain(\"tri\")] float4 main(K k, float3 b : SV_DomainLocation, const OutputPatch<C, 3> cp) : SV_Position {\n"
        "  return float4(cp[0].p * b.x + cp[1].p * b.y + cp[2].p * b.z, 1); }";
    // Bindings no game root signature covers (t3 in space 2, s1), reflection stripped.
    const char* cs_bare_src =
        "Texture2D<float> t : register(t3, space2); SamplerState s : register(s1); RWBuffer<float> u : register(u2);\n"
        "[numthreads(1, 1, 1)] void main(uint i : SV_DispatchThreadID) { u[i] = t.SampleLevel(s, 0.5, 0); }";
    const char* game_root_src =
        "#define GAME \"RootFlags(0), CBV(b0), DescriptorTable(SRV(t0, space = 1, numDescriptors = 8), UAV(u0, numDescriptors = 4))\"\n";
    auto vs = compile(vs_src, "main", "vs_5_1"), ps = compile(ps_src, "main", "ps_5_1"),
         lonely = compile(lonely_src, "main", "ps_5_1"), cs = compile(cs_src, "main", "cs_5_1"),
         cs_own = compile(cs_own_src, "main", "cs_5_1"), cs_game = compile(cs_game_src, "main", "cs_5_1"),
         game_root = compile(game_root_src, "GAME", "rootsig_1_1"), vs_gs = compile(vs_gs_src, "main", "vs_5_1"),
         gs = compile(gs_src, "main", "gs_5_1"), vs_hs = compile(vs_hs_src, "main", "vs_5_1"),
         hs = compile(hs_src, "main", "hs_5_1"), ds = compile(ds_src, "main", "ds_5_1"),
         cs_full = compile(cs_bare_src, "main", "cs_5_1"), gs_so = compile(gs_so_src, "main", "gs_5_1");
    // A local root signature (fxc's rootsig profiles have no LOCAL flag): four root constants at b1.
    Microsoft::WRL::ComPtr<ID3DBlob> local_root, local_errors;
    {
        D3D12_ROOT_PARAMETER1 constants{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
        constants.Constants = {1, 0, 4};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{D3D_ROOT_SIGNATURE_VERSION_1_1};
        desc.Desc_1_1 = {1, &constants, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE};
        if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &local_root, &local_errors))) local_root = nullptr;
    }
    if (!vs || !ps || !lonely || !cs || !cs_own || !cs_game || !game_root || !vs_gs || !gs || !vs_hs || !hs || !ds ||
        !cs_full || !gs_so || !local_root)
        return 2;
    Microsoft::WRL::ComPtr<ID3DBlob> cs_bare;
    if (FAILED(D3DStripShader(cs_full->GetBufferPointer(), cs_full->GetBufferSize(), D3DCOMPILER_STRIP_REFLECTION_DATA,
                              &cs_bare)) ||
        !d3d12_build::part(static_cast<const uint8_t*>(cs_bare->GetBufferPointer()), cs_bare->GetBufferSize(), "RDEF")
             .empty())
        return 13;

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring base = std::wstring(temp) + L"tessera-warm-d3d12-test";
    DeleteFileW((base + L".warp.twarm").c_str());
    if (!write_store(base, {{TESSERA_STAGE_PS, ps.Get()}, {TESSERA_STAGE_VS, vs.Get()},
                            {TESSERA_STAGE_PS, lonely.Get()}, {TESSERA_STAGE_CS, cs.Get()},
                            {TESSERA_STAGE_CS, cs_own.Get()}, {TESSERA_STAGE_CS, cs_game.Get()},
                            {TESSERA_STAGE_GS, gs.Get()}, {TESSERA_STAGE_VS, vs_gs.Get()},
                            {TESSERA_STAGE_DS, ds.Get()}, {TESSERA_STAGE_HS, hs.Get()},
                            {TESSERA_STAGE_VS, vs_hs.Get()}, {TESSERA_STAGE_CS, cs_bare.Get()},
                            {TESSERA_STAGE_GS, gs_so.Get()}},
                     {{TESSERA_STAGE_PS, mesh_ps}, {TESSERA_STAGE_MS, mesh_ms_payload},
                      {TESSERA_STAGE_MS, mesh_ms_alone}, {TESSERA_STAGE_AS, mesh_as},
                      {TESSERA_STAGE_LIB, rt_global}, {TESSERA_STAGE_LIB, rt_local}}) ||
        !write_store(base + L".rs", {{TESSERA_STAGE_ROOT_SIGNATURE, game_root.Get()},
                                     {TESSERA_STAGE_ROOT_SIGNATURE, local_root.Get()}}))
        return 3;
    std::vector<uint8_t> store, index;
    if (!read_file(base + L".tshd", &store) || !read_file(base + L".tshi", &index)) return 4;
    const auto shaders = load_store(store, index);
    if (shaders.size() != 19) return 5;
    // The game's root signatures: cs_own's embedded one and the serialized GAME and LOCAL ones.
    {
        std::vector<uint8_t> rs_store, rs_index;
        if (!read_file(base + L".rs.tshd", &rs_store) || !read_file(base + L".rs.tshi", &rs_index)) return 11;
        d3d12_build::RootPool pool;
        pool.collect(device.dev.Get(), shaders, load_store(rs_store, rs_index));
        if (pool.list.size() != 3 || std::count_if(pool.list.begin(), pool.list.end(), [](auto& e) { return e.local; }) != 1) {
            fprintf(stderr, "root signature pool: %zu, want 3 (one local)\n", pool.list.size());
            return 12;
        }
    }
    // Two threads: the log must still settle each shader once.
    if (build_d3d12(device, base, shaders, false, false, L".warp.twarm", 2) != 0) return 6;
    std::vector<uint8_t> log;
    if (!read_file(base + L".warp.twarm", &log)) return 7;
    std::unordered_set<uint64_t> pending;
    const auto results = outcomes(log, &pending);
    // Without mesh shaders the four DXIL mesh shaders are skipped, without ray tracing the two libraries.
    const size_t want = 13 + (mesh ? 4 : 0) + (rt ? 2 : 0);
    size_t ok = 0;
    for (const auto& [hash, word] : results) ok += word == 'o';
    if (ok != want || results.size() != 19 || !pending.empty()) {
        fwrite(log.data(), 1, log.size(), stderr);
        return 8;
    }
    // A second run finds every shader settled.
    if (build_d3d12(device, base, shaders, false, false, L".warp.twarm", 2) != 0) return 9;
    std::vector<uint8_t> again;
    if (!read_file(base + L".warp.twarm", &again) || again.size() != log.size()) return 10;
    for (const wchar_t* suffix : {L".tshd", L".tshi", L".rs.tshd", L".rs.tshi", L".warp.twarm"})
        DeleteFileW((base + suffix).c_str());
    printf("warm d3d12: %zu of %zu built\n", want, shaders.size());
    return 0;
}
