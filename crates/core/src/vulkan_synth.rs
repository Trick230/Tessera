// SPDX-License-Identifier: GPL-3.0-or-later
//! Vulkan compute pipelines from scanned SPIR-V, without a recording: the
//! descriptor set and push constant layout comes from the module itself
//! (SPIR-V reflection), encoded as compute packets of a mixed Vulkan
//! recording (`src/vulkan_telemetry/compute_recipe.h`) for the existing
//! offline replay. A game whose layout differs (dynamic buffers, larger
//! arrays, specialization constants) compiles another pipeline; the layer's
//! cache-hit count in **Play and verify cache** shows how many match.

use std::collections::BTreeMap;

const MAGIC: u32 = 0x0723_0203;
const COMPUTE_PACKET: u32 = 0;
const STAGE_COMPUTE: u32 = 0x20;
/// Descriptors given to a runtime-sized array (`uniform texture2D t[]`).
const RUNTIME_ARRAY_COUNT: u32 = 1024;
const PARTIALLY_BOUND: u32 = 0x4;
// compute_recipe.h limits.
const SET_LIMIT: u32 = 32;
const BINDING_LIMIT: usize = 4096;
const ENTRY_LIMIT: usize = 256;
const WORD_LIMIT: usize = 4 * 1024 * 1024;

// VkDescriptorType
const SAMPLER: u32 = 0;
const COMBINED_IMAGE_SAMPLER: u32 = 1;
const SAMPLED_IMAGE: u32 = 2;
const STORAGE_IMAGE: u32 = 3;
const UNIFORM_TEXEL_BUFFER: u32 = 4;
const STORAGE_TEXEL_BUFFER: u32 = 5;
const UNIFORM_BUFFER: u32 = 6;
const STORAGE_BUFFER: u32 = 7;
const INPUT_ATTACHMENT: u32 = 10;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Binding {
    pub set: u32,
    pub binding: u32,
    pub kind: u32,
    pub count: u32,
    pub runtime: bool,
}

#[derive(Debug, PartialEq, Eq)]
pub struct Compute {
    pub entry: String,
    pub bindings: Vec<Binding>,
    pub push_constants: u32,
}

#[derive(Clone)]
enum Type {
    Scalar(u32),               // bytes
    Vector(u32, u32),          // component type, count
    Matrix(u32, u32),          // column type, columns
    Array(u32, u32),           // element type, length constant id
    RuntimeArray(u32),
    Struct(Vec<u32>),
    Image { dim: u32, sampled: u32 },
    Sampler,
    SampledImage,
    Pointer(u32),              // pointee
}

/// Little-endian words of a module (the scan keeps either byte order).
pub fn words(bytes: &[u8]) -> Option<Vec<u32>> {
    if bytes.len() < 20 || bytes.len() % 4 != 0 { return None; }
    let first = u32::from_le_bytes(bytes[..4].try_into().unwrap());
    let read: fn([u8; 4]) -> u32 = if first == MAGIC {
        u32::from_le_bytes
    } else if first == MAGIC.swap_bytes() {
        u32::from_be_bytes
    } else {
        return None;
    };
    Some(bytes.chunks_exact(4).map(|c| read(c.try_into().unwrap())).collect())
}

fn string(operands: &[u32]) -> Option<String> {
    let mut bytes = Vec::new();
    for w in operands {
        for b in w.to_le_bytes() {
            if b == 0 { return String::from_utf8(bytes).ok(); }
            bytes.push(b);
        }
    }
    None
}

