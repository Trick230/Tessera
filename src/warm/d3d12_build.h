// SPDX-License-Identifier: GPL-3.0-or-later
// D3D12 offline pipeline build from scanned bytecode (S3, S4), included by
// main.cpp inside its anonymous namespace (uses Shader, signature, Log).
//
// Without a recording there is no pipeline description, so each shader is
// built into a valid pipeline that is as close to the game's as the files
// allow:
//   root signature: the shader's own (RTS0), else the game's root signatures
//     (every RTS0 in its shaders and serialized root signatures found by the
//     scan, most used first; the runtime rejects one that does not cover the
//     shader's bindings before compiling anything), else one made from the
//     shader's bindings (PSV0, RDEF, or the DXBC declarations when stripped);
//   pixel shaders: paired with a game vertex shader whose outputs link to
//     their inputs (DXBC ones get a generated vertex shader otherwise);
//   vertex shaders not used by any pair: built alone (depth only);
//   geometry shaders: with a game vertex shader whose outputs link to their
//     inputs (a generated one for DXBC otherwise), the topology from their
//     input primitive, depth only;
//   domain shaders: with a hull shader of the same domain whose control point
//     and patch constant outputs link to their inputs, and a vertex shader
//     feeding that hull shader (a generated one for DXBC otherwise), patch
//     topology, with a pixel shader their outputs feed (depth only without);
//   mesh shaders (device with mesh shader support): alone, or with an
//     amplification shader of the same payload size when they read one,
//     with a pixel shader their vertex and primitive outputs feed (depth
//     only without);
//   compute: one pipeline each.
// Pipelines are created on several threads (PSO creation is free-threaded and
// the driver compiles in the calling thread). "try" lines are written before
// each creation, so a crash marks only the pipelines in flight as failed.
// Its standard headers are included by main.cpp, outside the anonymous namespace.
#pragma once

namespace d3d12_build {

// DXBC part payload by FourCC, empty when missing.
std::span<const uint8_t> part(const uint8_t* b, size_t n, const char* fourcc) {
    if (n < 32 || memcmp(b, "DXBC", 4) != 0) return {};
    uint32_t parts = 0;
    memcpy(&parts, b + 28, 4);
    if (parts > 64 || 32 + 4ull * parts > n) return {};
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t off = 0, size = 0;
        memcpy(&off, b + 32 + 4 * i, 4);
        if (off + 8ull > n) return {};
        memcpy(&size, b + off + 4, 4);
        if (memcmp(b + off, fourcc, 4) != 0) continue;
        if (off + 8ull + size > n) return {};
        return {b + off + 8, size};
    }
    return {};
}

struct Binding {
    D3D12_DESCRIPTOR_RANGE_TYPE type;
    uint32_t space, lower, upper;  // upper inclusive; UINT32_MAX: unbounded
    bool operator<(const Binding& o) const {
        return std::tie(type, space, lower, upper) < std::tie(o.type, o.space, o.lower, o.upper);
    }
    bool operator==(const Binding& o) const = default;
};

// What a shader binds: PSV0 resources (DXIL) or RDEF bind points (DXBC 5.1),
// plus the descriptor-heap indexing bits from SFI0 (shader model 6.6).
struct Bindings {
    std::vector<Binding> list;
    bool resource_heap = false, sampler_heap = false, known = false;
    bool stream_output = false;  // a geometry shader writing stream output
};

// PSVResourceType: 1 sampler, 2 CBV, 3-5 SRV, 6-9 UAV.
bool range_type(uint32_t psv, D3D12_DESCRIPTOR_RANGE_TYPE* out) {
    if (psv == 1) *out = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    else if (psv == 2) *out = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    else if (psv >= 3 && psv <= 5) *out = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    else if (psv >= 6 && psv <= 9) *out = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    else return false;
    return true;
}

bool psv_bindings(std::span<const uint8_t> psv, Bindings* out) {
    // u32 runtime info size, runtime info, u32 resource count, then (when
    // nonzero) u32 bind info size and the bind infos (type, space, lower, upper, ...).
    uint32_t info = 0, count = 0, stride = 0;
    if (psv.size() < 4) return false;
    memcpy(&info, psv.data(), 4);
    size_t at = 4ull + info;
    if (at + 4 > psv.size()) return false;
    memcpy(&count, psv.data() + at, 4);
    at += 4;
    if (count) {
        if (at + 4 > psv.size()) return false;
        memcpy(&stride, psv.data() + at, 4);
        at += 4;
        if (stride < 16 || at + uint64_t{stride} * count > psv.size()) return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t f[4];
        memcpy(f, psv.data() + at + size_t{stride} * i, sizeof f);
        Binding b{};
        if (!range_type(f[0], &b.type)) continue;
        b.space = f[1];
        b.lower = f[2];
        b.upper = f[3] < f[2] ? UINT32_MAX : f[3];  // unbounded arrays
        out->list.push_back(b);
    }
    return true;
}

// RDEF resource bindings of DXBC shader model 5.1 (space in the 5.1 layout).
bool rdef_bindings(std::span<const uint8_t> rdef, Bindings* out) {
    // Header: cb count, cb offset, binding count, binding offset, ... Binding
    // entries (5.1: 40 bytes): name, type, return type, dimension, samples,
    // bind point, bind count, flags, space, id.
    if (rdef.size() < 28) return false;
    uint32_t h[7];
    memcpy(h, rdef.data(), sizeof h);
    const uint32_t count = h[2], offset = h[3], version = h[4];
    const bool v51 = (version & 0xFFFF) >= 0x0501;
    const size_t stride = v51 ? 40 : 32;
    if (offset + uint64_t{stride} * count > rdef.size()) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t f[10]{};
        memcpy(f, rdef.data() + offset + stride * i, stride);
        Binding b{};
        // D3D_SHADER_INPUT_TYPE: 0 cbuffer, 1 tbuffer, 2 texture, 3 sampler,
        // 4 uav typed, 5 structured, 6 uav rw structured, 7 byte address,
        // 8 uav rw byte address, 9 append, 10 consume, 11 rw structured with counter.
        switch (f[1]) {
            case 0: b.type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV; break;
            case 1: case 2: case 5: case 7: b.type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; break;
            case 3: b.type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; break;
            case 4: case 6: case 8: case 9: case 10: case 11: b.type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; break;
            default: continue;
        }
        b.lower = f[5];
        // Bind count 0 or ~0: unbounded array.
        b.upper = f[6] == 0 || f[6] == UINT32_MAX ? UINT32_MAX : f[5] + f[6] - 1;
        b.space = v51 ? f[8] : 0;
        out->list.push_back(b);
    }
    return true;
}

