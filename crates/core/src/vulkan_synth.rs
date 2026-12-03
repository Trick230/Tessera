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
/// A graphics pipeline made from scanned modules (graphics_recipe.h `synth_packet`).
const SYNTH_PACKET: u32 = 3; // 2 is the device state packet
const STAGE_VERTEX: u32 = 0x1;
const STAGE_FRAGMENT: u32 = 0x10;
const STAGE_COMPUTE: u32 = 0x20;
/// Distinct fragment interfaces paired per scan (pairing cost bound).
const PAIR_LIMIT: usize = 1 << 16;
/// Descriptors given to a runtime-sized array (`uniform texture2D t[]`).
const RUNTIME_ARRAY_COUNT: u32 = 1024;
const PARTIALLY_BOUND: u32 = 0x4;
// compute_recipe.h limits.
const SET_LIMIT: u32 = 32;
const BINDING_LIMIT: usize = 4096;
const ENTRY_LIMIT: usize = 256;
pub const WORD_LIMIT: usize = 4 * 1024 * 1024;
pub const PACKET_LIMIT: usize = 32 * 1024 * 1024;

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

/// A user-defined input or output of an entry point: its location and
/// scalar kind (0 float, 1 signed, 2 unsigned integer), width in bytes and
/// component count. Arrays and matrices take one slot per location.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct Slot {
    pub location: u32,
    pub kind: u32,
    pub width: u32,
    pub count: u32,
}

#[derive(Debug)]
pub struct Entry {
    /// SPIR-V execution model: 0 vertex, 4 fragment, 5 compute.
    pub model: u32,
    pub name: String,
    pub inputs: Vec<Slot>,
    pub outputs: Vec<Slot>,
    /// An input or output this reflection cannot describe (a 64-bit or
    /// 16-bit vertex attribute, a struct, a component decoration).
    pub opaque: bool,
}

#[derive(Debug)]
pub struct Module {
    pub entries: Vec<Entry>,
    pub bindings: Vec<Binding>,
    pub push_constants: u32,
}

/// The compute entry points of a module and what each binds. Every resource
/// variable of the module counts (before SPIR-V 1.4 entry points do not list
/// them); a module with an unsupported resource (acceleration structures,
/// inline uniform blocks) gives nothing.
pub fn reflect(code: &[u32]) -> Vec<Compute> {
    let Some(module) = reflect_module(code) else { return Vec::new() };
    module.entries.into_iter()
        .filter(|e| e.model == 5 && !e.name.is_empty() && e.name.len() <= ENTRY_LIMIT)
        .map(|e| Compute { entry: e.name, bindings: module.bindings.clone(), push_constants: module.push_constants })
        .collect()
}

