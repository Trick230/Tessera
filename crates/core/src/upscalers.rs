// SPDX-License-Identifier: GPL-3.0-or-later
//! Q1: the upscaler DLLs a game ships (DLSS, XeSS, FidelityFX FSR 3.1+), swapped for current
//! official ones. The originals stay beside them as `<name>.tessera-orig` and files added next to
//! them are listed in `tessera-upscalers.txt` in that folder, so [`restore`] puts the folder back
//! exactly. The official files are downloaded once by the app (pinned URL and SHA-256) into
//! `%LOCALAPPDATA%\Tessera\upscalers`; nothing here runs while the game does.

use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use walkdir::WalkDir;

/// Suffix of a swapped original.
pub const ORIG_SUFFIX: &str = ".tessera-orig";
/// Per folder: the files Tessera added beside a swapped one (one name per line).
pub const ADDED_LIST: &str = "tessera-upscalers.txt";

/// An official file: where it comes from and what it must hash to.
#[derive(Debug, Clone, Copy)]
pub struct Download {
    /// Name in the download cache (and the name it takes in a game unless a swap renames it).
    pub name: &'static str,
    pub url: &'static str,
    pub sha256: &'static str,
    /// For a file inside a zip: its path in the archive.
    pub in_zip: Option<&'static str>,
}

const XESS_ZIP: &str = "https://github.com/intel/xess/releases/download/v3.0.2/XeSS_SDK_3.0.2.zip";
const XESS_ZIP_SHA256: &str = "88b8a373f30e33f3558a77a93e634f11b8132fc3047ea1a8edeead32b8471990";

macro_rules! dlss {
    ($name:literal, $sha:literal) => {
        Download {
            name: $name,
            url: concat!("https://raw.githubusercontent.com/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/", $name),
            sha256: $sha,
            in_zip: None,
        }
    };
}
macro_rules! ffx {
    ($name:literal, $sha:literal) => {
        Download {
            name: $name,
            url: concat!(
                "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/v2.4.0/Kits/FidelityFX/signedbin/",
                $name
            ),
            sha256: $sha,
            in_zip: None,
        }
    };
}
macro_rules! xess {
    ($name:literal) => {
        Download { name: $name, url: XESS_ZIP, sha256: XESS_ZIP_SHA256, in_zip: Some(concat!("bin/", $name)) }
    };
}

/// Every official file Tessera can put in a game.
pub const DOWNLOADS: &[Download] = &[
    dlss!("nvngx_dlss.dll", "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e"),
    dlss!("nvngx_dlssd.dll", "b49435ae346f227feafe7bbe937d88277ea0ee7323975ec06488f377fdb46cee"),
    dlss!("nvngx_dlssg.dll", "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7"),
    xess!("libxess.dll"),
    xess!("libxess_dx11.dll"),
    xess!("libxess_fg.dll"),
    xess!("libxell.dll"),
    ffx!("amd_fidelityfx_loader_dx12.dll", "e2191d3c0828be45eb8affd4e3ec0378f2293adc345b772a7170edcf3b021ecb"),
    ffx!("amd_fidelityfx_upscaler_dx12.dll", "aad4fccccb29084a655f9a4f9f613bd22c8c03fb4a0f8840148cc6543b4ccace"),
    ffx!("amd_fidelityfx_framegeneration_dx12.dll", "e6843252f58b0341a0d80f6a20bc0d840643ee95bc48c22cac08745344577bb6"),
    ffx!("amd_fidelityfx_loader_vk.dll", "38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9"),
    ffx!("amd_fidelityfx_upscaler_vk.dll", "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7"),
    ffx!("amd_fidelityfx_framegeneration_vk.dll", "d002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4"),
];

/// Upscaler family, for the app's labels.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Family {
    Dlss,
    Xess,
    Fsr,
}

/// A DLL a game ships and what replaces it: `(name in the game folder, download)`. The first
/// entry replaces the game's file; the others are added beside it.
struct Rule {
    game_file: &'static str,
    family: Family,
    files: &'static [(&'static str, &'static str)],
}