// DXBC declarations, for shaders whose reflection (RDEF) was stripped:
// dcl_constantbuffer, dcl_sampler, dcl_resource(_raw, _structured) and
// dcl_uav_*. Shader model 5.1 indexes them [id][lower][upper] and ends each
// with its space; earlier models give the register alone, in space 0.
bool decl_bindings(const Shader& s, Bindings* out) {
    auto code = part(s.code, s.size, "SHEX");
    if (code.empty()) code = part(s.code, s.size, "SHDR");
    if (code.size() < 8) return false;
    auto word = [&](size_t at) {
        uint32_t w = 0;
        memcpy(&w, code.data() + at, 4);
        return w;
    };
    const uint32_t version = word(0);
    const bool v51 = ((version >> 4) & 0xF) > 5 || (((version >> 4) & 0xF) == 5 && (version & 0xF) >= 1);
    for (size_t at = 8; at + 4 <= code.size();) {
        const uint32_t token = word(at), op = token & 0x7FF;
        uint32_t len = (token >> 24) & 0x7F;
        if (op == 53 && at + 8 <= code.size()) len = word(at + 4);  // custom data
        // A length in the next token (or a malformed one): the rest is unknown.
        if (!len || at + size_t{len} * 4 > code.size()) return false;
        D3D12_DESCRIPTOR_RANGE_TYPE type;
        bool known = true;
        switch (op) {
            case 89: type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV; break;
            case 90: type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER; break;
            case 88: case 161: case 162: type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; break;
            case 156: case 157: case 158: type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; break;
            default: known = false;
        }
        if (known) {
            const size_t end = at + size_t{len} * 4;
            size_t p = at + 4;
            for (uint32_t t = token; (t >> 31) && p < end; p += 4) t = word(p);  // extended opcode tokens
            if (p + 4 > end) return false;
            const uint32_t operand = word(p);
            p += 4;
            for (uint32_t t = operand; (t >> 31) && p < end; p += 4) t = word(p);  // extended operand tokens
            const uint32_t dims = (operand >> 20) & 3;
            // Every index must be an immediate 32-bit value.
            for (uint32_t d = 0; d < dims; ++d)
                if ((operand >> (22 + 3 * d)) & 7) return false;
            if (p + 4ull * dims > end) return false;
            Binding b{};
            b.type = type;
            if (v51) {
                if (dims != 3 || end - 4 <= p + 8) return false;
                b.lower = word(p + 4);
                b.upper = word(p + 8);
                b.space = word(end - 4);
            } else {
                if (!dims) return false;
                b.lower = b.upper = word(p);
            }
            out->list.push_back(b);
        }
        at += size_t{len} * 4;
    }
    return true;
}

// Sorted, with overlapping or adjacent ranges of one type and space joined:
// a root signature rejects overlapping ranges.
void normalize(std::vector<Binding>* list) {
    std::sort(list->begin(), list->end());
    std::vector<Binding> out;
    for (const Binding& b : *list) {
        if (!out.empty() && out.back().type == b.type && out.back().space == b.space &&
            (out.back().upper == UINT32_MAX || b.lower <= out.back().upper + 1)) {
            out.back().upper = std::max(out.back().upper, b.upper);
            continue;
        }
        out.push_back(b);
    }
    *list = std::move(out);
}

Bindings bindings_of(const Shader& s) {
    Bindings out;
    if (auto psv = part(s.code, s.size, "PSV0"); !psv.empty()) out.known = psv_bindings(psv, &out);
    else if (auto rdef = part(s.code, s.size, "RDEF"); !rdef.empty()) out.known = rdef_bindings(rdef, &out);
    else out.known = decl_bindings(s, &out);
    if (auto sfi = part(s.code, s.size, "SFI0"); sfi.size() >= 8) {
        uint64_t flags = 0;
        memcpy(&flags, sfi.data(), 8);
        out.resource_heap = flags & 0x2000000;  // D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING
        out.sampler_heap = flags & 0x4000000;   // ..._SAMPLER_DESCRIPTOR_HEAP_INDEXING
    }
    normalize(&out.list);
    return out;
}

// Root signature 1.1 covering `b`: one table for CBV/SRV/UAV and one for
// samplers; an unbounded range gets a table of its own (it must come last).
Microsoft::WRL::ComPtr<ID3DBlob> synthesize(const Bindings& b, bool graphics) {
    std::vector<D3D12_DESCRIPTOR_RANGE1> views, samplers, unbounded;
    for (const Binding& x : b.list) {
        D3D12_DESCRIPTOR_RANGE1 r{};
        r.RangeType = x.type;
        r.NumDescriptors = x.upper == UINT32_MAX ? UINT_MAX : x.upper - x.lower + 1;
        r.BaseShaderRegister = x.lower;
        r.RegisterSpace = x.space;
        r.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_NONE;
        r.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        if (x.upper == UINT32_MAX) unbounded.push_back(r);
        else (x.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER ? samplers : views).push_back(r);
    }
    std::vector<D3D12_ROOT_PARAMETER1> params;
    auto table = [&](const D3D12_DESCRIPTOR_RANGE1* ranges, size_t n) {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable = {static_cast<UINT>(n), ranges};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params.push_back(p);
    };
    if (!views.empty()) table(views.data(), views.size());
    if (!samplers.empty()) table(samplers.data(), samplers.size());
    for (const auto& r : unbounded) table(&r, 1);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
    desc.Desc_1_1.pParameters = params.data();
    D3D12_ROOT_SIGNATURE_FLAGS flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    if (graphics) flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (b.resource_heap) flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    if (b.sampler_heap) flags |= D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    if (b.stream_output) flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
    desc.Desc_1_1.Flags = flags;
    Microsoft::WRL::ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &blob, &errors))) return nullptr;
    return blob;
}

Bindings merged(const Bindings& a, const Bindings& b) {
    Bindings out = a;
    out.list.insert(out.list.end(), b.list.begin(), b.list.end());
    normalize(&out.list);
    out.resource_heap |= b.resource_heap;
    out.stream_output |= b.stream_output;
    out.sampler_heap |= b.sampler_heap;
    out.known = a.known && b.known;
    return out;
}