/// Entry points (vertex, fragment, compute) with their interfaces, and what
/// the module binds; None for an unusable module.
pub fn reflect_module(code: &[u32]) -> Option<Module> {
    if code.len() < 5 || code[0] != MAGIC { return None; }
    let mut entries: Vec<(u32, String, Vec<u32>)> = Vec::new();
    let mut scalars: BTreeMap<u32, (u32, u32)> = BTreeMap::new(); // id -> (kind, width)
    let mut location = BTreeMap::new();
    let mut builtin = std::collections::BTreeSet::new();
    let mut component = std::collections::BTreeSet::new();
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
        if count == 0 || at + count > code.len() { return None; }
        let o = &code[at + 1..at + count];
        match (op, o.len()) {
            (15, 3..) if matches!(o[0], 0 | 4 | 5) => { // OpEntryPoint Vertex, Fragment, GLCompute
                if let Some(name) = string(&o[2..]) {
                    // The interface ids follow the name's words (nul-terminated, padded).
                    let words = name.len() / 4 + 1;
                    entries.push((o[0], name, o.get(2 + words..).unwrap_or(&[]).to_vec()));
                }
            }
            (71, 3..) => match o[1] { // OpDecorate
                34 => { set.insert(o[0], o[2]); }
                33 => { binding.insert(o[0], o[2]); }
                30 => { location.insert(o[0], o[2]); }
                11 => { builtin.insert(o[0]); }
                31 => { component.insert(o[0]); }
                6 => { array_stride.insert(o[0], o[2]); }
                _ => {}
            },
            (71, 2) if o[1] == 2 || o[1] == 3 => { block.insert(o[0], o[1] == 2); }
            (72, 4..) if o[2] == 11 => { builtin.insert(o[0]); } // a block of built-ins (gl_PerVertex)
            (72, 4..) if o[2] == 35 => { offsets.insert((o[0], o[1]), o[3]); } // OpMemberDecorate Offset
            (72, 4..) if o[2] == 7 => { matrix_stride.insert((o[0], o[1]), o[3]); } // MatrixStride
            (21, 3) | (22, 2..) => { // OpTypeInt, OpTypeFloat
                types.insert(o[0], Type::Scalar(o[1] / 8));
                scalars.insert(o[0], (if op == 22 { 0 } else if o[2] != 0 { 1 } else { 2 }, o[1] / 8));
            }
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
    if entries.is_empty() || unsupported { return None; }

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
            _ => return None,
        };
        bindings.push(Binding { set: s, binding: b, kind, count, runtime });
    }
    bindings.sort_unstable_by_key(|b| (b.set, b.binding));
    // Two variables on one binding (aliasing) must agree; otherwise no layout fits both.
    for pair in bindings.windows(2) {
        if (pair[0].set, pair[0].binding) == (pair[1].set, pair[1].binding) && pair[0] != pair[1] { return None; }
    }
    bindings.dedup();
    if bindings.len() > BINDING_LIMIT || bindings.last().is_some_and(|b| b.set >= SET_LIMIT) { return None; }

    // Each entry's user inputs and outputs (built-ins left out).
    let slots = |pointee: u32, at: u32, out: &mut Vec<Slot>| -> bool {
        let (mut ty, mut n) = (pointee, 1u32);
        loop {
            match types.get(&ty) {
                Some(&Type::Array(element, length)) => {
                    n = n.saturating_mul(*constants.get(&length).unwrap_or(&0));
                    ty = element;
                }
                Some(&Type::Matrix(column, columns)) => {
                    n = n.saturating_mul(columns);
                    ty = column;
                }
                _ => break,
            }
        }
        let (scalar, count) = match types.get(&ty) {
            Some(&Type::Vector(component, count)) => (component, count),
            Some(Type::Scalar(_)) => (ty, 1),
            _ => return false,
        };
        let Some(&(kind, width)) = scalars.get(&scalar) else { return false };
        if n == 0 || n > 32 { return false; }
        // A 64-bit vector of three or four takes two locations.
        let per = if width == 8 && count > 2 { 2 } else { 1 };
        for i in 0..n { out.push(Slot { location: at + i * per, kind, width, count }); }
        true
    };
    let entries = entries.into_iter().filter(|(_, name, _)| !name.is_empty() && name.len() <= ENTRY_LIMIT)
        .map(|(model, name, interface)| {
            let (mut inputs, mut outputs, mut opaque) = (Vec::new(), Vec::new(), false);
            for &(pointer, id, class) in &variables {
                if !matches!(class, 1 | 3) || !interface.contains(&id) || builtin.contains(&id) { continue; }
                let Some(&Type::Pointer(pointee)) = types.get(&pointer) else { continue };
                if let Some(Type::Struct(members)) = types.get(&pointee) {
                    // gl_PerVertex and other built-in blocks.
                    if members.is_empty() || builtin.contains(&pointee) { continue; }
                    opaque = true;
                    continue;
                }
                let Some(&at) = location.get(&id) else { opaque = true; continue };
                if component.contains(&id) { opaque = true; }
                let list = if class == 1 { &mut inputs } else { &mut outputs };
                if !slots(pointee, at, list) { opaque = true; }
            }
            inputs.sort_unstable();
            outputs.sort_unstable();
            Entry { model, name, inputs, outputs, opaque }
        })
        .collect();
    Some(Module { entries, bindings, push_constants })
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

// VkFormat of a vertex attribute (32-bit scalars and vectors only).
fn attribute_format(slot: &Slot) -> Option<u32> {
    if slot.width != 4 || !(1..=4).contains(&slot.count) { return None; }
    // R32_UINT 98, R32_SINT 99, R32_SFLOAT 100; each component adds 3.
    let base = match slot.kind { 0 => 100, 1 => 99, _ => 98 };
    Some(base + 3 * (slot.count - 1))
}