const RULES: &[Rule] = &[
    Rule { game_file: "nvngx_dlss.dll", family: Family::Dlss, files: &[("nvngx_dlss.dll", "nvngx_dlss.dll")] },
    Rule { game_file: "nvngx_dlssd.dll", family: Family::Dlss, files: &[("nvngx_dlssd.dll", "nvngx_dlssd.dll")] },
    Rule { game_file: "nvngx_dlssg.dll", family: Family::Dlss, files: &[("nvngx_dlssg.dll", "nvngx_dlssg.dll")] },
    Rule { game_file: "libxess.dll", family: Family::Xess, files: &[("libxess.dll", "libxess.dll")] },
    Rule { game_file: "libxess_dx11.dll", family: Family::Xess, files: &[("libxess_dx11.dll", "libxess_dx11.dll")] },
    Rule { game_file: "libxess_fg.dll", family: Family::Xess, files: &[("libxess_fg.dll", "libxess_fg.dll")] },
    Rule { game_file: "libxell.dll", family: Family::Xess, files: &[("libxell.dll", "libxell.dll")] },
    // FSR 3.1's single DLL: SDK 2's loader under its name finds the upscaler and frame generation
    // DLLs beside it (the FidelityFX API is versioned for exactly this swap).
    Rule {
        game_file: "amd_fidelityfx_dx12.dll",
        family: Family::Fsr,
        files: &[
            ("amd_fidelityfx_dx12.dll", "amd_fidelityfx_loader_dx12.dll"),
            ("amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll"),
            ("amd_fidelityfx_framegeneration_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll"),
        ],
    },
    Rule {
        game_file: "amd_fidelityfx_vk.dll",
        family: Family::Fsr,
        files: &[
            ("amd_fidelityfx_vk.dll", "amd_fidelityfx_loader_vk.dll"),
            ("amd_fidelityfx_upscaler_vk.dll", "amd_fidelityfx_upscaler_vk.dll"),
            ("amd_fidelityfx_framegeneration_vk.dll", "amd_fidelityfx_framegeneration_vk.dll"),
        ],
    },
    // Games already on SDK 2: each file by its own name.
    Rule { game_file: "amd_fidelityfx_loader_dx12.dll", family: Family::Fsr, files: &[("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_loader_dx12.dll")] },
    Rule { game_file: "amd_fidelityfx_upscaler_dx12.dll", family: Family::Fsr, files: &[("amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll")] },
    Rule { game_file: "amd_fidelityfx_framegeneration_dx12.dll", family: Family::Fsr, files: &[("amd_fidelityfx_framegeneration_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll")] },
    Rule { game_file: "amd_fidelityfx_loader_vk.dll", family: Family::Fsr, files: &[("amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_loader_vk.dll")] },
    Rule { game_file: "amd_fidelityfx_upscaler_vk.dll", family: Family::Fsr, files: &[("amd_fidelityfx_upscaler_vk.dll", "amd_fidelityfx_upscaler_vk.dll")] },
    Rule { game_file: "amd_fidelityfx_framegeneration_vk.dll", family: Family::Fsr, files: &[("amd_fidelityfx_framegeneration_vk.dll", "amd_fidelityfx_framegeneration_vk.dll")] },
];

fn rule(file_name: &str) -> Option<&'static Rule> {
    RULES.iter().find(|r| r.game_file.eq_ignore_ascii_case(file_name))
}

fn download(name: &str) -> &'static Download {
    DOWNLOADS.iter().find(|d| d.name == name).expect("every rule names a known download")
}

/// An upscaler DLL found in a game.
#[derive(Debug, Clone)]
pub struct Found {
    pub path: PathBuf,
    pub family: Family,
    /// File version of the DLL there now.
    pub version: Option<[u16; 4]>,
    /// Version of the original when Tessera swapped it.
    pub original_version: Option<[u16; 4]>,
}

impl Found {
    pub fn swapped(&self) -> bool {
        self.original_version.is_some() || orig_path(&self.path).is_file()
    }
}

