// SPDX-License-Identifier: GPL-3.0-or-later
//! Godot: PCK packs (standalone, in the executable's `pck` section or appended
//! to it; directory and files optionally AES-256-CFB encrypted with the key
//! compiled into the executable), the project's renderer settings and the
//! shader baker's precompiled caches (Godot 4.5+, `.godot/shader_cache`).
//!
//! Without the shader baker a Godot game ships no shader bytecode: it compiles
//! its shaders from source while playing, and only the scan's count tells.

use aes::cipher::{BlockEncrypt, KeyInit};
use object::{Object, ObjectSection, SectionFlags};

pub(crate) type Key = [u8; 32];

const MAGIC: &[u8; 4] = b"GDPC";
const DIR_ENCRYPTED: u32 = 1;
const REL_FILEBASE: u32 = 2;
const SPARSE_BUNDLE: u32 = 4;
const FILE_ENCRYPTED: u32 = 1;
const FILE_REMOVAL: u32 = 2;
/// Bounds that reject garbage before any allocation follows from it.
const MAX_ENTRIES: u32 = 1 << 22;
const MAX_PATH: u32 = 4096;
const MAX_DECODED: usize = 64 << 20;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct Entry {
    /// Path inside the pack, without `res://`.
    pub path: String,
    /// Absolute offset in the file that holds the pack.
    pub offset: u64,
    pub size: u64,
    pub encrypted: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct Pack {
    pub format: u32,
    /// Engine version that wrote the pack (major, minor).
    pub engine: (u32, u32),
    /// Files live outside the pack under hashed names (not read).
    pub sparse: bool,
    pub entries: Vec<Entry>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) enum Opened {
    Pack(Pack),
    /// The directory is encrypted and no valid key was given.
    NeedsKey,
}

fn u32_at(b: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_le_bytes(b.get(at..at.checked_add(4)?)?.try_into().ok()?))
}

fn u64_at(b: &[u8], at: usize) -> Option<u64> {
    Some(u64::from_le_bytes(b.get(at..at.checked_add(8)?)?.try_into().ok()?))
}

/// Where a pack starts in `data`: at 0 (a `.pck`), in a PE section named
/// `pck` (self-contained export) or before the trailer at the end of the file.
pub(crate) fn pack_start(data: &[u8]) -> Option<usize> {
    if data.starts_with(MAGIC) {
        return Some(0);
    }
    if data.starts_with(b"MZ") {
        if let Ok(pe) = object::File::parse(data) {
            for section in pe.sections() {
                if section.name() != Ok("pck") { continue; }
                let Some((offset, _)) = section.file_range() else { continue };
                // The section may start a few bytes before the header (alignment).
                for at in offset as usize..(offset as usize + 8).min(data.len()) {
                    if data[at..].starts_with(MAGIC) {
                        return Some(at);
                    }
                }
            }
        }
    }
    let len = data.len();
    if len >= 16 && &data[len - 4..] == MAGIC {
        let size = usize::try_from(u64_at(data, len - 12)?).ok()?;
        let start = len.checked_sub(12)?.checked_sub(size)?;
        if data[start..].starts_with(MAGIC) {
            return Some(start);
        }
    }
    None
}

/// Reads the pack header and directory at `start`.
pub(crate) fn open(data: &[u8], start: usize, key: Option<&Key>) -> Option<Opened> {
    let s = start;
    if !data.get(s..)?.starts_with(MAGIC) { return None; }
    let format = u32_at(data, s + 4)?;
    let engine = (u32_at(data, s + 8)?, u32_at(data, s + 12)?);
    let (flags, file_base, dir) = match format {
        // Godot 3: no flags, offsets from the start of the file.
        1 => (0, 0u64, s + 20 + 64),
        2 => {
            let flags = u32_at(data, s + 20)?;
            let base = u64_at(data, s + 24)?;
            let base = if flags & REL_FILEBASE != 0 { base.checked_add(s as u64)? } else { base };
            (flags, base, s + 32 + 64)
        }
        3 | 4 => {
            let flags = u32_at(data, s + 20)?;
            let base = u64_at(data, s + 24)?.checked_add(s as u64)?;
            let dir = usize::try_from(u64_at(data, s + 32)?.checked_add(s as u64)?).ok()?;
            (flags, base, dir)
        }
        _ => return None,
    };
    let count = u32_at(data, dir)?;
    if count > MAX_ENTRIES { return None; }
    let decrypted;
    let listing: &[u8] = if flags & DIR_ENCRYPTED != 0 {
        let Some(key) = key else { return Some(Opened::NeedsKey) };
        match decrypt(data.get(dir + 4..)?, key) {
            Some((plain, _)) => { decrypted = plain; &decrypted }
            None => return Some(Opened::NeedsKey),
        }
    } else {
        data.get(dir + 4..)?
    };
    let sparse = flags & SPARSE_BUNDLE != 0;
    // Sparse bundles keep their files outside the pack: no bounds to check.
    let file_len = if sparse { u64::MAX } else { data.len() as u64 };
    let entries = directory(listing, count, format, file_base, file_len)?;
    Some(Opened::Pack(Pack { format, engine, sparse, entries }))
}

