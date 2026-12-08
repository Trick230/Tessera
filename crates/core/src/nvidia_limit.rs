// SPDX-License-Identifier: GPL-3.0-or-later
//! Frame limit through the NVIDIA driver profile, for games the layer must not
//! enter (anti-cheat). The app writes the game's profile while the game is
//! closed, the same settings the NVIDIA Control Panel writes: Max Frame Rate,
//! Vertical sync on and Low Latency Mode on. What the profile held before is
//! kept in a backup file, and Off puts it back.

use crate::driver::nvapi::{self, Api, Setting, CURRENT_PREDEFINED_OFFSET, CURRENT_VALUE_OFFSET, LOCATION_OFFSET, SETTING_ID_OFFSET};
use std::ffi::c_void;
use std::path::{Path, PathBuf};

/// FRL_FPS_ID: Max Frame Rate in fps (0 = off).
const FRL_FPS: u32 = 0x1083_5002;
/// VSYNCMODE_ID and its "On" value.
const VSYNC_MODE: u32 = 0x00A8_79CF;
const VSYNC_ON: u32 = 0x4781_4940;
/// PRERENDERLIMIT_ID: 1 = Low Latency Mode "On" (one frame queued).
const PRERENDER_LIMIT: u32 = 0x007B_A09E;
/// The settings written, in order, and their values for a given limit.
const IDS: [u32; 3] = [FRL_FPS, VSYNC_MODE, PRERENDER_LIMIT];
/// Highest Max Frame Rate the driver takes.
pub const MAX_FPS: u32 = 1023;
/// NGX_DLSS_SR_OVERRIDE_ID (1 = the driver overrides the game's DLSS Super Resolution settings)
/// and NGX_DLSS_SR_OVERRIDE_RENDER_PRESET_SELECTION_ID (NvApiDriverSettings.h).
const DLSS_SR_OVERRIDE: u32 = 0x10E4_1E01;
const DLSS_SR_PRESET: u32 = 0x10E4_1DF3;
/// DLSS render preset values: 1 = A ... 15 = O; `DLSS_PRESET_LATEST` = the newest the DLL has.
pub const DLSS_PRESET_LATEST: u32 = 0x00FF_FFFF;

/// A group of profile settings Tessera writes together, with its own backup.
struct Feature {
    /// Backup file suffix (`<exe>.json` for the frame limit, kept as it was).
    suffix: &'static str,
    ids: &'static [u32],
}
const LIMIT: Feature = Feature { suffix: "", ids: &IDS };
const DLSS: Feature = Feature { suffix: ".dlss", ids: &[DLSS_SR_OVERRIDE, DLSS_SR_PRESET] };
const FEATURES: [&Feature; 2] = [&LIMIT, &DLSS];

const DRS_SET_SETTING: u32 = 0x577D_D202;
const DRS_SAVE_SETTINGS: u32 = 0xFCBC_7E14;
const DRS_FIND_APPLICATION_BY_NAME: u32 = 0xEEE5_66B2;
const DRS_FIND_PROFILE_BY_NAME: u32 = 0x7E4A_9A0B;
const DRS_CREATE_PROFILE: u32 = 0xCC17_6068;
const DRS_CREATE_APPLICATION: u32 = 0x4347_A9DE;
const DRS_DELETE_PROFILE: u32 = 0x1709_3206;
const DRS_DELETE_PROFILE_SETTING: u32 = 0xE4A2_6362;
const NVAPI_INVALID_USER_PRIVILEGE: i32 = -137;

/// NVDRS_APPLICATION_V1: version, isPredefined, appName, userFriendlyName, launcher.
const APPLICATION_SIZE: usize = 12296;
/// NVDRS_PROFILE_V1: version, profileName, gpuSupport, isPredefined, numOfApps, numOfSettings.
const PROFILE_SIZE: usize = 4116;
const NAME_CHARS: usize = 2048;