fn orig_path(p: &Path) -> PathBuf {
    let mut s = p.as_os_str().to_owned();
    s.push(ORIG_SUFFIX);
    PathBuf::from(s)
}

/// The upscaler DLLs under the game's root. Files Tessera added beside a swapped one are not
/// listed on their own.
pub fn find(root: &Path) -> Vec<Found> {
    let mut out = Vec::new();
    for e in WalkDir::new(root).max_depth(10).into_iter().filter_entry(|e| !crate::paths::is_bulk_dir(e)).flatten() {
        if !e.file_type().is_file() {
            continue;
        }
        let name = e.file_name().to_string_lossy();
        let Some(r) = rule(&name) else { continue };
        let dir = e.path().parent().unwrap_or(root);
        if added(dir).iter().any(|a| a.eq_ignore_ascii_case(&name)) {
            continue;
        }
        let orig = orig_path(e.path());
        out.push(Found {
            path: e.path().to_path_buf(),
            family: r.family,
            version: file_version(e.path()),
            original_version: if orig.is_file() { file_version(&orig) } else { None },
        });
    }
    out.sort_by(|a, b| a.path.cmp(&b.path));
    out
}

fn added(dir: &Path) -> Vec<String> {
    fs::read_to_string(dir.join(ADDED_LIST))
        .map(|t| t.lines().map(str::trim).filter(|l| !l.is_empty()).map(str::to_owned).collect())
        .unwrap_or_default()
}

/// `VS_FIXEDFILEINFO.dwFileVersion` of a PE file, as `[major, minor, build, revision]`.
pub fn file_version(path: &Path) -> Option<[u16; 4]> {
    use object::{Object, ObjectSection};
    let file = fs::File::open(path).ok()?;
    // SAFETY: read-only mapping of a file this process does not modify.
    let map = unsafe { memmap2::Mmap::map(&file).ok()? };
    // Only the resource section is read (DLSS's DLL is ~60 MB).
    let pe = object::File::parse(&*map).ok()?;
    let rsrc = pe.section_by_name(".rsrc")?.data().ok()?;
    version_in(rsrc)
}

fn version_in(data: &[u8]) -> Option<[u16; 4]> {
    // "VS_VERSION_INFO" in UTF-16, then VS_FIXEDFILEINFO (signature 0xFEEF04BD) on a 4-byte boundary.
    let key: Vec<u8> = "VS_VERSION_INFO".encode_utf16().flat_map(|c| c.to_le_bytes()).collect();
    let mut from = 0;
    while let Some(i) = memchr::memmem::find(&data[from..], &key) {
        let at = from + i + key.len();
        let end = (at + 64).min(data.len());
        if let Some(j) = memchr::memmem::find(&data[at..end], &0xFEEF_04BDu32.to_le_bytes()) {
            let f = at + j;
            let u32_at = |o: usize| data.get(f + o..f + o + 4).map(|b| u32::from_le_bytes(b.try_into().unwrap()));
            let (ms, ls) = (u32_at(8)?, u32_at(12)?);
            return Some([(ms >> 16) as u16, ms as u16, (ls >> 16) as u16, ls as u16]);
        }
        from = at;
    }
    None
}

/// Folder of the download cache.
pub fn cache_dir() -> PathBuf {
    crate::paths::data_dir().join("upscalers")
}

/// FSR 4: the folder where a player may put an FSR 4 upscaler DLL of their own
/// (`amd_fidelityfx_upscaler_dx12.dll`, such as an INT8 build for cards without FP8). Tessera never
/// downloads or ships one; the layer loads it in place of the official upscaler DLL when present.
pub fn fsr4_dir() -> PathBuf {
    cache_dir().join("fsr4")
}

/// FSR 4: the player's own upscaler DLL in [`fsr4_dir`], if there is one.
pub fn own_fsr4() -> Option<PathBuf> {
    let p = fsr4_dir().join("amd_fidelityfx_upscaler_dx12.dll");
    p.is_file().then_some(p)
}