uint64_t fnv(const void* p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

uint64_t key_of(const Bindings& b, bool graphics) {
    uint64_t h = fnv(&graphics, 1);
    const uint8_t heaps[3] = {b.resource_heap, b.sampler_heap, b.stream_output};
    h = fnv(heaps, 3, h);
    for (const Binding& x : b.list) h = fnv(&x, sizeof x, h);
    return h;
}

// The game's root signatures, most used first.
struct RootPool {
    struct Entry {
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        uint32_t uses = 0;
        bool local = false;  // D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE (ray tracing shader tables)
    };
    std::vector<Entry> list;
    std::mutex lock;
    std::unordered_map<uint64_t, int> remembered;  // bindings key -> list index that worked (-1: synthesized)
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D12RootSignature>> made;  // bindings key -> synthesized

    static constexpr size_t max_roots = 256;

    void collect(ID3D12Device* dev, const std::vector<Shader>& shaders, const std::vector<Shader>& serialized) {
        // Keyed by the RTS0 payload, created from the whole DXBC container
        // (CreateRootSignature takes a container: a shader's or a serialized one).
        std::unordered_map<uint64_t, std::pair<std::span<const uint8_t>, uint32_t>> seen;
        auto add = [&](const Shader& s) {
            const auto rts = part(s.code, s.size, "RTS0");
            if (rts.size() < 4) return;
            auto [it, fresh] = seen.try_emplace(fnv(rts.data(), rts.size()), std::span<const uint8_t>(s.code, s.size), 0);
            ++it->second.second;
        };
        for (const Shader& s : shaders) add(s);
        for (const Shader& s : serialized) add(s);
        std::vector<std::pair<std::span<const uint8_t>, uint32_t>> order;
        for (auto& [_, v] : seen) order.push_back(v);
        std::stable_sort(order.begin(), order.end(), [](auto& a, auto& b) { return a.second > b.second; });
        for (auto& [blob, uses] : order) {
            if (list.size() == max_roots) break;
            Entry e;
            if (SUCCEEDED(dev->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&e.root)))) {
                e.uses = uses;
                // RTS0 header: version, parameters, offset, samplers, offset, flags.
                const auto rts = part(blob.data(), blob.size(), "RTS0");
                uint32_t flags = 0;
                if (rts.size() >= 24) memcpy(&flags, rts.data() + 20, 4);
                e.local = flags & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE;
                list.push_back(std::move(e));
            }
        }
    }

    // Tries `create` with the remembered root signature for these bindings,
    // then every game root signature, then a synthesized one. E_INVALIDARG
    // (bindings not covered) is a cheap validation failure: try the next.
    template<class Create>
    HRESULT build(ID3D12Device* dev, const Bindings& b, bool graphics, Create&& create) {
        const uint64_t key = key_of(b, graphics);
        int first = -2;
        {
            std::lock_guard<std::mutex> g(lock);
            if (auto it = remembered.find(key); it != remembered.end()) first = it->second;
        }
        auto remember = [&](int index) {
            std::lock_guard<std::mutex> g(lock);
            remembered[key] = index;
        };
        HRESULT hr = E_INVALIDARG;
        if (first >= 0) {
            hr = create(list[first].root.Get());
            if (hr != E_INVALIDARG) return hr;  // built, or a driver failure another root would repeat
        }
        if (first != -1) {
            for (size_t i = 0; i < list.size(); ++i) {
                if (static_cast<int>(i) == first) continue;
                hr = create(list[i].root.Get());
                if (SUCCEEDED(hr)) {
                    remember(static_cast<int>(i));
                    return hr;
                }
                if (hr != E_INVALIDARG) return hr;
            }
        }
        if (!b.known) return hr;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
        {
            std::lock_guard<std::mutex> g(lock);
            if (auto it = made.find(key); it != made.end()) root = it->second;
        }
        if (!root) {
            auto blob = synthesize(b, graphics);
            if (!blob || FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                         IID_PPV_ARGS(&root))))
                return hr;
            std::lock_guard<std::mutex> g(lock);
            made.emplace(key, root);
        }
        hr = create(root.Get());
        if (SUCCEEDED(hr)) remember(-1);
        return hr;
    }
};

bool is_target(const SigElem& e) { return e.sv == 64; }  // D3D_NAME_TARGET

// DXIL runtime info (PSV0): the u32 at `offset` bytes into the stage's
// union; false when the part is missing or too short.
bool psv_field(const Shader& s, size_t offset, uint32_t* out) {
    const auto psv = part(s.code, s.size, "PSV0");
    if (psv.size() < 4) return false;
    uint32_t info = 0;
    memcpy(&info, psv.data(), 4);
    if (info < offset + 4 || psv.size() < 8 + offset) return false;
    memcpy(out, psv.data() + 4 + offset, 4);
    return true;
}

// DXBC: the first declaration with opcode `op`, its token's bits 11..16
// (the operand of dcl_inputprimitive, dcl_*_control_point_count and
// dcl_tessellator_domain); 0 when absent.
uint32_t dxbc_decl(const Shader& s, uint32_t op) {
    auto code = part(s.code, s.size, "SHEX");
    if (code.empty()) code = part(s.code, s.size, "SHDR");
    for (size_t at = 8; at + 4 <= code.size();) {
        uint32_t token = 0;
        memcpy(&token, code.data() + at, 4);
        uint32_t len = (token >> 24) & 0x7F;
        if ((token & 0x7FF) == op) return (token >> 11) & 0x3F;
        if ((token & 0x7FF) == 53 && at + 8 <= code.size()) memcpy(&len, code.data() + at + 4, 4);  // custom data
        if (!len) break;
        at += size_t{len} * 4;
    }
    return 0;
}

// A geometry shader's input primitive (D3D_PRIMITIVE: 1 point, 2 line,
// 3 triangle, 6 line and 7 triangle with adjacency) as a topology type;
// UNDEFINED when unknown or a patch (tessellation feeds it).
D3D12_PRIMITIVE_TOPOLOGY_TYPE gs_topology(const Shader& s) {
    uint32_t prim = 0;
    // DXIL: GSInfo starts with InputPrimitive; DXBC: dcl_inputprimitive (opcode 93).
    if (!psv_field(s, 0, &prim)) prim = dxbc_decl(s, 93);
    switch (prim) {
        case 1: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        case 2: case 6: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        case 3: case 7: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
    }
}

// What links a hull shader to a domain shader besides the signatures:
// tessellator domain (1 isoline, 2 tri, 3 quad) and control points (the hull
// shader's output count, the domain shader's input count). Zero when unknown.
struct Tess {
    uint32_t domain = 0, points = 0;
};

Tess tess_of(const Shader& s) {
    Tess t;
    const bool hull = s.stage == TESSERA_STAGE_HS;
    // DXIL HSInfo: input points, output points, domain; DSInfo: input points,
    // position present (a byte, padded), domain.
    if (psv_field(s, 8, &t.domain)) {
        psv_field(s, hull ? 4 : 0, &t.points);
    } else {
        t.domain = dxbc_decl(s, 149);           // dcl_tessellator_domain
        t.points = dxbc_decl(s, hull ? 148 : 147);  // dcl_output / dcl_input_control_point_count
    }
    return t;
}

// Mesh and amplification shaders (DXIL runtime info): payload size (MSInfo:
// after two u32s; ASInfo: first) and the mesh output topology (PSVRuntimeInfo1
// MS1, byte 27 of the runtime info: 1 lines, 2 triangles).
uint32_t payload_of(const Shader& s) {
    uint32_t size = 0;
    psv_field(s, s.stage == TESSERA_STAGE_MS ? 8 : 0, &size);
    return size;
}

// What a DXIL library's runtime data (RDAT) says about its ray tracing
// entry points: export names by kind, the largest payload and hit attributes,
// and whether the library declares its own subobjects (configs, root
// signatures, hit groups in HLSL).
struct Library {
    // Export names with the attribute bytes they read (0 for intersection shaders).
    std::vector<std::pair<std::wstring, uint32_t>> closest, any, intersection;
    uint32_t payload = 0, attributes = 0;
    bool entries = false, subobjects = false;
};