/// The compute entry points of a module and what each binds. Every resource
/// variable of the module counts (before SPIR-V 1.4 entry points do not list
/// them); a module with an unsupported resource (acceleration structures,
/// inline uniform blocks) gives nothing.
pub fn reflect(code: &[u32]) -> Vec<Compute> {
    if code.len() < 5 || code[0] != MAGIC { return Vec::new(); }
    let mut entries = Vec::new();
    let mut types: BTreeMap<u32, Type> = BTreeMap::new();
    let mut constants: BTreeMap<u32, u32> = BTreeMap::new();
    let mut variables = Vec::new(); // (pointer type, id, storage class)
    let mut set = BTreeMap::new();
    let mut binding = BTreeMap::new();
    let mut block = BTreeMap::new(); // struct id -> true: Block, false: BufferBlock
    let mut offsets: BTreeMap<(u32, u32), u32> = BTreeMap::new();
    let mut array_stride = BTreeMap::new();
    let mut matrix_stride: BTreeMap<(u32, u32), u32> = BTreeMap::new();
    let mut unsupported = false;
    let mut at = 5;
    while at < code.len() {
        let op = code[at] & 0xffff;
        let count = (code[at] >> 16) as usize;
        if count == 0 || at + count > code.len() { return Vec::new(); }
        let o = &code[at + 1..at + count];
        match (op, o.len()) {
            (15, 3..) if o[0] == 5 => { // OpEntryPoint GLCompute
                if let Some(name) = string(&o[2..]) { entries.push(name); }
            }
            (71, 3..) => match o[1] { // OpDecorate
                34 => { set.insert(o[0], o[2]); }
                33 => { binding.insert(o[0], o[2]); }
                6 => { array_stride.insert(o[0], o[2]); }
                _ => {}
            },
            (71, 2) if o[1] == 2 || o[1] == 3 => { block.insert(o[0], o[1] == 2); }
            (72, 4..) if o[2] == 35 => { offsets.insert((o[0], o[1]), o[3]); } // OpMemberDecorate Offset
            (72, 4..) if o[2] == 7 => { matrix_stride.insert((o[0], o[1]), o[3]); } // MatrixStride
            (21, 3) | (22, 2..) => { types.insert(o[0], Type::Scalar(o[1] / 8)); } // OpTypeInt, OpTypeFloat
            (20, 1) => { types.insert(o[0], Type::Scalar(4)); } // OpTypeBool (not in blocks)
            (23, 3) => { types.insert(o[0], Type::Vector(o[1], o[2])); }
            (24, 3) => { types.insert(o[0], Type::Matrix(o[1], o[2])); }
            (25, 8..) => { types.insert(o[0], Type::Image { dim: o[2], sampled: o[6] }); }
            (26, 1) => { types.insert(o[0], Type::Sampler); }
            (27, 2) => { types.insert(o[0], Type::SampledImage); }
            (28, 3) => { types.insert(o[0], Type::Array(o[1], o[2])); }
            (29, 2) => { types.insert(o[0], Type::RuntimeArray(o[1])); }
            (30, 1..) => { types.insert(o[0], Type::Struct(o[1..].to_vec())); }
            (32, 3) => { types.insert(o[0], Type::Pointer(o[2])); }
            (5341, _) | (4472, _) => unsupported = true, // acceleration structure, ray query types
            (43, 3..) => { constants.insert(o[1], o[2]); } // OpConstant (low word)
            (50, 3..) => { constants.insert(o[1], o[2]); } // OpSpecConstant: its default
            (59, 3..) => variables.push((o[0], o[1], o[2])),
            (54, _) => break, // OpFunction: no global declarations after it
            _ => {}
        }
        at += count;
    }
    if entries.is_empty() || unsupported { return Vec::new(); }

    let size = |id: u32| type_size(id, &types, &constants, &offsets, &array_stride, &matrix_stride, 0);
    let mut bindings = Vec::new();
    let mut push_constants = 0;
    for &(pointer, id, class) in &variables {
        let Some(Type::Pointer(mut pointee)) = types.get(&pointer).cloned() else { continue };
        if class == 9 { // PushConstant
            push_constants = push_constants.max(size(pointee).unwrap_or(0).next_multiple_of(4));
            continue;
        }
        if !matches!(class, 0 | 2 | 12) { continue; } // UniformConstant, Uniform, StorageBuffer
        let (Some(&s), Some(&b)) = (set.get(&id), binding.get(&id)) else { continue };
        let (mut count, mut runtime) = (1u32, false);
        loop {
            match types.get(&pointee) {
                Some(&Type::Array(element, length)) => {
                    count = count.saturating_mul(constants.get(&length).copied().unwrap_or(1).max(1));
                    pointee = element;
                }
                Some(&Type::RuntimeArray(element)) => {
                    runtime = true;
                    pointee = element;
                }
                _ => break,
            }
        }
        if runtime { count = RUNTIME_ARRAY_COUNT; }
        let kind = match (types.get(&pointee), class) {
            (Some(Type::Struct(_)), 12) => STORAGE_BUFFER,
            (Some(Type::Struct(_)), 2) => if block.get(&pointee) == Some(&false) { STORAGE_BUFFER } else { UNIFORM_BUFFER },
            (Some(Type::Sampler), _) => SAMPLER,
            (Some(Type::SampledImage), _) => COMBINED_IMAGE_SAMPLER,
            (Some(&Type::Image { dim: 5, sampled }), _) => if sampled == 2 { STORAGE_TEXEL_BUFFER } else { UNIFORM_TEXEL_BUFFER },
            (Some(&Type::Image { dim: 6, .. }), _) => INPUT_ATTACHMENT,
            (Some(&Type::Image { sampled, .. }), _) => if sampled == 2 { STORAGE_IMAGE } else { SAMPLED_IMAGE },
            _ => return Vec::new(),
        };
        bindings.push(Binding { set: s, binding: b, kind, count, runtime });
    }
    bindings.sort_unstable_by_key(|b| (b.set, b.binding));
    // Two variables on one binding (aliasing) must agree; otherwise no layout fits both.
    for pair in bindings.windows(2) {
        if (pair[0].set, pair[0].binding) == (pair[1].set, pair[1].binding) && pair[0] != pair[1] { return Vec::new(); }
    }
    bindings.dedup();
    if bindings.len() > BINDING_LIMIT || bindings.last().is_some_and(|b| b.set >= SET_LIMIT) { return Vec::new(); }
    entries.into_iter()
        .filter(|name| !name.is_empty() && name.len() <= ENTRY_LIMIT)
        .map(|entry| Compute { entry, bindings: bindings.clone(), push_constants })
        .collect()
}