type Name = [u16; NAME_CHARS];
type FindApplication = unsafe extern "C" fn(*mut c_void, *const u16, *mut *mut c_void, *mut u8) -> i32;
type FindProfile = unsafe extern "C" fn(*mut c_void, *const u16, *mut *mut c_void) -> i32;
type CreateProfile = unsafe extern "C" fn(*mut c_void, *mut u8, *mut *mut c_void) -> i32;
type CreateApplication = unsafe extern "C" fn(*mut c_void, *mut c_void, *mut u8) -> i32;
type ProfileFn = unsafe extern "C" fn(*mut c_void, *mut c_void) -> i32;
type DeleteSetting = unsafe extern "C" fn(*mut c_void, *mut c_void, u32) -> i32;
type SetSetting = unsafe extern "C" fn(*mut c_void, *mut c_void, *mut Setting) -> i32;
type SessionFn = unsafe extern "C" fn(*mut c_void) -> i32;

/// What the profile held before Tessera wrote it.
#[derive(Debug, Clone, PartialEq)]
struct Backup {
    /// Tessera created the profile (Off deletes it).
    created: Option<String>,
    /// Per setting: the value set by hand in the game's profile, or None when
    /// it was not set there (Off removes it, back to the driver's own value).
    before: Vec<(u32, Option<u32>)>,
    fps: u32,
}

fn name(s: &str) -> Box<Name> {
    let mut n = Box::new([0u16; NAME_CHARS]);
    for (d, c) in n.iter_mut().take(NAME_CHARS - 1).zip(s.encode_utf16()) {
        *d = c;
    }
    n
}

fn exe_name(exe: &Path) -> Result<String, String> {
    exe.file_name().and_then(|n| n.to_str()).map(str::to_owned).ok_or_else(|| "invalid executable name".into())
}

fn backup_path(exe: &Path, f: &Feature) -> Result<PathBuf, String> {
    Ok(crate::paths::data_dir().join("nvidia").join(format!("{}{}.json", exe_name(exe)?.to_lowercase(), f.suffix)))
}

fn load_backup(exe: &Path, f: &Feature) -> Option<Backup> {
    let v: serde_json::Value = serde_json::from_str(&std::fs::read_to_string(backup_path(exe, f).ok()?).ok()?).ok()?;
    let before = v["before"].as_array()?.iter().map(|e| {
        Some((e["id"].as_u64()? as u32, e["value"].as_u64().map(|x| x as u32)))
    }).collect::<Option<Vec<_>>>()?;
    Some(Backup { created: v["created"].as_str().map(str::to_owned), before, fps: v["fps"].as_u64()? as u32 })
}

fn save_backup(exe: &Path, f: &Feature, b: &Backup) -> Result<(), String> {
    let path = backup_path(exe, f)?;
    let before: Vec<_> = b.before.iter().map(|(id, v)| serde_json::json!({ "id": id, "value": v })).collect();
    let v = serde_json::json!({ "created": b.created, "before": before, "fps": b.fps });
    std::fs::create_dir_all(path.parent().unwrap()).map_err(|e| e.to_string())?;
    std::fs::write(&path, serde_json::to_string_pretty(&v).unwrap()).map_err(|e| e.to_string())
}

/// The limit Tessera set in this game's driver profile, if any.
pub fn applied(exe: &Path) -> Option<u32> {
    load_backup(exe, &LIMIT).map(|b| b.fps)
}

/// The DLSS preset Tessera set in this game's driver profile, if any.
pub fn dlss_applied(exe: &Path) -> Option<u32> {
    load_backup(exe, &DLSS).map(|b| b.fps)
}

fn status(e: i32) -> String {
    match e {
        -1 => "no NVIDIA driver".into(),
        NVAPI_INVALID_USER_PRIVILEGE => "the driver needs administrator rights to change profiles".into(),
        e => format!("NVIDIA driver error {e}"),
    }
}