bool library_of(const Shader& s, Library* out) {
    const auto rdat = part(s.code, s.size, "RDAT");
    auto u32 = [&](size_t at, uint32_t* v) {
        if (at + 4 > rdat.size()) return false;
        memcpy(v, rdat.data() + at, 4);
        return true;
    };
    uint32_t version = 0, count = 0;
    if (!u32(0, &version) || !u32(4, &count) || version != 0x10 || count > 64) return false;
    std::span<const uint8_t> strings, functions;
    uint32_t stride = 0, records = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t at = 0, type = 0, size = 0;
        if (!u32(8 + 4ull * i, &at) || !u32(at, &type) || !u32(at + 4ull, &size) || at + 8ull + size > rdat.size())
            return false;
        const auto data = rdat.subspan(at + 8, size);
        if (type == 1) strings = data;  // string buffer
        if ((type == 4 || type == 6) && size >= 8) {  // function and subobject tables: count, stride, records
            uint32_t n = 0;
            memcpy(&n, data.data(), 4);
            if (type == 6) out->subobjects = n != 0;
            if (type == 4) {
                records = n;
                memcpy(&stride, data.data() + 4, 4);
                functions = data.subspan(8);
            }
        }
    }
    // RuntimeDataFunctionInfo: Name, UnmangledName, Resources, FunctionDependencies,
    // ShaderKind, PayloadSizeInBytes, AttributeSizeInBytes, ...
    if (stride < 28 || static_cast<uint64_t>(records) * stride > functions.size()) return records == 0;
    for (uint32_t r = 0; r < records; ++r) {
        uint32_t f[7];
        memcpy(f, functions.data() + static_cast<size_t>(r) * stride, sizeof f);
        const uint32_t kind = f[4];
        if (kind < 7 || kind > 12) continue;  // ray generation, intersection, any hit, closest hit, miss, callable
        out->entries = true;
        if (kind >= 8 && kind <= 11) out->payload = std::max(out->payload, kind == 8 ? 0u : f[5]);
        if (kind >= 8 && kind <= 10) out->attributes = std::max(out->attributes, f[6]);
        if (kind < 8 || kind > 10) continue;
        if (f[1] >= strings.size()) return false;
        const char* name = reinterpret_cast<const char*>(strings.data() + f[1]);
        const size_t len = strnlen(name, strings.size() - f[1]);
        if (!len || len == strings.size() - f[1]) return false;
        std::wstring wide(name, name + len);
        (kind == 8 ? out->intersection : kind == 9 ? out->any : out->closest).emplace_back(std::move(wide), f[6]);
    }
    return true;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE mesh_topology(const Shader& s) {
    const auto psv = part(s.code, s.size, "PSV0");
    uint32_t info = 0;
    if (psv.size() >= 4) memcpy(&info, psv.data(), 4);
    return info >= 28 && psv.size() >= 32 && psv[4 + 27] == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE
                                                                 : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
}

// A pipeline state stream subobject (pointer-aligned, as the runtime walks them).
template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, class V>
struct alignas(void*) Sub {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
    V value{};
};

struct MeshStream {
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> as;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> dsv;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> mask;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
};

// Render target formats from what the pixel shader writes: RGBA8 for float
// targets (the commonest colour format), 32-bit integer formats by width.
void targets(const std::vector<SigElem>& outputs, D3D12_GRAPHICS_PIPELINE_STATE_DESC* d) {
    for (const SigElem& e : outputs) {
        if (!is_target(e) || e.reg >= 8) continue;
        const int n = std::max(1, components(e.mask));
        d->RTVFormats[e.reg] = e.type == 3 ? DXGI_FORMAT_R8G8B8A8_UNORM : format(e.type, n);
        d->NumRenderTargets = std::max<UINT>(d->NumRenderTargets, e.reg + 1);
    }
}

struct Job {
    enum Kind : uint8_t { pair, vertex, geometry, tessellation, mesh, compute, library, skip } kind;
    uint32_t shader;           // index of the shader this job settles
    int32_t partner = -1;      // pair, geometry, tessellation: vertex shader index; -2: generated feeder
    int32_t hull = -1;         // tessellation: hull shader index; mesh: amplification shader index
    int32_t pixel = -1;        // tessellation, mesh: a pixel shader the last stage feeds; -1 depth only
};

struct Builder {
    ID3D12Device* dev;
    Microsoft::WRL::ComPtr<ID3D12Device2> dev2;  // set when the device runs mesh shaders
    Microsoft::WRL::ComPtr<ID3D12Device5> dev5;  // set when the device runs ray tracing
    std::mutex rt_lock;
    std::pair<ID3D12RootSignature*, ID3D12RootSignature*> rt_roots{};  // global, local the last collection took
    const std::vector<Shader>& shaders;
    RootPool roots;
    std::vector<std::vector<SigElem>> inputs, outputs, patches;  // patches: patch constants (HS out, DS in)
    std::vector<Bindings> binds;
    std::unordered_map<std::string, Microsoft::WRL::ComPtr<ID3DBlob>> feeders;  // PS input key -> DXBC VS

    Builder(ID3D12Device* d, const std::vector<Shader>& s) : dev(d), shaders(s) {}

    bool dxil(uint32_t i) const { return shaders[i].flags & TESSERA_SHADER_DXIL; }
    bool positions(uint32_t i) const {
        for (const SigElem& e : outputs[i]) if (e.sv == 1) return true;
        return false;
    }

    static std::string input_key(const std::vector<SigElem>& in) {
        std::string k;
        char line[96];
        for (const SigElem& e : in) {
            snprintf(line, sizeof line, "%s/%u/%u/%u/%u/%u;", e.name.c_str(), e.index, e.sv, e.type, e.reg, e.mask & 0xF);
            k += line;
        }
        return k;
    }

    // A DXBC 5.1 vertex shader writing what this DXBC pixel shader reads
    // (DXIL pipelines cannot mix in DXBC stages, and no DXIL compiler ships with Windows).
    ID3DBlob* feeder(const std::vector<SigElem>& in) {
        const std::string key = input_key(in);
        if (auto it = feeders.find(key); it != feeders.end()) return it->second.Get();
        std::string body = "struct O {\n", sets;
        bool has_pos = false;
        for (size_t i = 0; i < in.size(); ++i) {
            const SigElem& e = in[i];
            if (system_generated(e.sv)) continue;
            const int n = components(e.mask);
            if (!n) continue;
            const bool pos = e.sv == 1;
            has_pos |= pos;
            char line[160];
            snprintf(line, sizeof line, "  %s%s v%zu : %s%u;\n", pos ? "float" : hlsl_type(e.type),
                     pos ? "4" : n > 1 ? std::to_string(n).c_str() : "", i, e.name.c_str(), e.index);
            body += line;
            snprintf(line, sizeof line, "  o.v%zu = 0;\n", i);
            sets += line;
        }
        if (!has_pos) {
            body += "  float4 pos_ : SV_Position;\n";
            sets += "  o.pos_ = 0;\n";
        }
        const std::string src = body + "};\nO main() {\n  O o;\n" + sets + "  return o;\n}\n";
        Microsoft::WRL::ComPtr<ID3DBlob> blob;
        if (FAILED(D3DCompile(src.data(), src.size(), "feeder", nullptr, nullptr, "main", "vs_5_1", 0, 0, &blob,
                              nullptr)))
            blob = nullptr;
        else {
            std::vector<SigElem> out;
            const auto* b = static_cast<const uint8_t*>(blob->GetBufferPointer());
            if (!signature(b, blob->GetBufferSize(), "OSGN", "OSG1", &out) || !Warm::links(out, in)) blob = nullptr;
        }
        return feeders.emplace(key, blob).first->second.Get();
    }