/// The cached official file, if it was downloaded and still hashes right.
pub fn cached(d: &Download) -> Option<PathBuf> {
    cached_in(&cache_dir(), d)
}

fn cached_in(cache: &Path, d: &Download) -> Option<PathBuf> {
    let p = cache.join(d.name);
    let ok = match d.in_zip {
        // A file from a zip is checked through the zip it came from, kept beside it.
        Some(_) => p.is_file() && sha256_file(&zip_path(cache, d)).is_some_and(|h| h == d.sha256),
        None => sha256_file(&p).is_some_and(|h| h == d.sha256),
    };
    ok.then_some(p)
}

fn zip_path(cache: &Path, d: &Download) -> PathBuf {
    cache.join(d.url.rsplit('/').next().unwrap_or("download.zip"))
}

/// Downloads what `wanted` needs that is not cached yet (Windows' own curl.exe, HTTPS), checking
/// each file's SHA-256. Runs in the app, never in the game.
pub fn fetch(wanted: &[&'static Download]) -> io::Result<()> {
    let cache = cache_dir();
    fs::create_dir_all(&cache)?;
    for d in wanted {
        if cached_in(&cache, d).is_some() {
            continue;
        }
        let target = match d.in_zip {
            Some(_) => zip_path(&cache, d),
            None => cache.join(d.name),
        };
        if sha256_file(&target).is_none_or(|h| h != d.sha256) {
            let tmp = target.with_extension("part");
            let status = std::process::Command::new("curl.exe")
                .args(["-sSfL", "--retry", "2", "-o"])
                .arg(&tmp)
                .arg(d.url)
                .status()?;
            if !status.success() {
                let _ = fs::remove_file(&tmp);
                return Err(io::Error::other(format!("download failed: {}", d.url)));
            }
            if sha256_file(&tmp).is_none_or(|h| h != d.sha256) {
                let _ = fs::remove_file(&tmp);
                return Err(io::Error::other(format!("{} does not match its pinned SHA-256", d.url)));
            }
            fs::rename(&tmp, &target)?;
        }
        if let Some(inner) = d.in_zip {
            let mut zip = zip::ZipArchive::new(fs::File::open(&target)?).map_err(io::Error::other)?;
            let mut f = zip.by_name(inner).map_err(io::Error::other)?;
            let out = cache.join(d.name);
            let tmp = out.with_extension("part");
            io::copy(&mut f, &mut fs::File::create(&tmp)?)?;
            fs::rename(&tmp, &out)?;
        }
    }
    Ok(())
}

fn sha256_file(p: &Path) -> Option<String> {
    use sha2::Digest;
    let mut h = sha2::Sha256::new();
    io::copy(&mut fs::File::open(p).ok()?, &mut h).ok()?;
    Some(h.finalize().iter().map(|b| format!("{b:02x}")).collect())
}

/// The downloads a swap of these DLLs needs.
pub fn needed(found: &[Found]) -> Vec<&'static Download> {
    let mut v: Vec<&'static Download> = Vec::new();
    for f in found {
        let Some(r) = f.path.file_name().and_then(|n| rule(&n.to_string_lossy())) else { continue };
        for (_, src) in r.files {
            let d = download(src);
            if !v.iter().any(|x| x.name == d.name) {
                v.push(d);
            }
        }
    }
    v
}

/// What [`swap`] did.
#[derive(Debug, Default)]
pub struct SwapReport {
    pub swapped: Vec<PathBuf>,
    /// Already as new as the official file (or newer): left alone.
    pub current: Vec<PathBuf>,
}

/// Swaps every DLL in `found` for its official file (which must be cached: [`fetch`] first).
/// A DLL that is already as new is left alone; one swapped before is updated in place, its
/// original kept. Call only with the game closed.
pub fn swap(found: &[Found]) -> io::Result<SwapReport> {
    swap_from(&cache_dir(), found)
}