fn check(e: i32) -> Result<(), i32> {
    if e == 0 { Ok(()) } else { Err(e) }
}

/// The game's profile: the one that lists its executable (full path first,
/// then the file name), or None.
fn find_profile(api: &Api, exe: &Path) -> Result<Option<*mut c_void>, i32> {
    let find: FindApplication = unsafe { std::mem::transmute(api.get(DRS_FIND_APPLICATION_BY_NAME).ok_or(-1)?) };
    for n in [exe.to_string_lossy().into_owned(), exe_name(exe).map_err(|_| -1)?] {
        let mut app = vec![0u8; APPLICATION_SIZE];
        app[..4].copy_from_slice(&(APPLICATION_SIZE as u32 | (1 << 16)).to_le_bytes());
        let mut profile = std::ptr::null_mut();
        // SAFETY: name buffer of NAME_CHARS, NVDRS_APPLICATION_V1 with its version.
        if unsafe { find(api.session, name(&n).as_ptr(), &mut profile, app.as_mut_ptr()) } == 0 && !profile.is_null() {
            return Ok(Some(profile));
        }
    }
    Ok(None)
}

fn profile_name(exe: &Path) -> Result<String, i32> {
    let stem = exe.file_stem().and_then(|s| s.to_str()).ok_or(-1)?;
    Ok(format!("Tessera - {stem}"))
}

/// Creates a profile for the executable (or reuses one Tessera left behind).
fn create_profile(api: &Api, exe: &Path) -> Result<*mut c_void, i32> {
    let pname = profile_name(exe)?;
    let find: FindProfile = unsafe { std::mem::transmute(api.get(DRS_FIND_PROFILE_BY_NAME).ok_or(-1)?) };
    let mut profile = std::ptr::null_mut();
    // SAFETY: name buffer of NAME_CHARS.
    if unsafe { find(api.session, name(&pname).as_ptr(), &mut profile) } != 0 || profile.is_null() {
        let create: CreateProfile = unsafe { std::mem::transmute(api.get(DRS_CREATE_PROFILE).ok_or(-1)?) };
        let mut p = vec![0u8; PROFILE_SIZE];
        p[..4].copy_from_slice(&(PROFILE_SIZE as u32 | (1 << 16)).to_le_bytes());
        for (i, c) in name(&pname).iter().enumerate() {
            p[4 + i * 2..6 + i * 2].copy_from_slice(&c.to_le_bytes());
        }
        // gpuSupport: GeForce, Quadro and NVS.
        p[4 + NAME_CHARS * 2..8 + NAME_CHARS * 2].copy_from_slice(&7u32.to_le_bytes());
        // SAFETY: NVDRS_PROFILE_V1 with its version and name set.
        check(unsafe { create(api.session, p.as_mut_ptr(), &mut profile) })?;
    }
    let add: CreateApplication = unsafe { std::mem::transmute(api.get(DRS_CREATE_APPLICATION).ok_or(-1)?) };
    let mut app = vec![0u8; APPLICATION_SIZE];
    app[..4].copy_from_slice(&(APPLICATION_SIZE as u32 | (1 << 16)).to_le_bytes());
    for (i, c) in name(&exe_name(exe).map_err(|_| -1)?).iter().enumerate() {
        app[8 + i * 2..10 + i * 2].copy_from_slice(&c.to_le_bytes());
    }
    // SAFETY: NVDRS_APPLICATION_V1 with its version and appName set.
    check(unsafe { add(api.session, profile, app.as_mut_ptr()) })?;
    Ok(profile)
}

/// The value this profile sets by hand (not the driver's predefined one, not inherited).
fn own_value(api: &Api, profile: *mut c_void, id: u32) -> Result<Option<u32>, i32> {
    Ok(api.setting(profile, id)?.filter(|s| s.u32_at(LOCATION_OFFSET) == 0 && s.u32_at(CURRENT_PREDEFINED_OFFSET) == 0)
        .map(|s| s.u32_at(CURRENT_VALUE_OFFSET)))
}