// VkFormat of a colour attachment a fragment output writes: RGBA8 for float
// outputs (the commonest colour format), 32-bit integer formats by width.
fn target_format(slot: &Slot) -> u32 {
    match (slot.kind, slot.count) {
        (0, _) => 37, // R8G8B8A8_UNORM
        (1, 1) => 99,
        (1, 2) => 102,
        (1, _) => 108,
        (_, 1) => 98,
        (_, 2) => 101,
        _ => 107,
    }
}

/// True when the vertex outputs feed every fragment input: same location
/// and scalar type, at least as many components.
fn links(outputs: &[Slot], inputs: &[Slot]) -> bool {
    inputs.iter().all(|i| outputs.iter().any(|o| o.location == i.location && o.kind == i.kind
        && o.width == i.width && o.count >= i.count))
}

/// merge_bindings within compute_recipe.h's limit of bindings per set.
fn merged(a: &[(Binding, u32)], b: &[(Binding, u32)]) -> Option<Vec<(Binding, u32)>> {
    let out = merge_bindings(a, b)?;
    let mut per_set = std::collections::HashMap::<u32, usize>::new();
    for (binding, _) in &out { *per_set.entry(binding.set).or_default() += 1; }
    per_set.values().all(|&n| n <= BINDING_LIMIT).then_some(out)
}

/// The bindings of two stages in one layout: a binding both use must agree.
fn merge_bindings(a: &[(Binding, u32)], b: &[(Binding, u32)]) -> Option<Vec<(Binding, u32)>> {
    let mut out: Vec<(Binding, u32)> = a.to_vec();
    for &(binding, stages) in b {
        match out.iter_mut().find(|(x, _)| (x.set, x.binding) == (binding.set, binding.binding)) {
            Some((x, s)) if *x == binding => *s |= stages,
            Some(_) => return None,
            None => out.push((binding, stages)),
        }
    }
    out.sort_unstable_by_key(|(b, _)| (b.set, b.binding));
    Some(out)
}

fn op(out: &mut Vec<u32>, code: u32, operands: &[u32]) {
    out.push(((operands.len() as u32 + 1) << 16) | code);
    out.extend_from_slice(operands);
}

/// A vertex shader writing zero to each of `inputs` and to the position: the
/// feeder of a fragment shader no scanned vertex shader feeds.
pub fn feeder(inputs: &[Slot]) -> Option<Vec<u32>> {
    if inputs.iter().any(|s| s.width != 4 || !(1..=4).contains(&s.count)) { return None; }
    let mut next = 1u32;
    let mut id = || { next += 1; next - 1 };
    let (void, function, main, label) = (id(), id(), id(), id());
    let scalars = [id(), id(), id()]; // float, int, uint
    let mut decl = Vec::new();
    op(&mut decl, 19, &[void]);
    op(&mut decl, 33, &[function, void]);
    op(&mut decl, 22, &[scalars[0], 32]);
    op(&mut decl, 21, &[scalars[1], 32, 1]);
    op(&mut decl, 21, &[scalars[2], 32, 0]);
    // (kind, count) -> (output pointer type, null value)
    let mut types: Vec<((u32, u32), (u32, u32))> = Vec::new();
    let mut variables = Vec::new(); // (variable, null value, location; None: the position)
    let mut wanted = vec![(None, 0u32, 4u32)];
    let mut seen = std::collections::BTreeSet::new();
    for slot in inputs {
        if seen.insert(slot.location) { wanted.push((Some(slot.location), slot.kind, slot.count)); }
    }
    for (location, kind, count) in wanted {
        let (ptr, null) = match types.iter().find(|t| t.0 == (kind, count)) {
            Some(&(_, value)) => value,
            None => {
                let scalar = scalars[kind.min(2) as usize];
                let ty = if count == 1 { scalar } else {
                    let v = id();
                    op(&mut decl, 23, &[v, scalar, count]);
                    v
                };
                let (ptr, null) = (id(), id());
                op(&mut decl, 32, &[ptr, 3, ty]); // OpTypePointer Output
                op(&mut decl, 46, &[ty, null]); // OpConstantNull
                types.push(((kind, count), (ptr, null)));
                (ptr, null)
            }
        };
        let v = id();
        op(&mut decl, 59, &[ptr, v, 3]); // OpVariable Output
        variables.push((v, null, location));
    }
    let bound = id();
    let mut code = vec![MAGIC, 0x0001_0000, 0, bound, 0];
    op(&mut code, 17, &[1]); // OpCapability Shader
    op(&mut code, 14, &[0, 1]); // OpMemoryModel Logical GLSL450
    let mut entry = vec![0, main, 0x6e69_616d, 0]; // Vertex %main "main"
    entry.extend(variables.iter().map(|v| v.0));
    op(&mut code, 15, &entry);
    for &(v, _, location) in &variables {
        match location {
            Some(at) => op(&mut code, 71, &[v, 30, at]), // Location
            None => op(&mut code, 71, &[v, 11, 0]), // BuiltIn Position
        }
    }
    code.extend_from_slice(&decl);
    op(&mut code, 54, &[void, main, 0, function]);
    op(&mut code, 248, &[label]);
    for &(v, null, _) in &variables { op(&mut code, 62, &[v, null]); } // OpStore
    op(&mut code, 253, &[]);
    op(&mut code, 56, &[]);
    Some(code)
}