fn type_size(
    id: u32, types: &BTreeMap<u32, Type>, constants: &BTreeMap<u32, u32>, offsets: &BTreeMap<(u32, u32), u32>,
    array_stride: &BTreeMap<u32, u32>, matrix_stride: &BTreeMap<(u32, u32), u32>, depth: u32,
) -> Option<u32> {
    if depth > 16 { return None; }
    let size = |id| type_size(id, types, constants, offsets, array_stride, matrix_stride, depth + 1);
    Some(match types.get(&id)? {
        &Type::Scalar(bytes) => bytes,
        &Type::Vector(component, n) => size(component)? * n,
        &Type::Matrix(column, n) => size(column)? * n,
        &Type::Array(element, length) => {
            let n = *constants.get(&length)?;
            let stride = match array_stride.get(&id) {
                Some(&stride) => stride,
                None => size(element)?,
            };
            stride.checked_mul(n)?
        }
        Type::Struct(members) => {
            let mut end = 0u32;
            for (i, &member) in members.iter().enumerate() {
                let offset = offsets.get(&(id, i as u32)).copied().unwrap_or(end);
                let member_size = match (types.get(&member), matrix_stride.get(&(id, i as u32))) {
                    (Some(&Type::Matrix(_, n)), Some(&stride)) => stride * n,
                    _ => size(member)?,
                };
                end = end.max(offset.checked_add(member_size)?);
            }
            end
        }
        _ => return None,
    })
}

fn put(out: &mut Vec<u8>, values: &[u32]) {
    out.extend_from_slice(&(values.len() as u32).to_le_bytes());
    for v in values { out.extend_from_slice(&v.to_le_bytes()); }
}

fn put_value(out: &mut Vec<u8>, values: &[u32]) {
    out.extend_from_slice(&1u32.to_le_bytes());
    for v in values { out.extend_from_slice(&v.to_le_bytes()); }
}