    // A vertex shader of the same kind whose outputs link to `inputs[i]`
    // (`vertex`: the candidates); -2: a generated DXBC one; -1: none.
    // One bit per (name, index, register, type) of a signature element: a
    // vertex shader can feed a pixel shader only if its bits cover the inputs' bits.
    static uint64_t element_bit(const SigElem& e) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (const char c : e.name) h = (h ^ static_cast<uint8_t>(tolower(static_cast<unsigned char>(c)))) * 0x100000001b3ull;
        for (const uint32_t x : {e.index, e.reg, e.type}) h = (h ^ x) * 0x100000001b3ull;
        return 1ull << (h % 64);
    }

    // The vertex shaders of a list with distinct outputs, in list order (the
    // first of each), with their element bits: the pairing search walks these
    // (Fortnite: 9.5 s -> 0.5 s for 41k vertex and 97k pixel shaders).
    struct VsGroup {
        uint32_t shader;
        uint64_t bits;
    };
    std::unordered_map<const std::vector<uint32_t>*, std::vector<VsGroup>> vs_groups;

    const std::vector<VsGroup>& groups_of(const std::vector<uint32_t>& vertex) {
        auto [it, fresh] = vs_groups.try_emplace(&vertex);
        if (!fresh) return it->second;
        std::unordered_set<std::string> seen;
        for (const uint32_t v : vertex) {
            if (!seen.insert(std::string(dxil(v) ? "L" : "B") + input_key(outputs[v])).second) continue;
            uint64_t bits = 0;
            for (const SigElem& e : outputs[v]) bits |= element_bit(e);
            it->second.push_back({v, bits});
        }
        return it->second;
    }

    int32_t partner(uint32_t i, const std::vector<uint32_t>& vertex,
                    std::unordered_map<std::string, int32_t>& memo) {
        const std::string key = std::string(dxil(i) ? "L" : "B") + input_key(inputs[i]);
        if (auto it = memo.find(key); it != memo.end()) return it->second;
        uint64_t need = 0;
        for (const SigElem& e : inputs[i])
            if (!system_generated(e.sv) && (e.mask & 0xF)) need |= element_bit(e);
        int32_t found = -1;
        for (const VsGroup& g : groups_of(vertex))
            if ((g.bits & need) == need && dxil(g.shader) == dxil(i) && Warm::links(outputs[g.shader], inputs[i])) {
                found = static_cast<int32_t>(g.shader);
                break;
            }
        if (found < 0 && !dxil(i) && feeder(inputs[i])) found = -2;
        return memo.emplace(key, found).first->second;
    }

    // Reflection, then the job list: pixel shaders first (each pairs with a
    // linking vertex shader, which it then settles too), then geometry
    // shaders (the same with any vertex shader), then domain shaders (with
    // a linking hull shader and its vertex shader), then vertex shaders,
    // compute last. Signature keys keep the pairing search linear
    // in distinct pixel shader inputs, not pixel x vertex shaders.
    std::vector<Job> plan(const std::vector<Shader>& serialized) {
        const size_t n = shaders.size();
        inputs.resize(n);
        outputs.resize(n);
        patches.resize(n);
        binds.resize(n);
        for (size_t i = 0; i < n; ++i) {
            const Shader& s = shaders[i];
            signature(s.code, s.size, "ISGN", "ISG1", &inputs[i]);
            signature(s.code, s.size, "OSGN", "OSG1", &outputs[i]);
            // Patch constants (hull, domain); a mesh shader's primitive outputs.
            if (s.stage == TESSERA_STAGE_HS || s.stage == TESSERA_STAGE_DS || s.stage == TESSERA_STAGE_MS)
                signature(s.code, s.size, "PCSG", "PSG1", &patches[i]);
            binds[i] = bindings_of(s);
        }
        roots.collect(dev, shaders, serialized);
        std::vector<uint32_t> vertex;
        for (uint32_t i = 0; i < n; ++i)
            if (shaders[i].stage == TESSERA_STAGE_VS && positions(i)) vertex.push_back(i);
        std::unordered_map<std::string, int32_t> partner_for, gs_partner_for;
        std::vector<Job> jobs;
        for (uint32_t i = 0; i < n; ++i) {
            if (shaders[i].stage != TESSERA_STAGE_PS) continue;
            const int32_t p = partner(i, vertex, partner_for);
            jobs.push_back({p == -1 ? Job::skip : Job::pair, i, p});
        }
        // A geometry shader's inputs need no position: any vertex shader may feed it.
        std::vector<uint32_t> any_vertex;
        for (uint32_t i = 0; i < n; ++i)
            if (shaders[i].stage == TESSERA_STAGE_VS) any_vertex.push_back(i);
        for (uint32_t i = 0; i < n; ++i) {
            if (shaders[i].stage != TESSERA_STAGE_GS && shaders[i].stage != TESSERA_STAGE_GS_SO) continue;
            const int32_t p = gs_topology(shaders[i]) == D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED
                                  ? -1 : partner(i, any_vertex, gs_partner_for);
            jobs.push_back({p == -1 ? Job::skip : Job::geometry, i, p});
        }
        // The first pixel shader of the same kind a last geometry stage feeds,
        // memoised by those outputs.
        std::vector<uint32_t> pixel;
        for (uint32_t i = 0; i < n; ++i)
            if (shaders[i].stage == TESSERA_STAGE_PS) pixel.push_back(i);
        std::unordered_map<std::string, int32_t> pixel_for;
        auto pixel_fed = [&](uint32_t i, const std::vector<SigElem>& out) {
            const std::string key = std::string(dxil(i) ? "L" : "B") + input_key(out);
            if (auto it = pixel_for.find(key); it != pixel_for.end()) return it->second;
            int32_t found = -1;
            for (uint32_t p : pixel)
                if (dxil(p) == dxil(i) && Warm::links(out, inputs[p])) {
                    found = static_cast<int32_t>(p);
                    break;
                }
            return pixel_for.emplace(key, found).first->second;
        };
        // A domain shader that writes the position: the first hull shader of
        // its kind that links (same domain and control points, control point
        // and patch constant outputs covering its inputs) and has a vertex shader.
        std::vector<std::pair<uint32_t, Tess>> hulls;
        for (uint32_t i = 0; i < n; ++i)
            if (shaders[i].stage == TESSERA_STAGE_HS) hulls.push_back({i, tess_of(shaders[i])});
        for (uint32_t i = 0; i < n; ++i) {
            if (shaders[i].stage != TESSERA_STAGE_DS) continue;
            const Tess t = tess_of(shaders[i]);
            Job job{Job::skip, i};
            if (t.domain && t.points && positions(i)) {
                for (const auto& [h, ht] : hulls) {
                    if (dxil(h) != dxil(i) || ht.domain != t.domain || ht.points != t.points ||
                        !Warm::links(outputs[h], inputs[i]) || !Warm::links(patches[h], patches[i]))
                        continue;
                    const int32_t p = partner(h, any_vertex, gs_partner_for);
                    if (p == -1) continue;
                    job = {Job::tessellation, i, p, static_cast<int32_t>(h), pixel_fed(i, outputs[i])};
                    break;
                }
            }
            jobs.push_back(job);
        }
        // Mesh shaders: alone when they read no payload, else with the first
        // amplification shader writing one of that size.
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
        if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof options7)) &&
            options7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED)
            dev->QueryInterface(IID_PPV_ARGS(&dev2));
        for (uint32_t i = 0; i < n; ++i) {
            if (shaders[i].stage != TESSERA_STAGE_MS) continue;
            Job job{Job::skip, i};
            if (dev2 && dxil(i)) {
                const uint32_t payload = payload_of(shaders[i]);
                job.kind = Job::mesh;
                if (payload) {
                    job.kind = Job::skip;
                    for (uint32_t a = 0; a < n; ++a)
                        if (shaders[a].stage == TESSERA_STAGE_AS && payload_of(shaders[a]) == payload) {
                            job = {Job::mesh, i, -1, static_cast<int32_t>(a)};
                            break;
                        }
                }
            }
            if (job.kind == Job::mesh) {
                std::vector<SigElem> out = outputs[i];
                out.insert(out.end(), patches[i].begin(), patches[i].end());
                job.pixel = pixel_fed(i, out);
            }
            jobs.push_back(job);
        }
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
        if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof options5)) &&
            options5.RaytracingTier != D3D12_RAYTRACING_TIER_NOT_SUPPORTED)
            dev->QueryInterface(IID_PPV_ARGS(&dev5));
        for (uint32_t v = 0; v < n; ++v) {
            const uint16_t stage = shaders[v].stage;
            if (stage == TESSERA_STAGE_VS) {
                // Built alone only if no pair settled it first (pairs are queued
                // earlier). Without SV_Position it feeds tessellation or a geometry shader.
                jobs.push_back({positions(v) ? Job::vertex : Job::skip, v});
            } else if (stage == TESSERA_STAGE_CS) {
                jobs.push_back({Job::compute, v});
            } else if (stage == TESSERA_STAGE_LIB) {
                jobs.push_back({dev5 ? Job::library : Job::skip, v});
            } else if (stage == TESSERA_STAGE_HS || stage == TESSERA_STAGE_AS) {
                jobs.push_back({Job::skip, v});  // unless a domain or mesh shader's job built it
            } else if (stage != TESSERA_STAGE_PS && stage != TESSERA_STAGE_GS && stage != TESSERA_STAGE_GS_SO &&
                       stage != TESSERA_STAGE_DS && stage != TESSERA_STAGE_MS) {
                jobs.push_back({Job::skip, v});  // libraries
            }
        }
        vs_groups.clear();  // keyed by this function's lists
        return jobs;
    }

    HRESULT graphics(int32_t vs_index, const D3D12_SHADER_BYTECODE& vs, const std::vector<SigElem>& vs_in,
                     const Shader* ps, const Shader* gs = nullptr, const Shader* hs = nullptr,
                     const Shader* ds = nullptr) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.VS = vs;
        if (ps) d.PS = {ps->code, ps->size};
        if (gs) d.GS = {gs->code, gs->size};
        if (hs) d.HS = {hs->code, hs->size};
        if (ds) d.DS = {ds->code, ds->size};
        D3D12_INPUT_ELEMENT_DESC elements[32];
        UINT count = 0;
        for (const SigElem& x : vs_in) {
            if (x.sv != 0 || count == 32 || !components(x.mask)) continue;
            elements[count++] = {x.name.c_str(), x.index, format(x.type, components(x.mask)), 0,
                                 D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
        }
        d.InputLayout = {elements, count};
        // The runtime's defaults (CD3DX12): enums are validated even when the stage is off.
        const D3D12_RENDER_TARGET_BLEND_DESC blend{FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
            D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
        for (auto& target : d.BlendState.RenderTarget) target = blend;
        const D3D12_DEPTH_STENCILOP_DESC stencil{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                                 D3D12_COMPARISON_FUNC_ALWAYS};
        d.DepthStencilState.StencilReadMask = d.DepthStencilState.StencilWriteMask = 0xFF;
        d.DepthStencilState.FrontFace = d.DepthStencilState.BackFace = stencil;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;  // reversed Z, as most current engines
        d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        d.PrimitiveTopologyType = hs ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                                : gs ? gs_topology(*gs) : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.SampleDesc.Count = 1;
        // A geometry shader marked for stream output, or one without a
        // position (nothing to rasterize), writes every output of stream 0 to
        // one buffer, as most games declare it; no rasterized stream.
        D3D12_SO_DECLARATION_ENTRY so[D3D12_SO_STREAM_COUNT * D3D12_SO_OUTPUT_COMPONENT_COUNT];
        UINT so_stride = 0;
        // Without outputs (a geometry shader writing only UAVs) it is built depth only.
        bool stream = gs && (gs->stage == TESSERA_STAGE_GS_SO || !positions(static_cast<uint32_t>(gs - shaders.data())));
        if (stream) {
            UINT count = 0;
            for (const SigElem& e : outputs[gs - shaders.data()]) {
                const int c = components(e.mask);
                if (!c || e.stream != 0 || count == std::size(so)) continue;
                so[count++] = {0, e.name.c_str(), e.index, 0, static_cast<BYTE>(c), 0};
                so_stride += static_cast<UINT>(c) * sizeof(uint32_t);
            }
            stream = count != 0;
            if (stream) {
                d.StreamOutput = {so, count, &so_stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
                ps = nullptr;
            }
        }
        if (ps) {
            const auto& out = outputs[ps - shaders.data()];
            targets(out, &d);
        }
        bool own = !part(static_cast<const uint8_t*>(vs.pShaderBytecode), vs.BytecodeLength, "RTS0").empty();
        for (const Shader* s : {ps, gs, hs, ds}) own = own || (s && !part(s->code, s->size, "RTS0").empty());
        auto create = [&](ID3D12RootSignature* root) {
            d.pRootSignature = root;
            Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
            return dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
        };
        // An embedded root signature is the game's exact one.
        if (own) {
            const HRESULT hr = create(nullptr);
            if (hr != E_INVALIDARG) return hr;
        }
        Bindings b = vs_index >= 0 ? binds[vs_index] : Bindings{{}, false, false, true};
        if (ps) b = merged(b, binds[ps - shaders.data()]);
        for (const Shader* s : {gs, hs, ds})
            if (s) b = merged(b, binds[s - shaders.data()]);
        b.stream_output = stream;
        return roots.build(dev, b, true, create);
    }

    // With the pixel shader it feeds (its render targets) or depth only, with
    // graphics()'s rasterizer and depth state.
    HRESULT mesh(const Shader& ms, const Shader* as, const Shader* ps) {
        MeshStream d;
        d.ms.value = {ms.code, ms.size};
        if (as) d.as.value = {as->code, as->size};
        if (ps) {
            d.ps.value = {ps->code, ps->size};
            D3D12_GRAPHICS_PIPELINE_STATE_DESC g{};
            targets(outputs[ps - shaders.data()], &g);
            d.targets.value.NumRenderTargets = g.NumRenderTargets;
            for (UINT i = 0; i < 8; ++i) d.targets.value.RTFormats[i] = g.RTVFormats[i];
        }
        d.raster.value.FillMode = D3D12_FILL_MODE_SOLID;
        d.raster.value.CullMode = D3D12_CULL_MODE_BACK;
        d.raster.value.DepthClipEnable = TRUE;
        const D3D12_DEPTH_STENCILOP_DESC stencil{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                                 D3D12_COMPARISON_FUNC_ALWAYS};
        auto& ds = d.depth.value;
        ds.DepthEnable = TRUE;
        ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        ds.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        ds.StencilReadMask = ds.StencilWriteMask = 0xFF;
        ds.FrontFace = ds.BackFace = stencil;
        d.dsv.value = DXGI_FORMAT_D32_FLOAT;
        d.mask.value = UINT_MAX;
        d.topology.value = mesh_topology(ms);
        auto create = [&](ID3D12RootSignature* root) {
            d.root.value = root;
            const D3D12_PIPELINE_STATE_STREAM_DESC stream{sizeof d, &d};
            Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
            return dev2->CreatePipelineState(&stream, IID_PPV_ARGS(&pso));
        };
        if (!part(ms.code, ms.size, "RTS0").empty() || (as && !part(as->code, as->size, "RTS0").empty()) ||
            (ps && !part(ps->code, ps->size, "RTS0").empty())) {
            const HRESULT hr = create(nullptr);
            if (hr != E_INVALIDARG) return hr;
        }
        Bindings b = binds[&ms - shaders.data()];
        if (as) b = merged(b, binds[as - shaders.data()]);
        if (ps) b = merged(b, binds[ps - shaders.data()]);
        return roots.build(dev, b, true, create);
    }

    // A DXIL library as a complete collection, so the driver compiles its
    // ray tracing shaders now (an incomplete one would wait for the game's
    // pipeline): a hit group per hit shader, the shader and pipeline configs
    // its runtime data allows, and the game's root signatures until one is
    // accepted (global, then global with a local one). A library declaring
    // its own subobjects is tried alone first.
    HRESULT library(const Shader& s) {
        Library lib;
        if (!library_of(s, &lib) || !lib.entries) return E_INVALIDARG;
        D3D12_DXIL_LIBRARY_DESC code{{s.code, s.size}, 0, nullptr};
        std::vector<D3D12_HIT_GROUP_DESC> groups;
        std::vector<std::wstring> names;
        names.reserve(lib.closest.size() + lib.any.size() + lib.intersection.size());
        // Hit shaders reading the built-in triangle attributes (8 bytes) go in a
        // triangle group; others in a procedural group with the first
        // intersection shader (none: left out); intersection shaders alone.
        const wchar_t* first_intersection = lib.intersection.empty() ? nullptr : lib.intersection[0].first.c_str();
        auto group = [&](const std::pair<std::wstring, uint32_t>& shader, int kind) {
            const bool procedural = kind == 2 || shader.second != 8;
            if (procedural && !first_intersection) return;
            names.push_back(L"tessera_hit_" + std::to_wstring(names.size()));
            D3D12_HIT_GROUP_DESC g{names.back().c_str(), procedural ? D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE
                                                                    : D3D12_HIT_GROUP_TYPE_TRIANGLES};
            (kind == 0 ? g.ClosestHitShaderImport : kind == 1 ? g.AnyHitShaderImport : g.IntersectionShaderImport) =
                shader.first.c_str();
            if (procedural) g.IntersectionShaderImport = first_intersection;
            groups.push_back(g);
        };
        for (const auto& x : lib.closest) group(x, 0);
        for (const auto& x : lib.any) group(x, 1);
        for (const auto& x : lib.intersection) group(x, 2);
        const D3D12_RAYTRACING_SHADER_CONFIG config{std::max(lib.payload, 4u),
            std::clamp(lib.attributes, 8u, static_cast<uint32_t>(D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES))};
        const D3D12_RAYTRACING_PIPELINE_CONFIG depth{1};
        auto create = [&](bool configs, ID3D12RootSignature* global, ID3D12RootSignature* local) {
            std::vector<D3D12_STATE_SUBOBJECT> sub;
            sub.push_back({D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &code});
            for (const auto& g : groups) sub.push_back({D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &g});
            const D3D12_GLOBAL_ROOT_SIGNATURE g{global};
            const D3D12_LOCAL_ROOT_SIGNATURE l{local};
            if (configs) {
                sub.push_back({D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &config});
                sub.push_back({D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &depth});
            }
            if (global) sub.push_back({D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &g});
            if (local) sub.push_back({D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE, &l});
            const D3D12_STATE_OBJECT_DESC d{D3D12_STATE_OBJECT_TYPE_COLLECTION, static_cast<UINT>(sub.size()), sub.data()};
            Microsoft::WRL::ComPtr<ID3D12StateObject> state;
            return dev5->CreateStateObject(&d, IID_PPV_ARGS(&state));
        };
        HRESULT hr = E_INVALIDARG;
        if (lib.subobjects && (hr = create(false, nullptr, nullptr)) != E_INVALIDARG) return hr;
        // The root signatures the last library was accepted with, first.
        std::pair<ID3D12RootSignature*, ID3D12RootSignature*> last;
        {
            std::lock_guard<std::mutex> g(rt_lock);
            last = rt_roots;
        }
        auto accepted = [&](ID3D12RootSignature* g, ID3D12RootSignature* l) {
            if (FAILED(hr)) return;
            std::lock_guard<std::mutex> lock(rt_lock);
            rt_roots = {g, l};
        };
        if ((last.first || last.second) && (hr = create(true, last.first, last.second)) != E_INVALIDARG) return hr;
        if ((hr = create(true, nullptr, nullptr)) != E_INVALIDARG) return hr;
        // Bounded: the most used root signatures of each kind.
        constexpr size_t most = 16;
        std::vector<ID3D12RootSignature*> globals{nullptr}, locals;
        for (const auto& e : roots.list) {
            auto& to = e.local ? locals : globals;
            if (to.size() < most + (e.local ? 0 : 1)) to.push_back(e.root.Get());
        }
        for (size_t i = 1; i < globals.size(); ++i)
            if ((hr = create(true, globals[i], nullptr)) != E_INVALIDARG) return accepted(globals[i], nullptr), hr;
        for (ID3D12RootSignature* l : locals)
            for (ID3D12RootSignature* g : globals)
                if ((hr = create(true, g, l)) != E_INVALIDARG) return accepted(g, l), hr;
        return hr;
    }

    // *with_pixel: the job built its pixel shader too (not depth only).
    HRESULT run(const Job& job, bool* with_pixel) {
        *with_pixel = false;
        const Shader& s = shaders[job.shader];
        switch (job.kind) {
            case Job::pair: {
                if (job.partner >= 0) {
                    const Shader& v = shaders[job.partner];
                    return graphics(job.partner, {v.code, v.size}, inputs[job.partner], &s);
                }
                ID3DBlob* vs = feeders.find(input_key(inputs[job.shader]))->second.Get();
                return graphics(-1, {vs->GetBufferPointer(), vs->GetBufferSize()}, {}, &s);
            }
            case Job::geometry: {
                if (job.partner >= 0) {
                    const Shader& v = shaders[job.partner];
                    return graphics(job.partner, {v.code, v.size}, inputs[job.partner], nullptr, &s);
                }
                ID3DBlob* vs = feeders.find(input_key(inputs[job.shader]))->second.Get();
                return graphics(-1, {vs->GetBufferPointer(), vs->GetBufferSize()}, {}, nullptr, &s);
            }
            case Job::tessellation: {
                const Shader* hs = &shaders[job.hull];
                const Shader* ps = job.pixel >= 0 ? &shaders[job.pixel] : nullptr;
                // A pixel shader the domain shader links to by signature can
                // still be refused with it (root signatures, interpolation):
                // the domain shader is then built depth only.
                auto build = [&](const Shader* pixel) {
                    if (job.partner >= 0) {
                        const Shader& v = shaders[job.partner];
                        return graphics(job.partner, {v.code, v.size}, inputs[job.partner], pixel, nullptr, hs, &s);
                    }
                    ID3DBlob* vs = feeders.find(input_key(inputs[job.hull]))->second.Get();
                    return graphics(-1, {vs->GetBufferPointer(), vs->GetBufferSize()}, {}, pixel, nullptr, hs, &s);
                };
                const HRESULT hr = build(ps);
                *with_pixel = ps && SUCCEEDED(hr);
                return hr == E_INVALIDARG && ps ? build(nullptr) : hr;
            }
            case Job::mesh: {
                const Shader* as = job.hull >= 0 ? &shaders[job.hull] : nullptr;
                const HRESULT hr = mesh(s, as, job.pixel >= 0 ? &shaders[job.pixel] : nullptr);
                *with_pixel = job.pixel >= 0 && SUCCEEDED(hr);
                return hr == E_INVALIDARG && job.pixel >= 0 ? mesh(s, as, nullptr) : hr;
            }
            case Job::vertex:
                return graphics(job.shader, {s.code, s.size}, inputs[job.shader], nullptr);
            case Job::compute: {
                D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
                d.CS = {s.code, s.size};
                auto create = [&](ID3D12RootSignature* root) {
                    d.pRootSignature = root;
                    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso;
                    return dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
                };
                if (!part(s.code, s.size, "RTS0").empty()) {
                    const HRESULT hr = create(nullptr);
                    if (hr != E_INVALIDARG) return hr;
                }
                return roots.build(dev, binds[job.shader], false, create);
            }
            case Job::library:
                return library(s);
            default:
                return S_FALSE;
        }
    }
};

}  // namespace d3d12_build