fn set(api: &Api, profile: *mut c_void, id: u32, value: u32) -> Result<(), i32> {
    let f: SetSetting = unsafe { std::mem::transmute(api.get(DRS_SET_SETTING).ok_or(-1)?) };
    let mut s = Setting::new();
    s.set_u32(SETTING_ID_OFFSET, id);
    s.set_u32(SETTING_ID_OFFSET + 4, 0); // NVDRS_DWORD_TYPE
    s.set_u32(CURRENT_VALUE_OFFSET, value);
    // SAFETY: NVDRS_SETTING_V1 with version, id, type and value set.
    check(unsafe { f(api.session, profile, &mut *s) })
}

fn unset(api: &Api, profile: *mut c_void, id: u32) -> Result<(), i32> {
    let f: DeleteSetting = unsafe { std::mem::transmute(api.get(DRS_DELETE_PROFILE_SETTING).ok_or(-1)?) };
    // SAFETY: valid session and profile. A setting that is not there is fine.
    match unsafe { f(api.session, profile, id) } {
        0 | nvapi::NVAPI_SETTING_NOT_FOUND => Ok(()),
        e => Err(e),
    }
}

fn save(api: &Api) -> Result<(), i32> {
    let f: SessionFn = unsafe { std::mem::transmute(api.get(DRS_SAVE_SETTINGS).ok_or(-1)?) };
    // SAFETY: valid session.
    check(unsafe { f(api.session) })
}

fn values(fps: u32) -> [u32; 3] {
    [fps, VSYNC_ON, 1]
}

/// Sets the limit in the game's driver profile. Call only with the game closed.
pub fn apply(exe: &Path, fps: u32) -> Result<(), String> {
    if fps == 0 || fps > MAX_FPS {
        return Err(format!("the driver limit must be 1 to {MAX_FPS} fps"));
    }
    apply_feature(exe, &LIMIT, &values(fps), fps)
}

/// Makes the driver run the game's DLSS Super Resolution with `preset` (1 = A ... 15 = O, or
/// [`DLSS_PRESET_LATEST`]), the NVIDIA app's DLSS override. Call only with the game closed.
pub fn dlss_apply(exe: &Path, preset: u32) -> Result<(), String> {
    if !(1..=15).contains(&preset) && preset != DLSS_PRESET_LATEST {
        return Err("unknown DLSS preset".into());
    }
    apply_feature(exe, &DLSS, &[1, preset], preset)
}

fn apply_feature(exe: &Path, f: &Feature, vals: &[u32], saved: u32) -> Result<(), String> {
    let old = load_backup(exe, f);
    let backup = nvapi::with_session(|api| {
        let (profile, created) = match find_profile(api, exe)? {
            Some(p) => (p, None),
            None => (create_profile(api, exe)?, Some(profile_name(exe)?)),
        };
        // The first apply keeps what was there; later ones keep that backup.
        let backup = match &old {
            Some(b) => Backup { fps: saved, ..b.clone() },
            None => Backup {
                created,
                before: f.ids.iter().map(|&id| Ok((id, own_value(api, profile, id)?))).collect::<Result<_, i32>>()?,
                fps: saved,
            },
        };
        for (id, v) in f.ids.iter().zip(vals) {
            set(api, profile, *id, *v)?;
        }
        save(api)?;
        Ok(backup)
    }).map_err(status)?;
    save_backup(exe, f, &backup)
}

/// Puts back what the profile held before `apply` (or deletes the profile it created).
pub fn remove(exe: &Path) -> Result<(), String> {
    remove_feature(exe, &LIMIT)
}

/// Puts back what the profile held before `dlss_apply`.
pub fn dlss_remove(exe: &Path) -> Result<(), String> {
    remove_feature(exe, &DLSS)
}