/// A compute packet (kind, then the recipe as `encode` in compute_recipe.h writes it).
pub fn packet(code: &[u32], compute: &Compute) -> Vec<u8> {
    let mut out = COMPUTE_PACKET.to_le_bytes().to_vec();
    put(&mut out, code);
    out.extend_from_slice(&(compute.entry.len() as u32).to_le_bytes());
    out.extend_from_slice(compute.entry.as_bytes());
    // Every set up to the highest used one; unused sets stay empty.
    let sets = compute.bindings.last().map_or(0, |b| b.set + 1);
    put_value(&mut out, &[sets]);
    for set in 0..sets {
        let bindings: Vec<_> = compute.bindings.iter().filter(|b| b.set == set).collect();
        put_value(&mut out, &[0]); // set flags
        put_value(&mut out, &[bindings.len() as u32]);
        for b in bindings {
            put_value(&mut out, &[b.binding, b.kind, b.count, STAGE_COMPUTE]);
            put_value(&mut out, &[if b.runtime { PARTIALLY_BOUND } else { 0 }]);
            put(&mut out, &[]); // immutable samplers
        }
    }
    // One VkPushConstantRange {stages, offset, size}, or none.
    if compute.push_constants > 0 {
        put_value(&mut out, &[STAGE_COMPUTE, 0, compute.push_constants]);
    } else {
        put(&mut out, &[]);
    }
    put(&mut out, &[]); // specialization entries
    put(&mut out, &[]); // specialization data
    out
}

/// Compute packets for one scanned module (empty when it has no usable compute entry point).
pub fn packets(module: &[u8]) -> Vec<Vec<u8>> {
    let Some(code) = words(module).filter(|code| code.len() <= WORD_LIMIT) else { return Vec::new() };
    reflect(&code).iter().map(|compute| packet(&code, compute)).collect()
}

/// The SPIR-V words of a recorded compute packet (kind, then the recipe), to
/// skip modules a recording already holds.
pub fn recorded_code(packet: &[u8]) -> Option<&[u8]> {
    let kind = u32::from_le_bytes(packet.get(..4)?.try_into().ok()?);
    let count = u32::from_le_bytes(packet.get(4..8)?.try_into().ok()?) as usize;
    (kind == COMPUTE_PACKET).then(|| packet.get(8..8 + count.checked_mul(4)?)).flatten()
}

#[cfg(test)]
mod tests {
    use super::*;

    /// GLSL: layout(local_size_x = 8) in;
    ///   layout(set = 0, binding = 1) buffer B { uint v[]; } b;
    ///   layout(set = 1, binding = 0) uniform U { vec4 a; mat4 m; } u;
    ///   layout(set = 1, binding = 2) uniform sampler2D tex[4];
    ///   layout(push_constant) uniform P { uint x; vec2 y; } p;
    fn module() -> Vec<u32> {
        let mut c = vec![MAGIC, 0x0001_0300, 0, 40, 0];
        let mut op = |code: u32, operands: &[u32]| {
            c.push(((operands.len() as u32 + 1) << 16) | code);
            c.extend_from_slice(operands);
        };
        op(17, &[1]); // OpCapability Shader
        op(14, &[0, 1]); // OpMemoryModel
        op(15, &[5, 30, 0x6e69_616d, 0]); // OpEntryPoint GLCompute %30 "main"
        op(71, &[10, 3]); // %10 BufferBlock
        op(71, &[20, 34, 0]); // b set 0
        op(71, &[20, 33, 1]); // b binding 1
        op(71, &[11, 2]); // %11 Block
        op(72, &[11, 0, 35, 0]);
        op(72, &[11, 1, 35, 16]);
        op(72, &[11, 1, 7, 16]); // MatrixStride 16
        op(71, &[21, 34, 1]);
        op(71, &[21, 33, 0]);
        op(71, &[22, 34, 1]);
        op(71, &[22, 33, 2]);
        op(71, &[12, 2]);
        op(72, &[12, 0, 35, 0]);
        op(72, &[12, 1, 35, 8]);
        op(21, &[1, 32, 0]); // uint
        op(22, &[2, 32]); // float
        op(23, &[3, 2, 4]); // vec4
        op(24, &[4, 3, 4]); // mat4
        op(23, &[5, 2, 2]); // vec2
        op(29, &[6, 1]); // uint[]
        op(30, &[10, 6]); // struct B
        op(30, &[11, 3, 4]); // struct U
        op(30, &[12, 1, 5]); // struct P
        op(25, &[13, 2, 1, 0, 0, 0, 1, 0]); // image 2D sampled
        op(27, &[14, 13]); // sampled image
        op(43, &[1, 15, 4]); // const 4
        op(28, &[16, 14, 15]); // sampler2D[4]
        op(32, &[17, 2, 10]); // ptr Uniform B
        op(32, &[18, 2, 11]);
        op(32, &[19, 0, 16]); // ptr UniformConstant sampler2D[4]
        op(32, &[23, 9, 12]); // ptr PushConstant P
        op(59, &[17, 20, 2]);
        op(59, &[18, 21, 2]);
        op(59, &[19, 22, 0]);
        op(59, &[23, 24, 9]);
        op(19, &[25]); // void
        op(33, &[26, 25]);
        op(54, &[25, 30, 0, 26]); // OpFunction
        op(248, &[31]);
        op(253, &[]);
        op(56, &[]);
        c
    }

