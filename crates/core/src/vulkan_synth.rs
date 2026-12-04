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
    Image { dim: u32, sampled: u32, component: u32 },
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
    /// SPIR-V execution model: 0 vertex, 1 tessellation control, 2
    /// tessellation evaluation, 3 geometry, 4 fragment, 5 compute, 5365 mesh,
    /// 5364 task (EXT).
    pub model: u32,
    pub name: String,
    /// Per-vertex arrays (tessellation, geometry and mesh interfaces) as their element.
    pub inputs: Vec<Slot>,
    pub outputs: Vec<Slot>,
    /// Per-patch inputs and outputs (tessellation).
    pub patch_inputs: Vec<Slot>,
    pub patch_outputs: Vec<Slot>,
    /// Execution modes (mode, first literal or 0): tessellation domain and
    /// output vertices, geometry input primitive.
    pub modes: Vec<(u32, u32)>,
    /// Task payload bytes a mesh shader reads or a task shader writes (0: none).
    pub payload: u32,
    /// Length of the per-vertex input arrays (a tessellation control shader's input patch size).
    pub input_vertices: u32,
    /// An input or output this reflection cannot describe (a 64-bit or
    /// 16-bit vertex attribute, a struct, a component decoration).
    pub opaque: bool,
}

#[derive(Debug)]
pub struct Module {
    pub entries: Vec<Entry>,
    pub bindings: Vec<Binding>,
    pub push_constants: u32,
    /// Input attachments a fragment shader reads (subpass inputs): index and
    /// scalar kind (0 float, 1 signed, 2 unsigned).
    pub attachments: Vec<(u32, u32)>,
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

/// Entry points (vertex, tessellation, geometry, fragment, compute, mesh,
/// task) with their interfaces, and what the module binds; None for an
/// unusable module. Specialization constants take their default values,
/// also in sizes computed from them (OpSpecConstantOp integer arithmetic).
pub fn reflect_module(code: &[u32]) -> Option<Module> {
    if code.len() < 5 || code[0] != MAGIC { return None; }
    let mut entries: Vec<(u32, u32, String, Vec<u32>)> = Vec::new(); // model, function, name, interface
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
    let mut patch = std::collections::BTreeSet::new();
    let mut attachment_index = BTreeMap::new();
    let mut modes: BTreeMap<u32, Vec<(u32, u32)>> = BTreeMap::new(); // entry function id -> modes
    let mut at = 5;
    while at < code.len() {
        let op = code[at] & 0xffff;
        let count = (code[at] >> 16) as usize;
        if count == 0 || at + count > code.len() { return None; }
        let o = &code[at + 1..at + count];
        match (op, o.len()) {
            (15, 3..) if matches!(o[0], 0..=5 | 5364 | 5365) => { // OpEntryPoint
                if let Some(name) = string(&o[2..]) {
                    // The interface ids follow the name's words (nul-terminated, padded).
                    let words = name.len() / 4 + 1;
                    entries.push((o[0], o[1], name, o.get(2 + words..).unwrap_or(&[]).to_vec()));
                }
            }
            (16, 2..) => modes.entry(o[0]).or_default().push((o[1], o.get(2).copied().unwrap_or(0))), // OpExecutionMode
            (71, 3..) => match o[1] { // OpDecorate
                34 => { set.insert(o[0], o[2]); }
                33 => { binding.insert(o[0], o[2]); }
                30 => { location.insert(o[0], o[2]); }
                11 => { builtin.insert(o[0]); }
                31 => { component.insert(o[0]); }
                6 => { array_stride.insert(o[0], o[2]); }
                43 => { attachment_index.insert(o[0], o[2]); } // InputAttachmentIndex
                _ => {}
            },
            (71, 2) if o[1] == 15 => { patch.insert(o[0]); } // Patch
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
            (25, 8..) => { types.insert(o[0], Type::Image { dim: o[2], sampled: o[6], component: o[1] }); }
            (26, 1) => { types.insert(o[0], Type::Sampler); }
            (27, 2) => { types.insert(o[0], Type::SampledImage); }
            (28, 3) => { types.insert(o[0], Type::Array(o[1], o[2])); }
            (29, 2) => { types.insert(o[0], Type::RuntimeArray(o[1])); }
            (30, 1..) => { types.insert(o[0], Type::Struct(o[1..].to_vec())); }
            (32, 3) => { types.insert(o[0], Type::Pointer(o[2])); }
            (5341, _) | (4472, _) => unsupported = true, // acceleration structure, ray query types
            (43, 3..) => { constants.insert(o[1], o[2]); } // OpConstant (low word)
            (50, 3..) => { constants.insert(o[1], o[2]); } // OpSpecConstant: its default
            (52, 4..) => { // OpSpecConstantOp on defaults: integer arithmetic (array sizes)
                let (a, b) = (constants.get(&o[3]).copied(), o.get(4).and_then(|x| constants.get(x)).copied());
                let value = match (o[2], a, b) {
                    (128, Some(a), Some(b)) => a.checked_add(b),
                    (130, Some(a), Some(b)) => a.checked_sub(b),
                    (132, Some(a), Some(b)) => a.checked_mul(b),
                    (134 | 135, Some(a), Some(b)) => a.checked_div(b),
                    _ => None,
                };
                if let Some(v) = value { constants.insert(o[1], v); }
            }
            (59, 3..) => variables.push((o[0], o[1], o[2])),
            (54, _) => break, // OpFunction: no global declarations after it
            _ => {}
        }
        at += count;
    }
    if entries.is_empty() || unsupported { return None; }

    let size = |id: u32| type_size(id, &types, &constants, &offsets, &array_stride, &matrix_stride, 0);
    let mut bindings = Vec::new();
    let mut attachments = Vec::new();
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
            (Some(&Type::Image { dim: 5, sampled, .. }), _) => if sampled == 2 { STORAGE_TEXEL_BUFFER } else { UNIFORM_TEXEL_BUFFER },
            (Some(&Type::Image { dim: 6, .. }), _) => INPUT_ATTACHMENT,
            (Some(&Type::Image { sampled, .. }), _) => if sampled == 2 { STORAGE_IMAGE } else { SAMPLED_IMAGE },
            _ => return None,
        };
        if kind == INPUT_ATTACHMENT {
            let Some(&Type::Image { component, .. }) = types.get(&pointee) else { return None };
            let first = attachment_index.get(&id).copied().unwrap_or(0);
            let scalar = scalars.get(&component).map_or(0, |s| s.0);
            for i in 0..count.min(8) { attachments.push((first.saturating_add(i), scalar)); }
        }
        bindings.push(Binding { set: s, binding: b, kind, count, runtime });
    }
    attachments.sort_unstable();
    attachments.dedup_by_key(|a| a.0);
    if attachments.last().is_some_and(|a| a.0 >= 8) { return None; }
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
    let entries = entries.into_iter().filter(|(_, _, name, _)| !name.is_empty() && name.len() <= ENTRY_LIMIT)
        .map(|(model, function, name, interface)| {
            let (mut inputs, mut outputs, mut opaque) = (Vec::new(), Vec::new(), false);
            let (mut patch_inputs, mut patch_outputs, mut payload, mut input_vertices) = (Vec::new(), Vec::new(), 0, 0);
            for &(pointer, id, class) in &variables {
                if !interface.contains(&id) { continue; }
                let Some(&Type::Pointer(mut pointee)) = types.get(&pointer) else { continue };
                if class == 5402 { // TaskPayloadWorkgroupEXT
                    payload = size(pointee).unwrap_or(0).max(1);
                    continue;
                }
                if !matches!(class, 1 | 3) || builtin.contains(&id) { continue; }
                // Per-vertex interfaces are arrays of the vertices (or primitives) of a patch,
                // primitive or mesh: tessellation control in and out, evaluation and geometry
                // in, mesh out.
                let per_patch = patch.contains(&id);
                let arrayed = !per_patch && match (model, class) {
                    (1, _) | (2 | 3, 1) | (5365, 3) => true,
                    _ => false,
                };
                if arrayed {
                    match types.get(&pointee) {
                        Some(&Type::Array(element, length)) => {
                            if class == 1 { input_vertices = constants.get(&length).copied().unwrap_or(0); }
                            pointee = element;
                        }
                        Some(&Type::RuntimeArray(element)) => pointee = element,
                        _ => { opaque = true; continue; }
                    }
                }
                if let Some(Type::Struct(members)) = types.get(&pointee) {
                    // gl_PerVertex and other built-in blocks.
                    if members.is_empty() || builtin.contains(&pointee) { continue; }
                    opaque = true;
                    continue;
                }
                let Some(&at) = location.get(&id) else { opaque = true; continue };
                if component.contains(&id) { opaque = true; }
                let list = match (class, per_patch) {
                    (1, false) => &mut inputs,
                    (1, true) => &mut patch_inputs,
                    (_, false) => &mut outputs,
                    (_, true) => &mut patch_outputs,
                };
                if !slots(pointee, at, list) { opaque = true; }
            }
            for list in [&mut inputs, &mut outputs, &mut patch_inputs, &mut patch_outputs] { list.sort_unstable(); }
            let modes = modes.get(&function).cloned().unwrap_or_default();
            Entry { model, name, inputs, outputs, patch_inputs, patch_outputs, modes, payload, input_vertices, opaque }
        })
        .collect();
    Some(Module { entries, bindings, push_constants, attachments })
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