fn remove_feature(exe: &Path, f: &Feature) -> Result<(), String> {
    let Some(b) = load_backup(exe, f) else { return Ok(()) };
    // A profile this feature created and another feature still uses stays; the other one
    // deletes it when it is removed in turn.
    let heir = match b.created {
        Some(_) => FEATURES.iter().filter(|o| o.suffix != f.suffix).find_map(|o| load_backup(exe, o).map(|ob| (*o, ob))),
        None => None,
    };
    nvapi::with_session(|api| {
        if let Some(profile) = find_profile(api, exe)? {
            if b.created.is_some() && heir.is_none() {
                let del: ProfileFn = unsafe { std::mem::transmute(api.get(DRS_DELETE_PROFILE).ok_or(-1)?) };
                // SAFETY: valid session and a profile Tessera created.
                check(unsafe { del(api.session, profile) })?;
            } else {
                for (id, v) in &b.before {
                    match v {
                        Some(v) => set(api, profile, *id, *v)?,
                        None => unset(api, profile, *id)?,
                    }
                }
            }
            save(api)?;
        }
        Ok(())
    }).map_err(status)?;
    if let Some((o, ob)) = heir {
        save_backup(exe, o, &Backup { created: b.created.clone(), ..ob })?;
    }
    std::fs::remove_file(backup_path(exe, f)?).map_err(|e| e.to_string())
}

/// The values the game's profile holds now for the three settings (None: not set there).
pub fn current(exe: &Path) -> Result<Vec<(u32, Option<u32>)>, String> {
    nvapi::with_session(|api| {
        let Some(profile) = find_profile(api, exe)? else { return Ok(IDS.iter().map(|&id| (id, None)).collect()) };
        IDS.iter().map(|&id| Ok((id, api.setting(profile, id)?.map(|s| s.u32_at(CURRENT_VALUE_OFFSET))))).collect()
    }).map_err(status)
}

/// DEVMODEW (display fields).
#[repr(C)]
struct DevMode {
    name: [u16; 32],
    spec: u16,
    driver: u16,
    size: u16,
    extra: u16,
    fields: u32,
    union1: [u8; 16],
    color: [i16; 5],
    form: [u16; 32],
    log_pixels: u16,
    bpp: u32,
    width: u32,
    height: u32,
    flags: u32,
    frequency: u32,
    rest: [u32; 8],
}

/// The display's refresh rate in Hz (primary display), for the limits that divide it.
pub fn refresh_hz() -> Option<u32> {
    #[link(name = "user32")]
    extern "system" {
        fn EnumDisplaySettingsW(device: *const u16, mode: u32, dm: *mut DevMode) -> i32;
    }
    // SAFETY: DEVMODEW sized and versioned by dmSize; ENUM_CURRENT_SETTINGS.
    unsafe {
        let mut dm: DevMode = std::mem::zeroed();
        dm.size = std::mem::size_of::<DevMode>() as u16;
        (EnumDisplaySettingsW(std::ptr::null(), u32::MAX, &mut dm) != 0 && dm.frequency > 1).then_some(dm.frequency)
    }
}

/// Limits that divide the refresh rate (each frame shows for a whole number of refreshes).
pub fn divisors(refresh: u32) -> Vec<u32> {
    (1..=8).filter(|n| refresh % n == 0 && refresh / n >= 30).map(|n| refresh / n).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn divisors_of_common_refresh_rates() {
        assert_eq!(divisors(240), vec![240, 120, 80, 60, 48, 40, 30]);
        assert_eq!(divisors(144), vec![144, 72, 48, 36]);
        assert_eq!(divisors(60), vec![60, 30]);
    }

    #[test]
    fn values_turn_vsync_and_low_latency_on() {
        assert_eq!(values(80), [80, VSYNC_ON, 1]);
    }

    #[test]
    fn devmode_matches_windows_layout() {
        assert_eq!(std::mem::size_of::<DevMode>(), 220);
        assert_eq!(std::mem::offset_of!(DevMode, frequency), 184);
    }
}