fn directory(b: &[u8], count: u32, format: u32, base: u64, file_len: u64) -> Option<Vec<Entry>> {
    let mut entries = Vec::with_capacity(count.min(1 << 16) as usize);
    let mut at = 0usize;
    for _ in 0..count {
        let len = u32_at(b, at)?;
        if len > MAX_PATH { return None; }
        let raw = b.get(at + 4..at + 4 + len as usize)?;
        at += 4 + len as usize;
        let offset = u64_at(b, at)?.checked_add(base)?;
        let size = u64_at(b, at + 8)?;
        at += 16 + 16; // offset, size, md5
        let flags = if format >= 2 {
            at += 4;
            u32_at(b, at - 4)?
        } else {
            0
        };
        let end = raw.iter().position(|&c| c == 0).unwrap_or(raw.len());
        let path = std::str::from_utf8(&raw[..end]).ok()?;
        if flags & FILE_REMOVAL != 0 { continue; }
        let encrypted = flags & FILE_ENCRYPTED != 0;
        // The directory holds the plain size; an encrypted entry is stored as
        // a 40-byte header plus the data padded to 16 bytes.
        let stored = if encrypted { size.checked_add(15)? & !15 } else { size };
        let stored = if encrypted { stored.checked_add(40)? } else { stored };
        if offset.checked_add(stored)? > file_len { return None; }
        entries.push(Entry {
            path: path.strip_prefix("res://").unwrap_or(path).to_string(),
            offset,
            size,
            encrypted,
        });
    }
    Some(entries)
}

impl Pack {
    /// The entry's contents, decrypted when needed (None without a valid key).
    pub(crate) fn read<'a>(&self, data: &'a [u8], entry: &Entry, key: Option<&Key>)
        -> Option<std::borrow::Cow<'a, [u8]>> {
        if self.sparse { return None; }
        let start = usize::try_from(entry.offset).ok()?;
        let size = usize::try_from(entry.size).ok()?;
        if !entry.encrypted {
            return Some(data.get(start..start.checked_add(size)?)?.into());
        }
        // The block's own header gives its length; `size` is the plain size.
        let (plain, _) = decrypt(data.get(start..)?, key?)?;
        (plain.len() == size).then_some(plain.into())
    }

    pub(crate) fn find(&self, path: &str) -> Option<&Entry> {
        self.entries.iter().find(|e| e.path == path)
    }

    pub(crate) fn has_encrypted(&self) -> bool {
        self.entries.iter().any(|e| e.encrypted)
    }
}

/// An encrypted block: MD5 of the plain data, plain length, IV, then the
/// data padded to 16 bytes, AES-256-CFB128. Returns the plain data (checked
/// against its MD5) and the block's length.
pub(crate) fn decrypt(block: &[u8], key: &Key) -> Option<(Vec<u8>, usize)> {
    let md5: [u8; 16] = block.get(..16)?.try_into().ok()?;
    let len = usize::try_from(u64_at(block, 16)?).ok()?;
    let padded = len.checked_add(15)? & !15;
    let iv: [u8; 16] = block.get(24..40)?.try_into().ok()?;
    let data = block.get(40..40usize.checked_add(padded)?)?;
    let mut plain = cfb_decrypt(&aes::Aes256::new(key.into()), iv, data);
    plain.truncate(len);
    (md5_digest(&plain) == md5).then_some((plain, 40 + padded))
}

fn cfb_decrypt(cipher: &aes::Aes256, iv: [u8; 16], data: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(data.len());
    let mut feedback = aes::Block::from(iv);
    for chunk in data.chunks(16) {
        let mut stream = feedback;
        cipher.encrypt_block(&mut stream);
        out.extend(chunk.iter().zip(stream.iter()).map(|(c, k)| c ^ k));
        if chunk.len() == 16 {
            feedback.copy_from_slice(chunk);
        }
    }
    out
}