    #[test]
    fn reflects_bindings_and_push_constants() {
        let got = reflect(&module());
        assert_eq!(got, vec![Compute {
            entry: "main".into(),
            bindings: vec![
                Binding { set: 0, binding: 1, kind: STORAGE_BUFFER, count: 1, runtime: false },
                Binding { set: 1, binding: 0, kind: UNIFORM_BUFFER, count: 1, runtime: false },
                Binding { set: 1, binding: 2, kind: COMBINED_IMAGE_SAMPLER, count: 4, runtime: false },
            ],
            push_constants: 16,
        }]);
    }

    #[test]
    fn encodes_the_replay_recipe() {
        let code = module();
        let compute = &reflect(&code)[0];
        let p = packet(&code, compute);
        let word = |i: usize| u32::from_le_bytes(p[i..i + 4].try_into().unwrap());
        assert_eq!(word(0), COMPUTE_PACKET);
        assert_eq!(word(4) as usize, code.len());
        assert_eq!(recorded_code(&p).unwrap().len(), code.len() * 4);
        let mut at = 8 + code.len() * 4;
        assert_eq!((word(at), &p[at + 4..at + 8]), (4, &b"main"[..]));
        at += 8;
        assert_eq!((word(at), word(at + 4)), (1, 2)); // two sets
        at += 8;
        // Set 0: flags, one binding {1, storage buffer, 1, compute}, flags, no samplers.
        assert_eq!([word(at + 4), word(at + 12)], [0, 1]);
        at += 16;
        assert_eq!([word(at + 4), word(at + 8), word(at + 12), word(at + 16)], [1, STORAGE_BUFFER, 1, STAGE_COMPUTE]);
        at += 20 + 8 + 4;
        // Set 1: two bindings.
        assert_eq!(word(at + 12), 2);
        at += 16 + 2 * (20 + 8 + 4);
        assert_eq!([word(at), word(at + 4), word(at + 8), word(at + 12)], [1, STAGE_COMPUTE, 0, 16]);
        at += 16;
        assert_eq!([word(at), word(at + 4)], [0, 0]);
        assert_eq!(at + 8, p.len());
    }

    #[test]
    fn big_endian_modules_and_non_compute_give_words_or_nothing() {
        let code = module();
        let big: Vec<u8> = code.iter().flat_map(|w| w.to_be_bytes()).collect();
        assert_eq!(words(&big).unwrap(), code);
        assert_eq!(packets(&big).len(), 1);
        let mut vertex = code.clone();
        let entry = vertex.iter().position(|&w| w == (5 << 16 | 15)).unwrap();
        vertex[entry + 1] = 0; // Vertex
        assert!(reflect(&vertex).is_empty());
    }
}