/// A graphics packet: each stage (flag, module, entry), the layout as compute
/// packets write it with stage flags, vertex attributes (location, format),
/// colour formats by location and input attachment formats by index (0:
/// none), then the primitive topology and patch control points.
#[allow(clippy::too_many_arguments)]
fn graphics_packet(stages: &[(u32, &[u32], &str)], bindings: &[(Binding, u32)], push: (u32, u32),
                   attributes: &[(u32, u32)], targets: &[u32], inputs: &[u32], topology: u32, points: u32) -> Vec<u8> {
    let mut out = SYNTH_PACKET.to_le_bytes().to_vec();
    put_value(&mut out, &[stages.len() as u32]);
    for &(flag, code, entry) in stages {
        put_value(&mut out, &[flag]);
        put(&mut out, code);
        out.extend_from_slice(&(entry.len() as u32).to_le_bytes());
        out.extend_from_slice(entry.as_bytes());
    }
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
    put(&mut out, inputs);
    put_value(&mut out, &[topology, points]);
    out
}

#[derive(Clone, Copy)]
struct Stage {
    module: usize,
    entry: usize,
}

// VkShaderStageFlagBits of a SPIR-V execution model.
fn stage_flag(model: u32) -> u32 {
    match model {
        0 => STAGE_VERTEX,
        1 => 0x2,
        2 => 0x4,
        3 => 0x8,
        4 => STAGE_FRAGMENT,
        5365 => 0x80,
        5364 => 0x40,
        _ => STAGE_COMPUTE,
    }
}