/// The key compiled into the executable (`script_encryption_key`, a writable
/// 32-byte array): every high-entropy window of its writable data sections is
/// tried against the pack's smallest encrypted block.
pub(crate) fn find_key(exe: &[u8], pack: &[u8], start: usize) -> Option<Key> {
    let (probe, directory) = probe_block(pack, start)?;
    let pe = object::File::parse(exe).ok()?;
    for section in pe.sections() {
        let writable_data = matches!(section.flags(), SectionFlags::Coff { characteristics }
            if characteristics.0 & object::pe::IMAGE_SCN_CNT_INITIALIZED_DATA.0 != 0
            && characteristics.0 & object::pe::IMAGE_SCN_MEM_WRITE.0 != 0
            && characteristics.0 & object::pe::IMAGE_SCN_MEM_EXECUTE.0 == 0);
        if !writable_data { continue; }
        let Ok(bytes) = section.data() else { continue };
        if let Some(key) = search_key(bytes, probe, directory) {
            return Some(key);
        }
    }
    None
}

/// The block that proves a key: the encrypted directory (true), else the
/// smallest encrypted file.
fn probe_block(data: &[u8], start: usize) -> Option<(&[u8], bool)> {
    let format = u32_at(data, start + 4)?;
    if format >= 2 && u32_at(data, start + 20)? & DIR_ENCRYPTED != 0 {
        let dir = if format == 2 {
            start + 32 + 64
        } else {
            usize::try_from(u64_at(data, start + 32)?.checked_add(start as u64)?).ok()?
        };
        return Some((data.get(dir + 4..)?, true));
    }
    let Some(Opened::Pack(pack)) = open(data, start, None) else { return None };
    // The directory size is the plain size; decrypt reads the block's length
    // from its header. An empty file has no data block to prove a key.
    let entry = pack.entries.iter().filter(|e| e.encrypted && e.size >= 1).min_by_key(|e| e.size)?;
    let at = usize::try_from(entry.offset).ok()?;
    Some((data.get(at..)?, false))
}

pub(crate) fn search_key(bytes: &[u8], probe: &[u8], directory: bool) -> Option<Key> {
    let iv: [u8; 16] = probe.get(24..40)?.try_into().ok()?;
    let first: [u8; 16] = if directory { probe.get(40..56)?.try_into().ok()? } else { [0; 16] };
    let mut seen = 0usize;
    for window in bytes.windows(32) {
        if !high_entropy(window) { continue; }
        let key: Key = window.try_into().ok()?;
        seen += 1;
        if seen > 1 << 20 { return None; }
        if directory {
            // A directory starts with the first path's length: decrypt one block first.
            let cipher = aes::Aes256::new(&key.into());
            let mut stream = aes::Block::from(iv);
            cipher.encrypt_block(&mut stream);
            let path_len = u32::from_le_bytes(std::array::from_fn(|i| first[i] ^ stream[i]));
            if path_len == 0 || path_len > MAX_PATH { continue; }
        }
        if decrypt(probe, &key).is_some() {
            return Some(key);
        }
    }
    None
}

fn high_entropy(w: &[u8]) -> bool {
    let mut seen = [0u64; 4];
    let mut distinct = 0;
    for &b in w {
        let (word, bit) = ((b >> 6) as usize, 1u64 << (b & 63));
        if seen[word] & bit == 0 {
            seen[word] |= bit;
            distinct += 1;
        }
    }
    distinct >= 20
}

/// The pack a Godot executable loads, in the engine's order: the one embedded
/// in the executable, else `<exe stem>.pck` beside it, else `<exe name>.pck`.
fn main_pack(exe: &std::path::Path) -> Option<(std::path::PathBuf, memmap2::Mmap, usize)> {
    let mut appended = exe.as_os_str().to_owned();
    appended.push(".pck");
    [exe.to_path_buf(), exe.with_extension("pck"), appended.into()].into_iter().find_map(|path| {
        let data = map(&path)?;
        let start = pack_start(&data)?;
        Some((path, data, start))
    })
}

fn map(path: &std::path::Path) -> Option<memmap2::Mmap> {
    let file = std::fs::File::open(path).ok()?;
    // SAFETY: read-only map of a game file we never write.
    unsafe { memmap2::Mmap::map(&file) }.ok()
}

/// True when `exe` is a Godot game: a pack beside it or inside it.
pub(crate) fn is_game(exe: &std::path::Path) -> bool {
    main_pack(exe).is_some()
}