fn swap_from(cache: &Path, found: &[Found]) -> io::Result<SwapReport> {
    let mut report = SwapReport::default();
    for f in found {
        let dir = f.path.parent().ok_or_else(|| io::Error::other("no folder"))?;
        let name = f.path.file_name().unwrap().to_string_lossy().into_owned();
        let r = rule(&name).ok_or_else(|| io::Error::other("not an upscaler DLL"))?;
        let main = cached_in(cache, download(r.files[0].1))
            .ok_or_else(|| io::Error::other(format!("{} is not downloaded", r.files[0].1)))?;
        // FSR 3.1's single DLL becomes the SDK 2 loader: versions do not compare, always swap.
        let renamed = !r.files[0].0.eq_ignore_ascii_case(r.files[0].1);
        if !renamed && !f.swapped() && f.version.is_some_and(|v| file_version(&main).is_some_and(|n| v >= n)) {
            report.current.push(f.path.clone());
            continue;
        }
        let orig = orig_path(&f.path);
        if !orig.exists() {
            fs::rename(&f.path, &orig)?;
        }
        let mut list = added(dir);
        for (i, (target, src)) in r.files.iter().enumerate() {
            let from = cached_in(cache, download(src)).ok_or_else(|| io::Error::other(format!("{src} is not downloaded")))?;
            let to = dir.join(target);
            if i > 0 && to.exists() && !list.iter().any(|a| a.eq_ignore_ascii_case(target)) {
                // The game already has this file under its own name: it is found and swapped on its own.
                continue;
            }
            copy_atomic(&from, &to)?;
            if i > 0 && !list.iter().any(|a| a.eq_ignore_ascii_case(target)) {
                list.push(target.to_string());
            }
        }
        if !list.is_empty() {
            fs::write(dir.join(ADDED_LIST), list.join("\n") + "\n")?;
        }
        report.swapped.push(f.path.clone());
    }
    Ok(report)
}

fn copy_atomic(from: &Path, to: &Path) -> io::Result<()> {
    let mut tmp = to.as_os_str().to_owned();
    tmp.push(".tessera-tmp");
    let tmp = PathBuf::from(tmp);
    fs::copy(from, &tmp).and_then(|_| fs::rename(&tmp, to)).inspect_err(|_| {
        let _ = fs::remove_file(&tmp);
    })
}

/// Puts every swapped DLL under `root` back and removes the files Tessera added. Call only with
/// the game closed. Returns how many originals came back.
pub fn restore(root: &Path) -> io::Result<usize> {
    let mut n = 0;
    let mut dirs = Vec::new();
    for e in WalkDir::new(root).max_depth(10).into_iter().filter_entry(|e| !crate::paths::is_bulk_dir(e)).flatten() {
        let name = e.file_name().to_string_lossy();
        if e.file_type().is_file() && name.ends_with(ORIG_SUFFIX) {
            let back = e.path().with_file_name(&name[..name.len() - ORIG_SUFFIX.len()]);
            fs::rename(e.path(), &back)?;
            n += 1;
        } else if e.file_type().is_file() && name.eq_ignore_ascii_case(ADDED_LIST) {
            dirs.push(e.path().parent().unwrap_or(root).to_path_buf());
        }
    }
    for dir in dirs {
        for a in added(&dir) {
            match fs::remove_file(dir.join(&a)) {
                Err(e) if e.kind() != io::ErrorKind::NotFound => return Err(e),
                _ => {}
            }
        }
        fs::remove_file(dir.join(ADDED_LIST))?;
    }
    Ok(n)
}

pub fn version_text(v: Option<[u16; 4]>) -> String {
    v.map_or_else(|| "?".into(), |v| format!("{}.{}.{}.{}", v[0], v[1], v[2], v[3]))
}