// VkPrimitiveTopology of a geometry shader's input primitive (execution modes
// InputPoints, InputLines, InputLinesAdjacency, Triangles, InputTrianglesAdjacency).
fn geometry_topology(modes: &[(u32, u32)]) -> Option<u32> {
    modes.iter().find_map(|&(mode, _)| match mode {
        19 => Some(0),
        20 => Some(1),
        21 => Some(6),
        22 => Some(3),
        23 => Some(8),
        _ => None,
    })
}

// Tessellation domain (Triangles 22, Quads 24, Isolines 25), from either stage.
fn domain(modes: &[(u32, u32)]) -> Option<u32> {
    modes.iter().map(|m| m.0).find(|m| matches!(m, 22 | 24 | 25))
}

const TOPOLOGY_TRIANGLES: u32 = 3;
const TOPOLOGY_PATCHES: u32 = 10;

/// Graphics pipelines from scanned modules, without a recording: each
/// fragment shader with a vertex shader whose outputs feed its inputs (a
/// generated one otherwise); each geometry shader, each tessellation
/// evaluation shader with a control shader that links (same domain, per
/// vertex and per patch outputs covering its inputs) and each mesh shader
/// (with a task shader writing its payload when it reads one), fed the same
/// way and with the first fragment shader their outputs feed (depth only
/// when none); each vertex shader no pipeline used alone (depth only).
/// State is fixed: triangle lists (a geometry shader's input primitive,
/// patches of the control shader's output vertices), back-face culling,
/// reversed-Z 32-bit depth, RGBA8 targets for float outputs and input
/// attachments, dynamic viewport and scissor. Packets go to `emit` one at a
/// time; it returns false to stop.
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
    // Input attachments are fragment-only: other stages never read them.
    let with = |s: &Stage| -> Vec<(Binding, u32)> {
        let flag = stage_flag(entry(s).model);
        module_of(s).bindings.iter().filter(|b| flag == STAGE_FRAGMENT || b.kind != INPUT_ATTACHMENT)
            .map(|&b| (b, flag)).collect()
    };
    // decode_synth limits: at most 32 attributes, locations below 32.
    let vertices: Vec<Stage> = stages(0).into_iter()
        .filter(|v| {
            let inputs = &entry(v).inputs;
            inputs.len() <= 32 && inputs.iter().all(|slot| slot.location < 32 && attribute_format(slot).is_some())
        })
        .collect();
    let fragments = stages(4);
    let attributes = |v: &Entry| -> Vec<(u32, u32)> {
        v.inputs.iter().filter_map(|s| attribute_format(s).map(|f| (s.location, f))).collect()
    };
    let targets = |f: &Entry| -> Vec<u32> {
        let mut t = Vec::new();
        for slot in &f.outputs {
            if slot.location >= 8 { continue; }
            if t.len() <= slot.location as usize { t.resize(slot.location as usize + 1, 0); }
            t[slot.location as usize] = target_format(slot);
        }
        t
    };
    // R8G8B8A8_UNORM for float subpass inputs, R32G32B32A32 SINT/UINT for integer ones.
    let inputs = |f: &Stage| -> Vec<u32> {
        let mut t = Vec::new();
        for &(index, kind) in &module_of(f).attachments {
            if t.len() <= index as usize { t.resize(index as usize + 1, 0); }
            t[index as usize] = match kind { 0 => 37, 1 => 108, _ => 107 };
        }
        t
    };
    // Bindings of all stages in one layout, and push constants (largest size, stages using them).
    let layout = |parts: &[Stage]| -> Option<(Vec<(Binding, u32)>, (u32, u32))> {
        let mut bindings = Vec::new();
        let (mut size, mut flags) = (0, 0);
        for s in parts {
            bindings = merged(&bindings, &with(s))?;
            let m = module_of(s);
            if m.push_constants > 0 {
                size = size.max(m.push_constants);
                flags |= stage_flag(entry(s).model);
            }
        }
        Some((bindings, (size, flags)))
    };
    let mut used = vec![false; vertices.len()];
    let mut memo: std::collections::HashMap<Vec<Slot>, Option<usize>> = std::collections::HashMap::new();
    let mut feeders: std::collections::HashMap<Vec<Slot>, Option<Vec<u32>>> = std::collections::HashMap::new();
    let mut fragment_memo: std::collections::HashMap<Vec<Slot>, Option<usize>> = std::collections::HashMap::new();
    let mut pair_memo: std::collections::HashMap<Vec<Slot>, Option<usize>> = std::collections::HashMap::new();
    // The first vertex shader whose outputs feed `wanted`, memoised by those inputs.
    let mut vertex_for = |wanted: &[Slot]| -> Option<usize> {
        if memo.len() >= PAIR_LIMIT && !memo.contains_key(wanted) { return None; }
        *memo.entry(wanted.to_vec()).or_insert_with(|| vertices.iter().position(|v| links(&entry(v).outputs, wanted)))
    };
    let mut fragment_for = |out: &[Slot]| -> Option<usize> {
        if fragment_memo.len() >= PAIR_LIMIT && !fragment_memo.contains_key(out) { return None; }
        *fragment_memo.entry(out.to_vec()).or_insert_with(|| fragments.iter().position(|f| links(out, &entry(f).inputs)))
    };

    // Fragment shaders, with a vertex shader that feeds them or a generated one.
    for f in &fragments {
        let fe = entry(f);
        let fragment = (STAGE_FRAGMENT, &modules[f.module][..], fe.name.as_str());
        // The first vertex shader that feeds it and whose bindings agree with its own
        // (memoised by inputs, then checked for this fragment shader).
        let found = if pair_memo.len() >= PAIR_LIMIT && !pair_memo.contains_key(&fe.inputs) { None } else {
            *pair_memo.entry(fe.inputs.clone()).or_insert_with(|| vertices.iter().position(|v| {
                links(&entry(v).outputs, &fe.inputs) && layout(&[*v, *f]).is_some()
            }))
        };
        let paired = found.and_then(|i| layout(&[vertices[i], *f]).map(|l| (i, l)));
        if let Some((i, (bindings, push))) = paired {
            used[i] = true;
            let v = &vertices[i];
            let ve = entry(v);
            if !emit(graphics_packet(&[(STAGE_VERTEX, &modules[v.module], &ve.name), fragment], &bindings, push,
                &attributes(ve), &targets(fe), &inputs(f), TOPOLOGY_TRIANGLES, 0)) { return; }
        } else if let Some(code) = feeders.entry(fe.inputs.clone()).or_insert_with(|| feeder(&fe.inputs)) {
            let Some((bindings, push)) = layout(&[*f]) else { continue };
            if !emit(graphics_packet(&[(STAGE_VERTEX, code, "main"), fragment], &bindings, push, &[], &targets(fe),
                &inputs(f), TOPOLOGY_TRIANGLES, 0)) { return; }
        }
    }

    // A pipeline ending in `last` (geometry, tessellation evaluation or mesh):
    // `front` are the stages before it, `fed` the inputs of the first one a
    // vertex shader must feed (None: mesh pipelines take no vertex shader).
    let mut build = |front: &[Stage], last: Stage, fed: Option<&[Slot]>, topology: u32, points: u32,
                     used: &mut Vec<bool>| -> bool {
        let fragment = fragment_for(&entry(&last).outputs).map(|i| fragments[i]);
        // The linking game vertex shader, else a generated one (it binds nothing), when
        // the stages' bindings disagree with the game's; each with the fragment shader,
        // then depth only.
        let candidate = fed.and_then(|wanted| vertex_for(wanted));
        let fronts: Vec<Option<usize>> = match fed {
            None => vec![None],
            Some(_) => candidate.into_iter().map(Some).chain([None]).collect(),
        };
        let mut chosen = None;
        let mut vertex: Option<usize> = None;
        'search: for front_vertex in fronts {
            let mut parts: Vec<Stage> = Vec::new();
            if let Some(i) = front_vertex { parts.push(vertices[i]); }
            parts.extend_from_slice(front);
            parts.push(last);
            for f in [fragment, None] {
                let mut all = parts.clone();
                all.extend(f);
                if let Some(l) = layout(&all) {
                    chosen = Some((all, f, l));
                    vertex = front_vertex;
                    break 'search;
                }
                if f.is_none() { break; }
            }
        }
        let mut generated: Option<Vec<u32>> = None;
        if let (Some(wanted), None, Some(_)) = (fed, vertex, &chosen) {
            match feeders.entry(wanted.to_vec()).or_insert_with(|| feeder(wanted)) {
                Some(code) => generated = Some(code.clone()),
                None => return true,
            }
        }
        let Some((all, f, (bindings, push))) = chosen else { return true };
        if let Some(i) = vertex { used[i] = true; }
        let mut list: Vec<(u32, &[u32], &str)> = Vec::new();
        if let Some(code) = &generated { list.push((STAGE_VERTEX, code, "main")); }
        for s in &all { list.push((stage_flag(entry(s).model), &modules[s.module], entry(s).name.as_str())); }
        let vertex_attributes = vertex.map_or(Vec::new(), |i| attributes(entry(&vertices[i])));
        let (colours, subpass_inputs) = f.map_or((Vec::new(), Vec::new()), |f| (targets(entry(&f)), inputs(&f)));
        emit(graphics_packet(&list, &bindings, push, &vertex_attributes, &colours, &subpass_inputs, topology, points))
    };

    for g in stages(3) {
        let Some(topology) = geometry_topology(&entry(&g).modes) else { continue };
        if !build(&[], g, Some(&entry(&g).inputs), topology, 0, &mut used) { return; }
    }
    let controls = stages(1);
    for e in stages(2) {
        let ee = entry(&e);
        let control = controls.iter().find(|c| {
            let ce = entry(c);
            let points = ce.modes.iter().find(|m| m.0 == 26).map_or(0, |m| m.1); // OutputVertices
            let (cd, ed) = (domain(&ce.modes), domain(&ee.modes));
            (1..=32).contains(&points) && cd.or(ed).is_some() && (cd.is_none() || ed.is_none() || cd == ed)
                && links(&ce.outputs, &ee.inputs) && links(&ce.patch_outputs, &ee.patch_inputs)
        });
        let Some(&c) = control else { continue };
        // The input patch size when the control shader declares one (GLSL sizes its
        // inputs gl_MaxPatchVertices, 32), else its output vertices.
        let ce = entry(&c);
        let points = match ce.input_vertices {
            n @ 1..=31 => n,
            _ => ce.modes.iter().find(|m| m.0 == 26).map_or(0, |m| m.1),
        };
        if !build(&[c], e, Some(&entry(&c).inputs), TOPOLOGY_PATCHES, points, &mut used) { return; }
    }
    let tasks = stages(5364);
    for m in stages(5365) {
        let payload = entry(&m).payload;
        let task = if payload == 0 { None } else {
            match tasks.iter().find(|t| entry(t).payload == payload) {
                Some(&t) => Some(t),
                None => continue,
            }
        };
        let front: Vec<Stage> = task.into_iter().collect();
        if !build(&front, m, None, TOPOLOGY_TRIANGLES, 0, &mut used) { return; }
    }

    for (i, v) in vertices.iter().enumerate() {
        if used[i] { continue; }
        let ve = entry(v);
        let Some((bindings, push)) = layout(&[*v]) else { continue };
        if !emit(graphics_packet(&[(STAGE_VERTEX, &modules[v.module], &ve.name)], &bindings, push, &attributes(ve),
            &[], &[], TOPOLOGY_TRIANGLES, 0)) { return; }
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

    /// A synth packet read back: stages (flag, words, entry), bindings
    /// (set, binding, kind, stages), attributes, targets, input attachments,
    /// topology and patch control points.
    #[derive(Debug, Default)]
    struct Read {
        stages: Vec<(u32, usize, String)>,
        bindings: Vec<(u32, u32, u32, u32)>,
        attributes: usize,
        targets: Vec<u32>,
        inputs: Vec<u32>,
        topology: u32,
        points: u32,
    }

    fn read(p: &[u8]) -> Read {
        let word = |i: usize| u32::from_le_bytes(p[i..i + 4].try_into().unwrap());
        let mut r = Read::default();
        assert_eq!(word(0), SYNTH_PACKET);
        let mut at = 4;
        let value = |at: &mut usize, n: usize| -> Vec<u32> {
            assert_eq!(word(*at), 1);
            let v = (0..n).map(|i| word(*at + 4 + 4 * i)).collect();
            *at += 4 + 4 * n;
            v
        };
        let count = value(&mut at, 1)[0];
        for _ in 0..count {
            let flag = value(&mut at, 1)[0];
            let words = word(at) as usize;
            at += 4 + 4 * words;
            let len = word(at) as usize;
            r.stages.push((flag, words, String::from_utf8(p[at + 4..at + 4 + len].to_vec()).unwrap()));
            at += 4 + len;
        }
        let sets = value(&mut at, 1)[0];
        for set in 0..sets {
            value(&mut at, 1);
            let n = value(&mut at, 1)[0];
            for _ in 0..n {
                let b = value(&mut at, 4);
                r.bindings.push((set, b[0], b[1], b[3]));
                value(&mut at, 1);
                assert_eq!(word(at), 0);
                at += 4;
            }
        }
        at += if word(at) == 1 { 16 } else { 4 };
        r.attributes = word(at) as usize;
        at += 4 + 8 * r.attributes;
        for list in [&mut r.targets, &mut r.inputs] {
            let n = word(at) as usize;
            *list = (0..n).map(|i| word(at + 4 + 4 * i)).collect();
            at += 4 + 4 * n;
        }
        let tail = value(&mut at, 2);
        (r.topology, r.points) = (tail[0], tail[1]);
        assert_eq!(at, p.len());
        r
    }

    fn words_of(r: &Read) -> Vec<usize> { r.stages.iter().map(|s| s.1).collect() }
    fn flags_of(r: &Read) -> Vec<u32> { r.stages.iter().map(|s| s.0).collect() }

    /// A module with one entry point of `model` and vec4 interface variables
    /// (class 1 input, 3 output; location; arrayed per vertex; per patch),
    /// execution modes, a task payload of `payload` vec4s and, with
    /// `attachment`, a subpass input at set 0 binding 3, index 2.
    fn stage(model: u32, modes: &[(u32, u32)], vars: &[(u32, u32, bool, bool)], payload: u32, attachment: bool) -> Vec<u32> {
        let mut c = vec![MAGIC, 0x0001_0400, 0, 200, 0];
        let mut op = |code: u32, operands: &[u32]| {
            c.push(((operands.len() as u32 + 1) << 16) | code);
            c.extend_from_slice(operands);
        };
        let mut ids: Vec<u32> = (0..vars.len() as u32).map(|i| 100 + i).collect();
        if payload > 0 { ids.push(150); }
        let mut entry = vec![model, 3, 0x6e69_616d, 0];
        entry.extend(&ids);
        op(17, &[1]);
        op(14, &[0, 1]);
        op(15, &entry);
        for &(mode, value) in modes { op(16, &[3, mode, value]); }
        for (i, &(_, location, _, patch)) in vars.iter().enumerate() {
            op(71, &[100 + i as u32, 30, location]);
            if patch { op(71, &[100 + i as u32, 15]); }
        }
        if attachment {
            op(71, &[160, 34, 0]);
            op(71, &[160, 33, 3]);
            op(71, &[160, 43, 2]);
        }
        op(19, &[1]); // void
        op(33, &[2, 1]);
        op(22, &[5, 32]); // float
        op(23, &[6, 5, 4]); // vec4
        op(21, &[7, 32, 0]); // uint
        op(43, &[7, 8, 3]); // 3
        op(28, &[9, 6, 8]); // vec4[3]
        op(43, &[7, 10, payload.max(1)]);
        op(28, &[11, 6, 10]); // the payload: vec4[n]
        for class in [1u32, 3] {
            op(32, &[20 + class, class, 6]); // pointer to vec4
            op(32, &[30 + class, class, 9]); // pointer to vec4[3]
        }
        op(32, &[40, 5402, 11]);
        op(25, &[41, 5, 6, 0, 0, 0, 2, 0]); // SubpassData image
        op(32, &[42, 0, 41]);
        for (i, &(class, _, arrayed, _)) in vars.iter().enumerate() {
            op(59, &[if arrayed { 30 + class } else { 20 + class }, 100 + i as u32, class]);
        }
        if payload > 0 { op(59, &[40, 150, 5402]); }
        if attachment { op(59, &[42, 160, 0]); }
        op(54, &[1, 3, 0, 2]);
        op(248, &[4]);
        op(253, &[]);
        op(56, &[]);
        c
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
        let packets: Vec<Read> = collect(&modules).iter().map(|p| read(p)).collect();
        assert_eq!(packets.len(), 2); // the pair, the lonely one with a generated vertex shader
        assert_eq!(words_of(&packets[0]), [vs.len(), fed.len()]);
        assert_eq!(flags_of(&packets[0]), [STAGE_VERTEX, STAGE_FRAGMENT]);
        assert_eq!((packets[0].topology, packets[0].points), (3, 0));
        assert_eq!(words_of(&packets[1]), [feeder(&[slot(7, 1, 3)]).unwrap().len(), lonely.len()]);
        // A vertex shader no pair uses is built alone, depth only.
        let alone: Vec<Read> = collect(&[vs.clone()]).iter().map(|p| read(p)).collect();
        assert_eq!((alone.len(), words_of(&alone[0])), (1, vec![vs.len()]));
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
    fn builds_geometry_tessellation_and_mesh_pipelines() {
        let vs = stage(0, &[], &[(3, 0, false, false)], 0, false);
        let fs = stage(4, &[], &[(1, 1, false, false), (3, 0, false, false)], 0, false);
        // Geometry: triangles in (location 0 per vertex), location 1 out to the fragment shader.
        let gs = stage(3, &[(22, 0), (26, 3)], &[(1, 0, true, false), (3, 1, false, false)], 0, false);
        let r = collect(&[vs.clone(), gs.clone(), fs.clone()]);
        // The fragment shader with a generated vertex shader, then the geometry pipeline.
        assert_eq!(r.len(), 2);
        let g = read(&r[1]);
        assert_eq!((flags_of(&g), words_of(&g), g.topology), (vec![STAGE_VERTEX, 0x8, STAGE_FRAGMENT],
            vec![vs.len(), gs.len(), fs.len()], 3));
        // Tessellation: the control shader of the same domain whose per-vertex and per-patch
        // outputs cover the evaluation shader's inputs; patches of its input patch size.
        let tcs = stage(1, &[(26, 4)], &[(1, 0, true, false), (3, 0, true, false), (3, 5, false, true)], 0, false);
        let quads = stage(1, &[(26, 3), (24, 0)], &[(1, 0, true, false), (3, 0, true, false), (3, 5, false, true)], 0, false);
        let tes = stage(2, &[(22, 0)], &[(1, 0, true, false), (1, 5, false, true), (3, 2, false, false)], 0, false);
        let r = collect(&[vs.clone(), quads, tcs.clone(), tes.clone()]);
        assert_eq!(r.len(), 1);
        let t = read(&r[0]);
        assert_eq!((flags_of(&t), words_of(&t), t.topology, t.points),
            (vec![STAGE_VERTEX, 0x2, 0x4], vec![vs.len(), tcs.len(), tes.len()], 10, 3)); // its input patch size
        assert!(t.targets.is_empty()); // nothing reads location 2: depth only
        // Mesh: with the task shader writing its payload; one reading a payload no task writes is left out.
        let task = stage(5364, &[], &[], 2, false);
        let outputs = [(3, 0, true, false), (3, 1, true, false)];
        let mesh = stage(5365, &[], &outputs, 2, false);
        let orphan = stage(5365, &[], &outputs, 3, false);
        let alone = stage(5365, &[], &outputs, 0, false);
        let r = collect(&[task.clone(), mesh.clone(), orphan, alone.clone(), fs.clone()]);
        let flags: Vec<Vec<u32>> = r.iter().map(|p| flags_of(&read(p))).collect();
        assert_eq!(flags, [vec![STAGE_VERTEX, STAGE_FRAGMENT], vec![0x40, 0x80, STAGE_FRAGMENT], vec![0x80, STAGE_FRAGMENT]]);
        assert_eq!(words_of(&read(&r[1])), [task.len(), mesh.len(), fs.len()]);
        assert_eq!(read(&r[2]).attributes, 0);
    }

    #[test]
    fn fragment_shaders_reading_input_attachments_get_subpass_inputs() {
        let fs = stage(4, &[], &[(3, 0, false, false)], 0, true);
        let module = reflect_module(&fs).unwrap();
        assert_eq!(module.attachments, [(2, 0)]);
        let r = read(&collect(&[fs.clone()])[0]);
        assert_eq!(r.inputs, [0, 0, 37]);
        assert_eq!(r.bindings, [(0, 3, INPUT_ATTACHMENT, STAGE_FRAGMENT)]);
    }

    #[test]
    fn sizes_from_specialization_constants_take_their_defaults() {
        // layout(constant_id = 0) const uint N = 2; uniform sampler2D t[N * 3];
        let mut c = vec![MAGIC, 0x0001_0000, 0, 40, 0];
        let mut op = |code: u32, operands: &[u32]| {
            c.push(((operands.len() as u32 + 1) << 16) | code);
            c.extend_from_slice(operands);
        };
        op(15, &[5, 30, 0x6e69_616d, 0]);
        op(71, &[20, 34, 0]);
        op(71, &[20, 33, 0]);
        op(21, &[1, 32, 0]);
        op(22, &[2, 32]);
        op(25, &[13, 2, 1, 0, 0, 0, 1, 0]);
        op(27, &[14, 13]);
        op(50, &[1, 15, 2]); // OpSpecConstant 2
        op(43, &[1, 16, 3]);
        op(52, &[1, 17, 132, 15, 16]); // OpSpecConstantOp IMul
        op(28, &[18, 14, 17]);
        op(32, &[19, 0, 18]);
        op(59, &[19, 20, 0]);
        op(54, &[1, 30, 0, 1]);
        let compute = reflect(&c);
        assert_eq!(compute[0].bindings[0].count, 6);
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