/// The graphics API the game's project settings select. None when the pack
/// or its settings cannot be read.
pub(crate) fn graphics_apis(exe: &std::path::Path) -> Option<crate::pe::ApiSet> {
    use crate::pe::ApiSet;
    let (_, data, start) = main_pack(exe)?;
    let mut key = None;
    let pack = match open(&data, start, None)? {
        Opened::Pack(pack) => pack,
        Opened::NeedsKey => {
            key = cached_key(exe, &data, start);
            match open(&data, start, key.as_ref())? {
                Opened::Pack(pack) => pack,
                Opened::NeedsKey => return None,
            }
        }
    };
    let settings = match pack.find("project.binary") {
        Some(entry) => {
            if entry.encrypted && key.is_none() {
                key = cached_key(exe, &data, start);
            }
            pack.read(&data, entry, key.as_ref())?.into_owned()
        }
        None => Vec::new(), // every setting at its default
    };
    Some(ApiSet(match renderer(pack.engine, &settings) {
        Renderer::Vulkan => ApiSet::VULKAN,
        Renderer::D3d12 => ApiSet::D3D12,
        Renderer::OpenGl { angle: false } => ApiSet::OPENGL,
        // ANGLE draws OpenGL through Direct3D 11.
        Renderer::OpenGl { angle: true } => ApiSet::OPENGL | ApiSet::D3D11,
    }))
}

/// The key of `exe` for the pack in `pack` at `start`, searched once per
/// executable build (path, size and modification time) and process.
pub(crate) fn cached_key(exe: &std::path::Path, pack: &[u8], start: usize) -> Option<Key> {
    use std::collections::HashMap;
    use std::sync::{Mutex, OnceLock};
    use std::sync::Arc;
    type Id = (std::path::PathBuf, u64, Option<std::time::SystemTime>);
    type Slot = Arc<Mutex<Option<Option<Key>>>>;
    static KEYS: OnceLock<Mutex<HashMap<Id, Slot>>> = OnceLock::new();
    let meta = std::fs::metadata(exe).ok()?;
    let id = (exe.to_path_buf(), meta.len(), meta.modified().ok());
    let slot = KEYS.get_or_init(Default::default).lock().ok()?.entry(id).or_default().clone();
    // One search per executable at a time: other threads wait for its result.
    let mut cached = slot.lock().ok()?;
    if let Some(key) = *cached {
        return key;
    }
    let key = map(exe).and_then(|exe_data| find_key(&exe_data, pack, start));
    // A miss is only remembered when the search could have found it.
    if key.is_some() || probe_block(pack, start).is_some() {
        *cached = Some(key);
    }
    key
}

/// The renderer the project selects (project.binary, ECFG format).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Renderer {
    Vulkan,
    D3d12,
    /// Compatibility renderer; `angle` when it may run on ANGLE (Direct3D 11).
    OpenGl { angle: bool },
}

pub(crate) fn renderer(engine: (u32, u32), settings: &[u8]) -> Renderer {
    if engine.0 < 4 {
        return Renderer::OpenGl { angle: false }; // GLES3/GLES2
    }
    let method = setting(settings, "rendering/renderer/rendering_method");
    if method.as_deref() == Some("gl_compatibility") {
        let driver = setting(settings, "rendering/gl_compatibility/driver.windows")
            .or_else(|| setting(settings, "rendering/gl_compatibility/driver"));
        // Godot 4.3+ falls back to ANGLE on GPUs without OpenGL 3.3 unless told not to.
        let fallback = bool_setting(settings, "rendering/gl_compatibility/fallback_to_angle")
            .unwrap_or(engine >= (4, 3));
        return Renderer::OpenGl { angle: driver.as_deref() == Some("opengl3_angle") || fallback };
    }
    let driver = setting(settings, "rendering/rendering_device/driver.windows")
        .or_else(|| setting(settings, "rendering/rendering_device/driver"));
    match driver.as_deref() {
        Some("d3d12") => Renderer::D3d12,
        _ => Renderer::Vulkan,
    }
}

/// A string project setting from project.binary.
fn setting(b: &[u8], name: &str) -> Option<String> {
    let value = raw_setting(b, name)?;
    // Variant: type 4 (STRING) in the low byte, then a length-prefixed UTF-8 string.
    if u32_at(value, 0)? & 0xFF != 4 { return None; }
    let slen = u32_at(value, 4)? as usize;
    std::str::from_utf8(value.get(8..8 + slen)?).ok().map(str::to_string)
}

/// A boolean project setting (Variant type 1, then a 32-bit value).
fn bool_setting(b: &[u8], name: &str) -> Option<bool> {
    let value = raw_setting(b, name)?;
    if u32_at(value, 0)? & 0xFF != 1 { return None; }
    Some(u32_at(value, 4)? != 0)
}