/// A graphics packet: vertex module and entry, fragment module and entry
/// (none: depth only), the layout as compute packets write it with stage
/// flags, vertex attributes (location, format) and colour formats by
/// location (0: none).
fn graphics_packet(vertex: (&[u32], &str), fragment: Option<(&[u32], &str)>, bindings: &[(Binding, u32)],
                   push: (u32, u32), attributes: &[(u32, u32)], targets: &[u32]) -> Vec<u8> {
    let mut out = SYNTH_PACKET.to_le_bytes().to_vec();
    let name = |out: &mut Vec<u8>, s: &str| {
        out.extend_from_slice(&(s.len() as u32).to_le_bytes());
        out.extend_from_slice(s.as_bytes());
    };
    put(&mut out, vertex.0);
    name(&mut out, vertex.1);
    put(&mut out, fragment.map_or(&[][..], |f| f.0));
    name(&mut out, fragment.map_or("", |f| f.1));
    let sets = bindings.last().map_or(0, |(b, _)| b.set + 1);
    put_value(&mut out, &[sets]);
    for set in 0..sets {
        let in_set: Vec<_> = bindings.iter().filter(|(b, _)| b.set == set).collect();
        put_value(&mut out, &[0]);
        put_value(&mut out, &[in_set.len() as u32]);
        for (b, stages) in in_set {
            put_value(&mut out, &[b.binding, b.kind, b.count, *stages]);
            put_value(&mut out, &[if b.runtime { PARTIALLY_BOUND } else { 0 }]);
            put(&mut out, &[]);
        }
    }
    if push.0 > 0 { put_value(&mut out, &[push.1, 0, push.0]); } else { put(&mut out, &[]); }
    // Counted in attributes (location, format), not words.
    out.extend_from_slice(&(attributes.len() as u32).to_le_bytes());
    for &(location, format) in attributes { out.extend(location.to_le_bytes().into_iter().chain(format.to_le_bytes())); }
    put(&mut out, targets);
    out
}

struct Stage {
    module: usize,
    entry: usize,
}