// Builds every stored shader into a D3D12 pipeline on `threads` threads,
// logging per shader like the D3D11 warm-up. Exit codes as run().
int build_d3d12(WarmD3d12& w, const std::wstring& base, const std::vector<Shader>& shaders, bool retry,
                bool progress, const wchar_t* log_extension, unsigned threads) {
    using namespace d3d12_build;
    std::vector<uint8_t> rs_store, rs_index;
    std::vector<Shader> serialized;
    if (read_file(base + L".rs.tshd", &rs_store) && read_file(base + L".rs.tshi", &rs_index))
        serialized = load_store(rs_store, rs_index);
    Log log;
    if (!open_log(base + log_extension, nullptr, log_extension, w.driver(), " d3d12", retry, {}, &log)) {
        fprintf(stderr, "cannot write the warm-up log\n");
        return 1;
    }
    const ULONGLONG t0 = GetTickCount64();
    Builder builder(w.dev.Get(), shaders);
    std::vector<Job> jobs = builder.plan(serialized);
    // Settled shaders are left out. A pair goes with its pixel shader: if that
    // failed (or crashed the driver), the vertex shader gets its own job.
    std::erase_if(jobs, [&](const Job& j) { return log.done.count(shaders[j.shader].hash) != 0; });
    std::mutex log_lock;
    std::atomic<size_t> next{0}, processed{0};
    std::atomic<bool> removed{false};
    std::atomic<uint32_t> now_ok{0}, now_failed{0}, now_skipped{0};
    size_t settled = 0;
    for (const Shader& s : shaders) settled += log.done.count(s.hash);
    ULONGLONG last_progress = 0;
    auto report = [&](bool force) {
        const ULONGLONG now = GetTickCount64();
        if (!progress || (!force && now - last_progress < 200)) return;
        printf("tessera-progress %zu %zu\n", std::min(settled + processed.load(), shaders.size()), shaders.size());
        fflush(stdout);
        last_progress = now;
    };
    report(true);
    auto settle = [&](uint64_t hash, const char* word) {
        if (!log.done.insert(hash).second) return;
        log.line(word, hash);
        ++processed;
        ++*(word[0] == 'f' ? &now_failed : word[0] == 's' ? &now_skipped : &now_ok);
    };
    auto worker = [&] {
        while (!removed) {
            const size_t i = next++;
            if (i >= jobs.size()) return;
            const Job& job = jobs[i];
            const uint64_t hash = shaders[job.shader].hash;
            // Skips settle after the join: a vertex or hull shader skipped alone
            // may still be built (and settled "ok") by another shader's job.
            if (job.kind == Job::skip) continue;
            {
                std::lock_guard<std::mutex> g(log_lock);
                if (log.done.count(hash)) continue;
                log.line("try", hash);
            }
            bool with_pixel = false;
            const HRESULT hr = builder.run(job, &with_pixel);
            if (w.removed()) {
                removed = true;
                return;
            }
            std::lock_guard<std::mutex> g(log_lock);
            if (FAILED(hr))
                fprintf(stderr, "D3D12 pipeline %016llx stage %u: 0x%08lx\n", static_cast<unsigned long long>(hash),
                        static_cast<unsigned>(shaders[job.shader].stage), static_cast<unsigned long>(hr));
            settle(hash, SUCCEEDED(hr) ? "ok" : "fail");
            if (SUCCEEDED(hr) && job.partner >= 0) settle(shaders[job.partner].hash, "ok");
            if (SUCCEEDED(hr) && job.hull >= 0) settle(shaders[job.hull].hash, "ok");
            if (with_pixel) settle(shaders[job.pixel].hash, "ok");
            report(false);
        }
    };
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < threads; ++t) pool.emplace_back(worker);
    worker();
    for (auto& t : pool) t.join();
    if (!removed) {
        std::lock_guard<std::mutex> g(log_lock);
        for (const Job& job : jobs)
            if (job.kind == Job::skip) settle(shaders[job.shader].hash, "skip");
    }
    if (removed) {
        fprintf(stderr, "device removed; relaunch to continue\n");
        fclose(log.f);
        return 2;
    }
    report(true);
    fclose(log.f);
    printf("stored %zu, compiled now %u, failed now %u, skipped now %u, total ok %u failed %u, %u threads, %llu ms\n",
           shaders.size(), now_ok.load(), now_failed.load(), now_skipped.load(), log.ok + now_ok.load(),
           log.failed + now_failed.load(), threads, GetTickCount64() - t0);
    return 0;
}