/// A project setting's encoded Variant.
fn raw_setting<'a>(b: &'a [u8], name: &str) -> Option<&'a [u8]> {
    if !b.starts_with(b"ECFG") { return None; }
    let count = u32_at(b, 4)?;
    let mut at = 8usize;
    for _ in 0..count.min(MAX_ENTRIES) {
        let len = u32_at(b, at)? as usize;
        let key = b.get(at + 4..at + 4 + len)?;
        at += 4 + len;
        let vlen = u32_at(b, at)? as usize;
        let value = b.get(at + 4..at + 4 + vlen)?;
        at += 4 + vlen;
        let key_end = key.iter().position(|&c| c == 0).unwrap_or(key.len());
        if &key[..key_end] == name.as_bytes() {
            return Some(value);
        }
    }
    None
}

/// Kind of shader code in a baked container.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Code {
    Spirv,
    Dxil,
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub(crate) struct Baked {
    pub containers: u64,
    pub shaders: u64,
    /// Shader stages that could not be decoded (or are for another platform).
    pub failed: u64,
}

const CONTAINER_MAGIC: &[u8; 4] = b"GRSC";
const FORMAT_VULKAN: u32 = 0x4356_5053; // "SPVC"
const FORMAT_D3D12: u32 = 0x4344_3344; // "D3DC"
const FLAG_ZSTD: u32 = 0x1;
const FLAG_SMOLV: u32 = 0x1_0000;

/// A shader cache file (`GDSC`): every variant's container. None when the
/// bytes are not one.
pub(crate) fn shader_cache(b: &[u8], mut on_code: impl FnMut(Code, &[u8])) -> Option<Baked> {
    if !b.starts_with(b"GDSC") { return None; }
    let variants = u32_at(b, 8)?;
    let mut baked = Baked::default();
    let mut at = 12usize;
    for _ in 0..variants {
        let Some(size) = u32_at(b, at) else { break };
        let Some(bytes) = b.get(at + 4..at + 4 + size as usize) else { break };
        at += 4 + size as usize;
        if size > 0 {
            container(bytes, &mut baked, &mut on_code);
        }
    }
    Some(baked)
}

/// One `GRSC` container. Reflection data sits between the header and the
/// shaders and its layout changes between versions and drivers, so shader
/// headers are found by shape and confirmed by decoding their code.
fn container(b: &[u8], baked: &mut Baked, on_code: &mut impl FnMut(Code, &[u8])) {
    if !b.starts_with(CONTAINER_MAGIC) { return; }
    let (Some(format), Some(count)) = (u32_at(b, 8), u32_at(b, 16)) else { return };
    baked.containers += 1;
    let code = match format {
        FORMAT_VULKAN => Code::Spirv,
        FORMAT_D3D12 => Code::Dxil,
        _ => {
            baked.failed += u64::from(count);
            return;
        }
    };
    let mut decoded = Vec::new();
    let mut found = 0u32;
    let mut at = 20usize;
    while found < count && at + 16 <= b.len() {
        match shader_at(b, at, code, &mut decoded) {
            Some(next) => {
                on_code(code, &decoded);
                found += 1;
                at = next;
            }
            None => at += 4,
        }
    }
    baked.shaders += u64::from(found);
    baked.failed += u64::from(count - found);
}

/// A shader header at `at` (stage, compressed size, flags, decompressed size)
/// whose code decodes; returns the offset after it.
fn shader_at(b: &[u8], at: usize, code: Code, out: &mut Vec<u8>) -> Option<usize> {
    let stage = u32_at(b, at)?;
    let compressed = u32_at(b, at + 4)? as usize;
    let flags = u32_at(b, at + 8)?;
    let size = u32_at(b, at + 12)? as usize;
    if stage > 9 || compressed < 16 || flags & !(FLAG_ZSTD | FLAG_SMOLV) != 0 || size > MAX_DECODED {
        return None;
    }
    let payload = b.get(at + 16..(at + 16).checked_add(compressed)?)?;
    let mut zstd_out = Vec::new();
    let stored = if flags & FLAG_ZSTD != 0 {
        if !payload.starts_with(&[0x28, 0xB5, 0x2F, 0xFD]) { return None; }
        let mut decoder = ruzstd::decoding::StreamingDecoder::new(payload).ok()?;
        use std::io::Read;
        (&mut decoder).take(size as u64 + 1).read_to_end(&mut zstd_out).ok()?;
        if zstd_out.len() != size { return None; }
        &zstd_out[..]
    } else {
        payload
    };
    out.clear();
    if flags & FLAG_SMOLV != 0 {
        crate::unity::smolv::decode(stored, false, out)?;
    } else {
        out.extend_from_slice(stored);
    }
    let valid = match code {
        Code::Spirv => out.len() % 4 == 0 && out.starts_with(&0x0723_0203u32.to_le_bytes()),
        Code::Dxil => out.starts_with(b"DXBC"),
    };
    valid.then(|| (at + 16 + compressed + 3) & !3)
}