/// Graphics pipelines from scanned modules, without a recording: each
/// fragment shader with a vertex shader whose outputs feed its inputs (a
/// generated one otherwise), each vertex shader no pair used alone (depth
/// only). State is fixed: triangle lists, back-face culling, reversed-Z
/// 32-bit depth, RGBA8 targets for float outputs, dynamic viewport and
/// scissor. Packets go to `emit` one at a time; it returns false to stop.
/// Fragment shaders reading input attachments are left out (the replay's
/// subpass has none).
pub fn graphics_packets(modules: &[Vec<u32>], mut emit: impl FnMut(Vec<u8>) -> bool) {
    let reflected: Vec<Option<Module>> = modules.iter().map(|code| reflect_module(code)).collect();
    let stages = |model: u32| -> Vec<Stage> {
        reflected.iter().enumerate().filter_map(|(m, r)| r.as_ref().map(|r| (m, r)))
            .flat_map(|(m, r)| r.entries.iter().enumerate()
                .filter(move |(_, e)| e.model == model && !e.opaque)
                .map(move |(e, _)| Stage { module: m, entry: e }))
            .collect()
    };
    let entry = |s: &Stage| &reflected[s.module].as_ref().unwrap().entries[s.entry];
    let module_of = |s: &Stage| reflected[s.module].as_ref().unwrap();
    // Input attachments are fragment-only: a vertex stage never reads them.
    let with = |s: &Stage, flag: u32| -> Vec<(Binding, u32)> {
        module_of(s).bindings.iter().filter(|b| flag != STAGE_VERTEX || b.kind != INPUT_ATTACHMENT)
            .map(|&b| (b, flag)).collect()
    };
    // decode_synth limits: at most 32 attributes, locations below 32.
    let vertices: Vec<Stage> = stages(0).into_iter()
        .filter(|v| {
            let inputs = &entry(v).inputs;
            inputs.len() <= 32 && inputs.iter().all(|slot| slot.location < 32 && attribute_format(slot).is_some())
        })
        .collect();
    let fragments: Vec<Stage> = stages(4).into_iter()
        .filter(|f| module_of(f).bindings.iter().all(|b| b.kind != INPUT_ATTACHMENT))
        .collect();
    let mut used = vec![false; vertices.len()];
    let mut memo: std::collections::HashMap<Vec<Slot>, Option<usize>> = std::collections::HashMap::new();
    let mut feeders: std::collections::HashMap<Vec<Slot>, Option<Vec<u32>>> = std::collections::HashMap::new();
    let attributes = |v: &Entry| -> Vec<(u32, u32)> {
        v.inputs.iter().filter_map(|s| attribute_format(s).map(|f| (s.location, f))).collect()
    };
    for f in &fragments {
        let fe = entry(f);
        let targets = {
            let mut t = Vec::new();
            for slot in &fe.outputs {
                if slot.location >= 8 { continue; }
                if t.len() <= slot.location as usize { t.resize(slot.location as usize + 1, 0); }
                t[slot.location as usize] = target_format(slot);
            }
            t
        };
        let fm = module_of(f);
        let fragment = Some((&modules[f.module][..], fe.name.as_str()));
        if memo.len() >= PAIR_LIMIT && !memo.contains_key(&fe.inputs) { continue; }
        let found = *memo.entry(fe.inputs.clone()).or_insert_with(|| vertices.iter().position(|v| {
            links(&entry(v).outputs, &fe.inputs) && merged(&with(v, STAGE_VERTEX), &with(f, STAGE_FRAGMENT)).is_some()
        }));
        if let Some(found) = found.filter(|&i| {
            merged(&with(&vertices[i], STAGE_VERTEX), &with(f, STAGE_FRAGMENT)).is_some()
        }) {
            let v = &vertices[found];
            used[found] = true;
            let ve = entry(v);
            let vm = module_of(v);
            let bindings = merged(&with(v, STAGE_VERTEX), &with(f, STAGE_FRAGMENT)).unwrap();
            let push = vm.push_constants.max(fm.push_constants);
            let stages = (if vm.push_constants > 0 { STAGE_VERTEX } else { 0 })
                | (if fm.push_constants > 0 { STAGE_FRAGMENT } else { 0 });
            if !emit(graphics_packet((&modules[v.module], &ve.name), fragment, &bindings, (push, stages),
                &attributes(ve), &targets)) { return; }
        } else if let Some(code) = feeders.entry(fe.inputs.clone()).or_insert_with(|| feeder(&fe.inputs)) {
            let push = (fm.push_constants, if fm.push_constants > 0 { STAGE_FRAGMENT } else { 0 });
            if !emit(graphics_packet((code, "main"), fragment, &with(f, STAGE_FRAGMENT), push, &[], &targets)) { return; }
        }
    }
    for (i, v) in vertices.iter().enumerate() {
        if used[i] { continue; }
        let ve = entry(v);
        let vm = module_of(v);
        let push = (vm.push_constants, if vm.push_constants > 0 { STAGE_VERTEX } else { 0 });
        if !emit(graphics_packet((&modules[v.module], &ve.name), None, &with(v, STAGE_VERTEX), push, &attributes(ve), &[])) {
            return;
        }
    }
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

    fn slot(location: u32, kind: u32, count: u32) -> Slot { Slot { location, kind, width: 4, count } }

    /// A module whose fragment entry reads `slots` (the feeder with its
    /// outputs turned into inputs; enough for reflection).
    fn fragment(slots: &[Slot]) -> Vec<u32> {
        let mut code = feeder(slots).unwrap();
        let mut at = 5;
        while at < code.len() {
            let (opcode, count) = (code[at] & 0xffff, (code[at] >> 16) as usize);
            match opcode {
                15 => code[at + 1] = 4, // Fragment
                32 if code[at + 2] == 3 => code[at + 2] = 1, // OpTypePointer Output -> Input
                59 if code[at + 3] == 3 => code[at + 3] = 1, // OpVariable Output -> Input
                _ => {}
            }
            at += count;
        }
        code
    }

    fn vertex_words(p: &[u8]) -> usize { u32::from_le_bytes(p[4..8].try_into().unwrap()) as usize }

    fn fragment_words(p: &[u8]) -> usize {
        let at = 8 + vertex_words(p) * 4;
        let name = u32::from_le_bytes(p[at..at + 4].try_into().unwrap()) as usize;
        u32::from_le_bytes(p[at + 4 + name..at + 8 + name].try_into().unwrap()) as usize
    }

    #[test]
    fn the_feeder_writes_each_input() {
        let slots = [slot(0, 0, 2), slot(1, 2, 1), slot(4, 1, 4)];
        let module = reflect_module(&feeder(&slots).unwrap()).unwrap();
        assert_eq!(module.entries.len(), 1);
        let e = &module.entries[0];
        assert_eq!((e.model, e.name.as_str(), e.opaque), (0, "main", false));
        assert_eq!(e.outputs, slots);
        assert!(e.inputs.is_empty());
        let fs = reflect_module(&fragment(&slots)).unwrap();
        assert_eq!((fs.entries[0].model, &fs.entries[0].inputs), (4, &slots.to_vec()));
    }

    fn collect(modules: &[Vec<u32>]) -> Vec<Vec<u8>> {
        let mut out = Vec::new();
        graphics_packets(modules, |p| { out.push(p); true });
        out
    }

    #[test]
    fn pairs_fragment_shaders_with_vertex_shaders_that_feed_them() {
        let vs = feeder(&[slot(0, 0, 4), slot(1, 2, 1), slot(2, 0, 3)]).unwrap();
        let fed = fragment(&[slot(0, 0, 2), slot(1, 2, 1)]);
        let lonely = fragment(&[slot(7, 1, 3)]);
        let modules = vec![vs.clone(), fed.clone(), lonely.clone()];
        let packets = collect(&modules);
        assert_eq!(packets.len(), 2); // the pair, the lonely one with a generated vertex shader
        assert!(packets.iter().all(|p| u32::from_le_bytes(p[..4].try_into().unwrap()) == SYNTH_PACKET));
        assert_eq!((vertex_words(&packets[0]), fragment_words(&packets[0])), (vs.len(), fed.len()));
        assert_eq!(fragment_words(&packets[1]), lonely.len());
        assert_eq!(vertex_words(&packets[1]), feeder(&[slot(7, 1, 3)]).unwrap().len());
        // A vertex shader no pair uses is built alone, depth only.
        let alone = collect(&[vs.clone()]);
        assert_eq!((alone.len(), vertex_words(&alone[0]), fragment_words(&alone[0])), (1, vs.len(), 0));
        // The callback stops the walk.
        let mut seen = 0;
        graphics_packets(&modules, |_| { seen += 1; false });
        assert_eq!(seen, 1);
        // Mismatched types do not link.
        assert!(!links(&[slot(0, 0, 4)], &[slot(0, 1, 4)]));
        assert!(links(&[slot(0, 0, 4)], &[slot(0, 0, 2)]));
        assert!(!links(&[slot(0, 0, 2)], &[slot(0, 0, 4)]));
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