/// Q3: the official files the layer loads from the download cache for an `upscaler` value (2 FSR 3.1,
/// 3 XeSS; DLSS runs from the driver's NGX runtime and needs none).
pub fn layer_downloads(upscaler: u32) -> Vec<&'static Download> {
    match upscaler {
        // D3D11 games run FSR through the D3D12 bridge, DXVK games through its Vulkan backend. FSR 4 runs
        // from the same loader (and FSR 3.1 under DXVK, or where the card has no FSR 4).
        2 | 4 => vec![
            download("amd_fidelityfx_loader_dx12.dll"),
            download("amd_fidelityfx_upscaler_dx12.dll"),
            download("amd_fidelityfx_loader_vk.dll"),
            download("amd_fidelityfx_upscaler_vk.dll"),
        ],
        3 => vec![download("libxess.dll")],
        _ => Vec::new(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn layer_downloads_name_the_bridge_files() {
        let names = |u| layer_downloads(u).iter().map(|d| d.name).collect::<Vec<_>>();
        assert_eq!(
            names(2),
            ["amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_upscaler_vk.dll"]
        );
        assert_eq!(names(4), names(2));
        assert_eq!(names(3), ["libxess.dll"]);
        assert!(names(1).is_empty() && names(0).is_empty());
    }

    fn pe_with_version(v: [u16; 4]) -> Vec<u8> {
        let mut d = vec![0u8; 64];
        d.extend("VS_VERSION_INFO".encode_utf16().flat_map(|c| c.to_le_bytes()));
        d.extend([0u8; 2]); // terminator; the fixed info starts on the next 4-byte boundary
        while d.len() % 4 != 0 {
            d.push(0);
        }
        d.extend(0xFEEF_04BDu32.to_le_bytes());
        d.extend(0x0001_0000u32.to_le_bytes());
        d.extend((((v[0] as u32) << 16) | v[1] as u32).to_le_bytes());
        d.extend((((v[2] as u32) << 16) | v[3] as u32).to_le_bytes());
        d.extend([0u8; 32]);
        d
    }

    #[test]
    fn version_from_resource() {
        assert_eq!(version_in(&pe_with_version([310, 9, 16, 0])), Some([310, 9, 16, 0]));
        assert_eq!(version_in(b"no version here"), None);
    }

    #[test]
    fn swap_and_restore_put_the_folder_back() {
        let t = tempfile::tempdir().unwrap();
        let empty_cache = t.path().join("cache");
        let game = t.path().join("game").join("bin");
        fs::create_dir_all(&game).unwrap();
        fs::write(game.join("amd_fidelityfx_dx12.dll"), b"old fsr").unwrap();
        fs::write(game.join("other.dll"), b"keep").unwrap();
        let found = find(&t.path().join("game"));
        assert_eq!(found.len(), 1);
        assert_eq!(found[0].family, Family::Fsr);
        assert_eq!(needed(&found).len(), 3);
        // Not downloaded: swap refuses and changes nothing.
        assert!(swap_from(&empty_cache, &found).is_err());
        assert_eq!(fs::read(game.join("amd_fidelityfx_dx12.dll")).unwrap(), b"old fsr");
        // The folder as a swap leaves it (the official files cannot be made to match their pinned hashes here).
        fs::rename(game.join("amd_fidelityfx_dx12.dll"), game.join("amd_fidelityfx_dx12.dll.tessera-orig")).unwrap();
        fs::write(game.join("amd_fidelityfx_dx12.dll"), b"loader").unwrap();
        fs::write(game.join("amd_fidelityfx_upscaler_dx12.dll"), b"up").unwrap();
        fs::write(game.join(ADDED_LIST), "amd_fidelityfx_upscaler_dx12.dll\n").unwrap();
        let found = find(&t.path().join("game"));
        assert_eq!(found.len(), 1, "added files are not listed on their own");
        assert!(found[0].swapped());
        assert_eq!(restore(&t.path().join("game")).unwrap(), 1);
        assert_eq!(fs::read(game.join("amd_fidelityfx_dx12.dll")).unwrap(), b"old fsr");
        assert!(!game.join("amd_fidelityfx_upscaler_dx12.dll").exists());
        assert!(!game.join(ADDED_LIST).exists());
        assert_eq!(fs::read(game.join("other.dll")).unwrap(), b"keep");
    }
}