/// MD5 (RFC 1321), used only to confirm a decryption key.
pub(crate) fn md5_digest(data: &[u8]) -> [u8; 16] {
    const S: [u32; 64] = [
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
    ];
    const K: [u32; 64] = [
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
    ];
    let mut h: [u32; 4] = [0x6745_2301, 0xefcd_ab89, 0x98ba_dcfe, 0x1032_5476];
    // Whole blocks straight from the input, then the padded tail (one or two blocks).
    let whole = data.len() & !63;
    let mut tail = data[whole..].to_vec();
    tail.push(0x80);
    while tail.len() % 64 != 56 { tail.push(0); }
    tail.extend_from_slice(&((data.len() as u64).wrapping_mul(8)).to_le_bytes());
    for block in data[..whole].chunks_exact(64).chain(tail.chunks_exact(64)) {
        let m: [u32; 16] = std::array::from_fn(|i| u32::from_le_bytes(block[i * 4..i * 4 + 4].try_into().unwrap()));
        let [mut a, mut b, mut c, mut d] = h;
        for i in 0..64 {
            let (f, g) = match i / 16 {
                0 => ((b & c) | (!b & d), i),
                1 => ((d & b) | (!d & c), (5 * i + 1) % 16),
                2 => (b ^ c ^ d, (3 * i + 5) % 16),
                _ => (c ^ (b | !d), (7 * i) % 16),
            };
            let f = f.wrapping_add(a).wrapping_add(K[i]).wrapping_add(m[g]);
            a = d;
            d = c;
            c = b;
            b = b.wrapping_add(f.rotate_left(S[i]));
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
    }
    let mut out = [0u8; 16];
    for (i, v) in h.iter().enumerate() {
        out[i * 4..i * 4 + 4].copy_from_slice(&v.to_le_bytes());
    }
    out
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    fn cfb_encrypt(key: &Key, iv: [u8; 16], plain: &[u8]) -> Vec<u8> {
        let cipher = aes::Aes256::new(key.into());
        let mut padded = plain.to_vec();
        padded.resize((plain.len() + 15) & !15, 0);
        let mut out = Vec::new();
        let mut feedback = aes::Block::from(iv);
        for chunk in padded.chunks(16) {
            let mut stream = feedback;
            cipher.encrypt_block(&mut stream);
            let c: Vec<u8> = chunk.iter().zip(stream.iter()).map(|(p, k)| p ^ k).collect();
            feedback.copy_from_slice(&c);
            out.extend(c);
        }
        out
    }

    fn encrypted_block(key: &Key, plain: &[u8]) -> Vec<u8> {
        let iv = [7u8; 16];
        let mut b = md5_digest(plain).to_vec();
        b.extend((plain.len() as u64).to_le_bytes());
        b.extend(iv);
        b.extend(cfb_encrypt(key, iv, plain));
        b
    }

    pub(crate) fn test_key() -> Key {
        std::array::from_fn(|i| (i as u8).wrapping_mul(37).wrapping_add(11))
    }

    /// A format-3 pack with `files`, optionally encrypting the directory and
    /// the files whose flag is set.
    pub(crate) fn pack(files: &[(&str, &[u8], bool)], key: Option<&Key>, encrypt_dir: bool) -> Vec<u8> {
        let mut out = Vec::new();
        out.extend(MAGIC);
        out.extend(3u32.to_le_bytes());
        out.extend(4u32.to_le_bytes());
        out.extend(5u32.to_le_bytes());
        out.extend(0u32.to_le_bytes());
        let flags = REL_FILEBASE | if encrypt_dir { DIR_ENCRYPTED } else { 0 };
        out.extend(flags.to_le_bytes());
        let file_base_at = out.len();
        out.extend(0u64.to_le_bytes());
        let dir_at = out.len();
        out.extend(0u64.to_le_bytes());
        out.extend([0u8; 64]);
        let base = out.len();
        out[file_base_at..file_base_at + 8].copy_from_slice(&(base as u64).to_le_bytes());
        let mut listing = Vec::new();
        for (path, bytes, encrypted) in files {
            let stored = if *encrypted { encrypted_block(key.unwrap(), bytes) } else { bytes.to_vec() };
            let ofs = (out.len() - base) as u64;
            out.extend(&stored);
            // Like the engine's exporter: the directory holds the plain size.
            let mut name = format!("res://{path}").into_bytes();
            name.resize((name.len() + 3) & !3, 0);
            listing.extend((name.len() as u32).to_le_bytes());
            listing.extend(name);
            listing.extend(ofs.to_le_bytes());
            listing.extend((bytes.len() as u64).to_le_bytes());
            listing.extend([0u8; 16]);
            listing.extend(u32::from(*encrypted).to_le_bytes());
        }
        let dir = out.len() as u64;
        out[dir_at..dir_at + 8].copy_from_slice(&dir.to_le_bytes());
        out.extend((files.len() as u32).to_le_bytes());
        if encrypt_dir {
            out.extend(encrypted_block(key.unwrap(), &listing));
        } else {
            out.extend(listing);
        }
        out
    }

    pub(crate) fn spirv() -> Vec<u8> {
        let words = [0x0723_0203u32, 0x0001_0000, 0, 8, 0, 0x0002_0011, 1, 0x0003_000E];
        words.iter().flat_map(|w| w.to_le_bytes()).collect()
    }

    pub(crate) fn baked_cache(format: u32, codes: &[Vec<u8>], zstd: bool) -> Vec<u8> {
        let mut c = Vec::new();
        c.extend(CONTAINER_MAGIC);
        c.extend(2u32.to_le_bytes());
        c.extend(format.to_le_bytes());
        c.extend(1u32.to_le_bytes());
        c.extend((codes.len() as u32).to_le_bytes());
        // Reflection data of an unknown layout, including a decoy header shape.
        c.extend([0u8; 52]);
        c.extend([1, 0, 0, 0, 32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
        for (stage, code) in codes.iter().enumerate() {
            let (stored, flags) = if zstd {
                (ruzstd::encoding::compress_to_vec(&code[..], ruzstd::encoding::CompressionLevel::Fastest), FLAG_ZSTD)
            } else {
                (code.clone(), 0)
            };
            c.extend((stage as u32).to_le_bytes());
            c.extend((stored.len() as u32).to_le_bytes());
            c.extend(flags.to_le_bytes());
            c.extend((if zstd { code.len() as u32 } else { 0 }).to_le_bytes());
            c.extend(&stored);
            while c.len() % 4 != 0 { c.push(0); }
        }
        let mut f = b"GDSC".to_vec();
        f.extend(4u32.to_le_bytes());
        f.extend(2u32.to_le_bytes());
        f.extend(0u32.to_le_bytes()); // a variant the bake left out
        f.extend((c.len() as u32).to_le_bytes());
        f.extend(c);
        f
    }

    #[test]
    fn md5_matches_rfc_vectors() {
        let hex = |d: [u8; 16]| d.iter().map(|b| format!("{b:02x}")).collect::<String>();
        assert_eq!(hex(md5_digest(b"")), "d41d8cd98f00b204e9800998ecf8427e");
        assert_eq!(hex(md5_digest(b"abc")), "900150983cd24fb0d6963f7d28e17f72");
        assert_eq!(hex(md5_digest(&[b'a'; 1000])), "cabe45dcc9ae5b66ba86600cca6b8ba8");
        // A whole last block, and a tail that pads into a second block.
        assert_eq!(hex(md5_digest(&[b'a'; 64])), "014842d480b571495a4a0363793f7367");
        assert_eq!(hex(md5_digest(&[b'a'; 120])), "5f61c0ccad4cac44c75ff505e1f1e537");
    }

    #[test]
    fn reads_plain_and_appended_packs() {
        let p = pack(&[("project.binary", b"ECFG\0\0\0\0", false), ("a/b.txt", b"hello", false)], None, false);
        let Some(Opened::Pack(pk)) = open(&p, pack_start(&p).unwrap(), None) else { panic!() };
        assert_eq!(pk.engine, (4, 5));
        let e = pk.find("a/b.txt").unwrap();
        assert_eq!(&*pk.read(&p, e, None).unwrap(), b"hello");

        // Appended to an executable: offsets are relative to the pack.
        let mut exe = vec![0xCCu8; 1000];
        exe.extend(&p);
        exe.extend((p.len() as u64).to_le_bytes());
        exe.extend(MAGIC);
        let start = pack_start(&exe).unwrap();
        assert_eq!(start, 1000);
        let Some(Opened::Pack(pk)) = open(&exe, start, None) else { panic!() };
        assert_eq!(&*pk.read(&exe, pk.find("a/b.txt").unwrap(), None).unwrap(), b"hello");
    }

    #[test]
    fn finds_the_key_and_reads_encrypted_packs() {
        let key = test_key();
        let p = pack(&[("secret.gd", b"extends Node\n", true)], Some(&key), true);
        let start = pack_start(&p).unwrap();
        assert_eq!(open(&p, start, None), Some(Opened::NeedsKey));
        let mut wrong = key;
        wrong[0] ^= 1;
        assert_eq!(open(&p, start, Some(&wrong)), Some(Opened::NeedsKey));

        // The key among other data of a writable section.
        let mut data: Vec<u8> = (0..4096u32).map(|i| (i * 7 % 13) as u8).collect();
        data.extend((0..64u32).map(|i| (i * 131 + 17) as u8));
        data.extend(key);
        data.extend([0u8; 100]);
        let (probe, directory) = probe_block(&p, start).unwrap();
        assert!(directory);
        assert_eq!(search_key(&data, probe, directory), Some(key));
        // Files encrypted, directory plain: the smallest file proves the key.
        let files = pack(&[("big.gd", &[b'x'; 300], true), ("small.gd", b"pass\n", true)], Some(&key), false);
        let (probe, directory) = probe_block(&files, 0).unwrap();
        assert!(!directory && u64_at(probe, 16) == Some(5));
        assert_eq!(search_key(&data, probe, directory), Some(key));
        // The directory holds plain sizes; blocks are longer (header, padding).
        let Some(Opened::Pack(pk)) = open(&files, 0, None) else { panic!() };
        assert_eq!(pk.find("big.gd").unwrap().size, 300);
        assert_eq!(&*pk.read(&files, pk.find("big.gd").unwrap(), Some(&key)).unwrap(), &[b'x'; 300][..]);
        assert_eq!(&*pk.read(&files, pk.find("small.gd").unwrap(), Some(&key)).unwrap(), b"pass\n");

        let Some(Opened::Pack(pk)) = open(&p, start, Some(&key)) else { panic!() };
        let e = pk.find("secret.gd").unwrap();
        assert!(e.encrypted);
        assert_eq!(pk.read(&p, e, None), None);
        assert_eq!(&*pk.read(&p, e, Some(&key)).unwrap(), b"extends Node\n");
    }

    #[test]
    fn reads_the_renderer_from_project_settings() {
        fn binary(entries: &[(&str, &str)]) -> Vec<u8> {
            let mut b = b"ECFG".to_vec();
            b.extend((entries.len() as u32).to_le_bytes());
            for (k, v) in entries {
                b.extend((k.len() as u32).to_le_bytes());
                b.extend(k.as_bytes());
                let mut value = 4u32.to_le_bytes().to_vec();
                value.extend((v.len() as u32).to_le_bytes());
                value.extend(v.as_bytes());
                while value.len() % 4 != 0 { value.push(0); }
                b.extend((value.len() as u32).to_le_bytes());
                b.extend(value);
            }
            b
        }
        assert_eq!(renderer((4, 3), &binary(&[])), Renderer::Vulkan);
        assert_eq!(renderer((4, 3), &binary(&[("rendering/rendering_device/driver.windows", "d3d12")])), Renderer::D3d12);
        assert_eq!(renderer((4, 3), &binary(&[("application/config/name", "x"),
            ("rendering/renderer/rendering_method", "gl_compatibility")])), Renderer::OpenGl { angle: true });
        assert_eq!(renderer((4, 2), &binary(&[("rendering/renderer/rendering_method", "gl_compatibility")])),
            Renderer::OpenGl { angle: false });
        assert_eq!(renderer((4, 2), &binary(&[("rendering/renderer/rendering_method", "gl_compatibility"),
            ("rendering/gl_compatibility/driver.windows", "opengl3_angle")])), Renderer::OpenGl { angle: true });
        assert_eq!(renderer((3, 5), &binary(&[])), Renderer::OpenGl { angle: false });
    }

    #[test]
    fn decodes_baked_shader_caches() {
        let code = spirv();
        for zstd in [false, true] {
            let cache = baked_cache(FORMAT_VULKAN, &[code.clone(), code.clone()], zstd);
            let mut seen = Vec::new();
            let baked = shader_cache(&cache, |kind, bytes| seen.push((kind, bytes.to_vec()))).unwrap();
            assert_eq!(baked, Baked { containers: 1, shaders: 2, failed: 0 });
            assert_eq!(seen, vec![(Code::Spirv, code.clone()), (Code::Spirv, code.clone())]);
        }
        let mut dxil = b"DXBC".to_vec();
        dxil.extend([0u8; 60]);
        let cache = baked_cache(FORMAT_D3D12, &[dxil.clone()], true);
        let mut seen = Vec::new();
        assert_eq!(shader_cache(&cache, |kind, bytes| seen.push((kind, bytes.to_vec()))).unwrap().shaders, 1);
        assert_eq!(seen, vec![(Code::Dxil, dxil)]);
        // Metal or an unknown format: counted as not decoded.
        let cache = baked_cache(0x1234, &[code], false);
        assert_eq!(shader_cache(&cache, |_, _| ()).unwrap(), Baked { containers: 1, shaders: 0, failed: 1 });
    }
}
