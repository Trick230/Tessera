// SPDX-License-Identifier: GPL-3.0-or-later
//! tessera.exe — preparation app. Runs before the game and closes; never
//! touches a running game process.

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod advanced;
mod art;
mod preferences;

use slint::{ComponentHandle, ModelRc, SharedString, VecModel};
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use tessera_core::install::{self, InstallState};
use tessera_core::pe::Architecture;
use tessera_core::scan::{self, ShaderApi};
use tessera_core::shader_check::{self, ShaderCheck};
use tessera_core::pipeline_warm;
use tessera_core::nvidia_limit;
use tessera_core::upscalers;
use tessera_core::{paths, session, GameInfo};

slint::include_modules!();

/// Built layer shipped next to tessera.exe; installed under the proxy name.
const PAYLOAD_D3D11: &str = "tessera_d3d11.dll";
const PAYLOAD_D3D11_X86: &str = "tessera_d3d11_x86.dll";
const PAYLOAD_DXGI: &str = "tessera_dxgi.dll";
const PAYLOAD_DXGI_X86: &str = "tessera_dxgi_x86.dll";
const PAYLOAD_VULKAN: &str = "tessera_vulkan.dll";
const PAYLOAD_VULKAN_X86: &str = "tessera_vulkan_x86.dll";

#[derive(Default)]
struct State {
    games: Vec<GameInfo>,
    /// Indices into `games` currently shown (after the search filter).
    view: Vec<usize>,
    filter: String,
    folders: ManualFolders,
    icons: HashMap<PathBuf, art::Pixels>,
    shown_root: Option<PathBuf>,
    requested_root: Option<PathBuf>,
    hovered_root: Option<PathBuf>,
    ready_views: HashMap<PathBuf, GameView>,
    view_epoch: u64,
    view_worker_running: bool,
    settings_sync: Option<(GameInfo, u32)>,
}

type Shared = Arc<Mutex<State>>;

impl FolderSource {
    fn file(self) -> &'static str {
        match self {
            Self::Game => "game-folders.txt",
            Self::Library => "library-folders.txt",
            Self::Legacy => "folders.txt",
        }
    }
}

#[derive(Clone, Default)]
struct ManualFolders {
    legacy: Vec<PathBuf>,
    games: Vec<PathBuf>,
    libraries: Vec<PathBuf>,
}

impl ManualFolders {
    fn paths_mut(&mut self, source: FolderSource) -> &mut Vec<PathBuf> {
        match source {
            FolderSource::Game => &mut self.games,
            FolderSource::Library => &mut self.libraries,
            FolderSource::Legacy => &mut self.legacy,
        }
    }
}

fn load_folders(file: &str) -> Vec<PathBuf> {
    std::fs::read_to_string(paths::data_dir().join(file))
        .map(|t| t.lines().filter(|l| !l.trim().is_empty()).map(PathBuf::from).collect())
        .unwrap_or_default()
}

fn save_folders(file: &str, folders: &[PathBuf]) -> std::io::Result<()> {
    std::fs::create_dir_all(paths::data_dir())?;
    let text: String = folders.iter().map(|p| format!("{}\n", p.display())).collect();
    let path = paths::data_dir().join(file);
    let temp = path.with_extension(format!("{}.tmp", std::process::id()));
    std::fs::write(&temp, text)?;
    std::fs::rename(temp, path)
}

fn add_folder(ui: &MainWindow, state: &Shared, library: bool) {
    let (title, source) = if library {
        ("Select a folder containing game folders", FolderSource::Library)
    } else {
        ("Select the game's installation folder", FolderSource::Game)
    };
    let Some(dir) = rfd::FileDialog::new().set_title(title).pick_folder() else { return };
    let key = tessera_core::library::install_key(&dir);
    let matches = |path: &Path| tessera_core::library::install_key(path) == key;
    {
        let mut st = state.lock().unwrap();
        if !library && (st.games.iter().any(|game| matches(&game.entry.root)) ||
            st.folders.legacy.iter().any(|folder| matches(folder))) {
            ui.set_status_text("This game folder is already in the library.".into());
            return;
        }
        let folders = st.folders.paths_mut(source);
        if folders.iter().any(|folder| matches(folder)) {
            ui.set_status_text("This folder has already been added.".into());
            return;
        }
        folders.push(dir);
        if let Err(e) = save_folders(source.file(), folders) {
            folders.pop();
            ui.set_status_text(format!("Could not save the folder: {e}").into());
            return;
        }
    }
    refresh(ui, state, (!library).then_some(key));
}

fn remove_folder(ui: &MainWindow, state: &Shared, source: FolderSource, index: i32) {
    if ui.get_busy() {
        return;
    }
    {
        let mut st = state.lock().unwrap();
        let folders = st.folders.paths_mut(source);
        let index = index as usize;
        if index >= folders.len() {
            return;
        }
        let path = folders.remove(index);
        if let Err(e) = save_folders(source.file(), folders) {
            folders.insert(index, path);
            ui.set_status_text(format!("Could not remove the folder: {e}").into());
            return;
        }
    }
    refresh(ui, state, None);
}

fn status_label(s: &InstallState) -> String {
    match s {
        InstallState::NotInstalled => "Not installed".into(),
        InstallState::Installed { chained: Some(n), .. } => format!("Installed (chains {n})"),
        InstallState::Installed { .. } => "Installed".into(),
        InstallState::Foreign { proxy } => format!("Not installed ({proxy} from another tool will be chained)"),
    }
}

/// The header's API stepper, in a fixed order (it also picks the layer), and the
/// installed layer's API with its place in that list (0 when not installed).
fn header_apis(g: &GameInfo) -> (Vec<&'static str>, Option<&'static str>, i32) {
    let d3d11 = can_prepare(g);
    let mut apis = g.graphics_apis().names();
    apis.sort_by_key(|api| match *api {
        "D3D12" => 0,
        "D3D11" if d3d11 => 1,
        "OpenGL" => 2,
        "Vulkan" => 3,
        _ => 4,
    });
    let installed = g.install.is_installed().then(|| g.layer_proxy().map(proxy_api_name)).flatten();
    let index = apis.iter().position(|&a| Some(a) == installed).unwrap_or(0) as i32;
    (apis, installed, index)
}

/// Per header API: the layer can load with it.
fn header_layer_ok(g: &GameInfo) -> Vec<bool> {
    let proxies = g.layer_proxies();
    header_apis(g).0.iter().map(|&a| proxies.iter().any(|&p| proxy_api_name(p) == a)).collect()
}

fn row(g: &GameInfo, icon: Option<&art::Pixels>) -> GameRow {
    let d3d11 = can_prepare(g);
    let (shader_apis, installed, layer_api_index) = header_apis(g);
    let s = |v: String| SharedString::from(v);
    GameRow {
        name: s(g.entry.name.clone()),
        store: s(g.entry.store.label().into()),
        engine: if g.engine == tessera_core::engine::Engine::Unknown {
            SharedString::default()
        } else {
            g.engine.label().into()
        },
        unreal: is_unreal(g),
        api: s(g.api_label()),
        exe: s(g.exe.as_ref().map(|p| p.display().to_string()).unwrap_or_else(|| "not found".into())),
        root: s(g.entry.root.display().to_string()),
        hash: s(g.exe_hash.map(|h| format!("{h:032x}")).unwrap_or_else(|| "-".into())),
        anticheat: s(g.anticheat.join(", ")),
        status: s(status_label(&g.install)),
        installed: g.install.is_installed(),
        blocked: !g.anticheat.is_empty(),
        can_install: g.can_install(),
        d3d11,
        shader_apis: ModelRc::new(VecModel::from(shader_apis.into_iter().map(SharedString::from).collect::<Vec<_>>())),
        layer_api: installed.unwrap_or_default().into(),
        layer_api_index,
        layer_ok: ModelRc::new(VecModel::from(header_layer_ok(g))),
        icon: icon.cloned().map(slint::Image::from_rgba8).unwrap_or_default(),
        initial: s(g.entry.name.chars().find(|c| c.is_alphanumeric()).map(|c| c.to_uppercase().collect()).unwrap_or_default()),
    }
}

/// Whether Prepare shaders applies. S1/S5 only read the install and run
/// outside the game: anti-cheat games too. A game that also has D3D12 gains
/// nothing unless it runs on D3D11: offered once the layer has stored
/// shaders it created.
fn can_prepare(g: &GameInfo) -> bool {
    g.exe.as_ref().is_some_and(|e| {
        let all = g.scan.all();
        let ff7_dx11 = e.file_name().is_some_and(|n| n.eq_ignore_ascii_case("ff7remake_.exe"));
        g.scan.architecture.is_some() && all.has(tessera_core::pe::ApiSet::D3D11)
            && (!all.has(tessera_core::pe::ApiSet::D3D12) || ff7_dx11 || tessera_core::shaders::stats(e).shaders > 0)
    })
}

fn num(v: f64, decimals: usize) -> String {
    format!("{v:.decimals$}")
}

fn count(value: u64) -> String {
    if value < 1000 {
        return value.to_string();
    }
    format!("{},{:03}", count(value / 1000), value % 1000)
}

fn size(bytes: u64) -> String {
    let b = bytes as f64;
    if b >= 1024.0 * 1024.0 * 1024.0 {
        format!("{} GB", num(b / (1024.0 * 1024.0 * 1024.0), 2))
    } else {
        format!("{} MB", num(b / (1024.0 * 1024.0), 1))
    }
}

fn duration(s: f64) -> String {
    if s < 10.0 {
        return format!("{} s", num(s, 1));
    }
    let s = s.round() as u64;
    match (s / 3600, s / 60 % 60, s % 60) {
        (0, 0, sec) => format!("{sec} s"),
        (0, m, sec) => format!("{m} min {sec} s"),
        (h, m, _) => format!("{h} h {m} min"),
    }
}

/// `<exe>_YYYYMMDD-HHMMSS_<pid>.tsess`: the layer names files by local start time.
fn session_when(path: &Path) -> String {
    let name = path.file_stem().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    let mut parts = name.rsplit('_');
    let (_pid, stamp) = (parts.next(), parts.next().unwrap_or(""));
    let d = stamp.as_bytes();
    if stamp.is_ascii() && d.len() == 15 && d[8] == b'-' {
        format!("{}-{}-{} {}:{}", &stamp[0..4], &stamp[4..6], &stamp[6..8], &stamp[9..11], &stamp[11..13])
    } else {
        name
    }
}

fn gb(mb: u32) -> String {
    format!("{} GB", num(mb as f64 / 1024.0, 1))
}

/// The coverage meter (S6): shaders the last session created and how many
/// were already known, shaders stored (layer + install scan), and how the
/// last warm-up went.
fn shader_text(exe: &Path, sum: Option<&session::Summary>) -> String {
    let mut parts = Vec::new();
    if let Some(sum) = sum.filter(|s| s.shaders > 0) {
        parts.push(format!(
            "{} created in {}, {}% already known",
            sum.shaders,
            duration(sum.shader_create_ms / 1000.0),
            (sum.shaders - sum.shaders_new) * 100 / sum.shaders
        ));
    }
    let store = tessera_core::warm::stored(exe);
    if store.shaders > 0 {
        parts.push(format!("{} bytecode entries ({})", store.shaders, size(store.bytes)));
    }
    let w = tessera_core::warm::stats(exe);
    if w.ok + w.failed > 0 {
        let mut t = format!("{} warmed", w.ok);
        if w.failed > 0 {
            t += &format!(", {} failed", w.failed);
        }
        parts.push(t);
    }
    parts.join("; ")
}

/// D5: the three frame time lines and their reading.
fn trace_view(info: &mut SessionInfo, t: &session::FrameTrace) {
    const N: usize = 500;
    // Scale: room above the usual frame, never so tall that a stutter
    // flattens the rest; values above the top are drawn at the top.
    let top = (t.display_p50_ms * 3.0).max(t.display_p99_ms * 1.25).clamp(8.0, 100.0);
    let top = (top / 5.0).ceil() * 5.0;
    let slices = session::trace_slices(t, N);
    let line = |k: usize| {
        let mut p = String::with_capacity(N * 14);
        for (i, v) in slices.iter().enumerate() {
            let x = i as f64 * 1000.0 / (N - 1) as f64;
            let y = 100.0 - (v[k] / top).min(1.0) * 100.0;
            p.push_str(&format!("{}{x:.1} {y:.1} ", if i == 0 { "M " } else { "L " }));
        }
        SharedString::from(p)
    };
    info.trace = true;
    info.trace_cpu = line(0);
    info.trace_display = line(1);
    info.trace_anim = if t.frames.iter().any(|f| f.anim_err_ms.is_some()) { line(2) } else { SharedString::new() };
    info.trace_top = format!("{} ms", num(top, 0)).into();
    let mut text = format!(
        "On screen: {} stutters (frame {} ms, p99 {} ms).",
        t.display_stutters,
        num(t.display_p50_ms, 1),
        num(t.display_p99_ms, 1)
    );
    if t.hidden_stutters > 0 {
        text.push_str(&format!(" {} of them do not show on a CPU frame time graph.", t.hidden_stutters));
    }
    if t.absorbed_spikes > 0 {
        text.push_str(&format!(" {} CPU spikes never reached the screen (the frame queue covered them).", t.absorbed_spikes));
    }
    if t.anim_err_p99_ms > 0.0 {
        text.push_str(&format!(
            " Animation error p99 {} ms: how far motion on screen strays from the game's own timing.",
            num(t.anim_err_p99_ms, 1)
        ));
    }
    if !t.frames.iter().any(|f| f.gpu) {
        text.push_str(" No GPU times (Vulkan or an old driver): the screen line follows the presents.");
    }
    text.push_str(" Screen times are estimated: exact with VRR or without V-Sync, up to one refresh early on a fixed refresh display.");
    info.trace_summary = text.into();
}

/// Fills the panel for the last session. Also returns the real VRAM budget
/// seen in it (MB, 0 if unknown) and the cap its working set suggests (M11),
/// for the budget cap choices, and the shaders
/// it created and how many of those were new (not stored yet).
fn session_info(exe: &Path) -> (SessionInfo, (u32, Option<u32>, u32), Option<(u64, u64)>) {
    let s = |v: String| SharedString::from(v);
    let mut info = SessionInfo {
        safe_mode: session::safe_mode_active(exe),
        tiled_tier: -1,
        ..Default::default()
    };
    let Some(path) = session::latest(exe) else {
        info.shaders = s(shader_text(exe, None));
        return (info, (0, None, 0), None);
    };
    info.present = true;
    let sum = match session::summarize_file(&path) {
        Ok(v) => v,
        Err(e) => {
            info.when = s(session_when(&path));
            info.note = s(format!("Could not read {}: {e}", path.display()));
            info.shaders = s(shader_text(exe, None));
            return (info, (0, None, 0), None);
        }
    };
    info.clean = sum.clean;
    info.when = s(format!(
        "{}, {}",
        session_when(&path),
        duration(sum.duration_s)
    ));

    // Tiles.
    if sum.frame_avg_ms > 0.0 {
        info.fps = s(num(1000.0 / sum.frame_avg_ms, 0));
        info.fps_sub = s(format!("{} ms per frame", num(sum.frame_avg_ms, 1)));
    } else {
        info.fps = "-".into();
        info.fps_sub = "no frames".into();
    }
    info.p99 = s(format!("{} ms", num(sum.frame_p99_ms, 1)));
    info.p99_sub = s(format!("worst frame {} ms", num(sum.frame_max_ms, 0)));
    // A p99 within 1.5x the median reads as smooth.
    info.p99_good = sum.frame_p50_ms > 0.0 && sum.frame_p99_ms <= sum.frame_p50_ms * 1.5;
    let minutes = (sum.duration_s / 60.0).max(1.0 / 60.0);
    let per_min = sum.hitches as f64 / minutes;
    info.stutters = s(sum.hitches.to_string());
    info.stutters_sub = s(if sum.hitches == 0 {
        "none above twice the median".into()
    } else {
        format!("{} per minute", num(per_min, 1))
    });
    info.stutters_good = per_min < 1.0;
    if sum.vram_budget_mb > 0 {
        info.vram = s(gb(sum.vram_peak_mb));
        info.vram_sub = s(format!("peak, of {} available", gb(sum.vram_budget_mb)));
        info.vram_good = sum.vram_over_s == 0;
    } else {
        info.vram = s(size(sum.vram_bytes()));
        info.vram_sub = "created by the game (estimate)".into();
        info.vram_good = true;
    }

    // Plain-language reading.
    let other = sum.hitches - sum.hitches_shaders - sum.hitches_creating - sum.hitches_over_budget;
    let mut causes = Vec::new();
    if sum.hitches_shaders > 0 {
        causes.push(format!("{} while compiling shaders", sum.hitches_shaders));
    }
    if sum.hitches_creating > 0 {
        causes.push(format!("{} while creating textures or buffers", sum.hitches_creating));
    }
    if sum.hitches_over_budget > 0 {
        causes.push(format!("{} with VRAM over budget", sum.hitches_over_budget));
    }
    if other > 0 {
        causes.push(format!("{other} with no clear cause (CPU, disk or game logic)"));
    }
    if !causes.is_empty() {
        info.causes = s(format!("Stutters: {}.", causes.join(", ")));
    }
    let mut advice = Vec::new();
    let slow_calls: Vec<_> = session::D3D11_CALL_NAMES
        .iter()
        .zip(sum.d3d11_calls)
        .filter(|(_, stats)| stats.count > 0)
        .map(|(name, stats)| format!("{name} {} (max {} ms)", stats.count, num(f64::from(stats.max_us) / 1000.0, 1)))
        .collect();
    if !slow_calls.is_empty() {
        advice.push(format!(
            "Slow D3D11 calls: {}. They overlapped {} of {} stutters.",
            slow_calls.join(", "), sum.hitches_overlapping_d3d11, sum.hitches
        ));
    }
    if sum.vram_over_s > 0 {
        advice.push(format!(
            "The game spent {} over the available VRAM, swapping memory with system RAM. Lower texture quality, close other apps or set a VRAM cap.",
            duration(sum.vram_over_s as f64)
        ));
    }
    if sum.hitches > 0 && sum.hitches_creating * 2 > sum.hitches {
        advice.push("Most stutters line up with resource creation (streaming or loading).".to_string());
    }
    if sum.hitches > 0 && sum.hitches_shaders * 2 > sum.hitches {
        advice.push(
            "Most stutters line up with shader compilation. Tessera kept the shaders; Prepare shaders warms them before the next run."
                .to_string(),
        );
    }
    if sum.limited_frames > 0 {
        advice.push(format!(
            "FPS limit held {} frames (waited {} in total).",
            sum.limited_frames,
            duration(sum.limiter_wait_s)
        ));
    }
    if !sum.clean {
        advice.push("The session did not end cleanly (crash or forced close). If it happens again, safe mode turns the layer off.".to_string());
    }
    info.advice = s(advice.join("\n"));
    if let Some(t) = std::fs::read(&path).ok().and_then(|b| session::frame_trace(&b).ok().flatten()) {
        trace_view(&mut info, &t);
    }

    // Details.
    info.frames = s(format!("{} in {}", sum.frames, duration(sum.duration_s)));
    info.frametime = s(format!(
        "median {} ms, p99 {} ms, p99.9 {} ms, worst {} ms",
        num(sum.frame_p50_ms, 1),
        num(sum.frame_p99_ms, 1),
        num(sum.frame_p999_ms, 1),
        num(sum.frame_max_ms, 1)
    ));
    info.created = s(format!(
        "{} textures ({}), {} buffers ({}), {} with memory priority",
        sum.textures,
        size(sum.texture_bytes),
        sum.buffers,
        size(sum.buffer_bytes),
        sum.prioritized
    ));
    if let Some(w) = &sum.workset {
        let mb = |v: u32| size((v as u64) << 20);
        let mut t = format!(
            "{} a second on average (peak {}, {} over 10 s) of {} of sampled textures",
            mb(w.used_avg_mb),
            mb(w.used_peak_mb),
            mb(w.used10_peak_mb),
            mb(w.textures_mb)
        );
        if w.untracked > 0 {
            t.push_str(&format!("; {} not tracked", w.untracked));
        }
        info.in_use = s(t);
    }
    info.shaders = s(shader_text(exe, Some(&sum)));
    let fl = sum.feature_level;
    if fl != 0 {
        info.tiled_tier = sum.tiled_tier as i32;
    }
    info.recompressed_textures = sum.recompressed_textures.min(i32::MAX as u64) as i32;
    info.mip_feedback_samples = sum.mip_feedback_samples.min(i32::MAX as u64) as i32;
    info.display = s(match sum.swapchain {
        Some((w, h)) if fl != 0 => format!("{w}×{h}, D3D feature level {}_{}", fl >> 12, (fl >> 8) & 0xF),
        Some((w, h)) => format!("{w}×{h}"),
        None => "no swapchain recorded".into(),
    });
    if sum.tiled_tier > 0 {
        info.display = s(format!("{}, tiled resources tier {}", info.display, sum.tiled_tier));
    }
    let mut notes = Vec::new();
    if sum.dropped > 0 {
        notes.push(format!("{} records lost (buffer full)", sum.dropped));
    }
    if sum.foreign > 0 {
        notes.push(format!("{} overlay or SDK resources left untouched", sum.foreign));
    }
    if sum.vram_cap_mb > 0 {
        notes.push(format!("VRAM cap of {} reported to the game", gb(sum.vram_cap_mb)));
    }
    info.note = s(notes.join("; "));
    let run = (sum.shaders > 0).then_some((sum.shaders, sum.shaders_new));
    (info, (sum.vram_budget_mb, session::suggested_vram_cap_mb(&sum), sum.vram_peak_mb), run)
}

/// The Shaders tab: what the driver already compiled, how much of what the
/// game uses is covered, what is damaged and what is out of date.
fn shader_state(
    c: &ShaderCheck,
    run: Option<(u64, u64)>,
    can_prepare: bool,
    api: ShaderApi,
    native_precompile: Option<&NativePrecompileView>,
    recording: Option<&tessera_core::recording::Status>,
    pak_key: Option<Option<(tessera_core::scan::PakKeySource, bool)>>,
    disk_cache: Option<&tessera_core::driver::NvidiaGameCache>,
) -> ShaderState {
    const NEUTRAL: i32 = 0;
    const OK: i32 = 1;
    const WARN: i32 = 2;
    const BAD: i32 = 3;
    let line = |label: &str, value: String, detail: Vec<String>, tone: i32| ShaderRow {
        label: label.into(),
        value: value.into(),
        detail: detail.join(" ").into(),
        // Nothing stored: nothing to call good yet.
        tone: if c.stored == 0 && tone == OK { NEUTRAL } else { tone },
    };
    let mut rows = Vec::new();
    let scan_only = api != ShaderApi::D3d11;
    if let Some(recording) = recording {
        let detail = if recording.changed {
            "The recording, game, driver or prepared cache changed since the last replay.".into()
        } else {
            recording.last_result.clone().unwrap_or_default()
        };
        let mut details = vec![detail];
        if let Some(verification) = &recording.verified { details.push(verification.clone()); }
        rows.push(line("Pipeline recording", format!("{} pipelines", recording.count), details, NEUTRAL));
    } else if let Some(native) = native_precompile {
        rows.push(line("Game precompiler", "Available".into(), vec![
            "Prepare shaders runs the game's offline precompiler.".into(),
        ], NEUTRAL));
        if let Some(result) = &native.last_result {
            rows.push(line("Last offline preparation", String::new(), vec![result.clone()], NEUTRAL));
        }
    }

    if c.auto_key_archives > 0 && c.scan_outdated == Some(false) {
        rows.push(line("Unreal archive keys", "Detected".to_string(), vec![
            format!("Keys found in the game executable and verified against {} encrypted archives.", c.auto_key_archives),
        ], OK));
    } else if let Some(pak_key) = pak_key {
        use tessera_core::scan::PakKeySource;
        let (value, detail, tone) = match pak_key {
            Some((source, true)) => {
                let source = match source {
                    PakKeySource::Environment => "Environment variable",
                    PakKeySource::LinkedFile => "Linked file",
                };
                ("Available", source, OK)
            }
            Some((_, false)) => ("Unavailable", "The configured key file is unreadable or invalid.", WARN),
            None => ("Not found", "The shader scan checks the game executable when it finds encrypted archives.", NEUTRAL),
        };
        rows.push(line("Unreal PAK key", value.to_string(), vec![detail.to_string()], tone));
    }

    if api == ShaderApi::OpenGl {
        let (value, detail) = if c.scan_outdated == Some(false) {
            (c.glsl.to_string(), "Embedded GLSL sources recorded by the last scan.")
        } else {
            ("Scan available".to_string(), "Scan shaders checks the game files for embedded GLSL sources.")
        };
        rows.push(line("OpenGL shaders", value, vec![detail.to_string()], NEUTRAL));
    }

    if api == ShaderApi::Vulkan {
        let (value, detail) = match c.spirv.filter(|_| c.scan_outdated == Some(false)) {
            Some(n) => (format!("{} extracted", count(n)), "Distinct SPIR-V modules in the shader export."),
            None => ("Scan available".to_string(), "Search the game files for SPIR-V shader modules."),
        };
        rows.push(line("Vulkan shaders", value, vec![detail.to_string()], NEUTRAL));
    }
    if api == ShaderApi::D3d12 {
        let (value, detail) = match c.unsupported_in_install.filter(|_| c.scan_outdated == Some(false)) {
            Some(n) => (format!("{} extracted", count(n)), "DXIL and DXBC bytecode in the shader export."),
            None => ("Scan available".to_string(), "Scan shaders searches for D3D12 bytecode."),
        };
        rows.push(line("D3D12 shaders", value, vec![detail.to_string()], NEUTRAL));
        if c.scan_outdated == Some(false) {
            let detail = "Every graphics stage, mesh and compute shaders built into pipelines with the game's own root signatures where found.";
            rows.push(line(
                "D3D12 preparation",
                format!("{} of {} prepared", count(c.compiled), count(c.stored)),
                vec![detail.to_string()],
                if c.compiled > 0 && c.compiled == c.stored { OK } else { NEUTRAL },
            ));
        }
    }

    let mut d = Vec::new();
    let (value, tone) = if c.stored == 0 {
        ("Not measured".to_string(), NEUTRAL)
    } else {
        let value = format!("{} of {} prepared", count(c.compiled), count(c.stored));
        (value, if c.compiled == c.stored { OK } else { NEUTRAL })
    };
    if c.compiled > 0 {
        d.push("Prepared shaders passed a D3D11 execution test on the current driver.".to_string());
    }
    if c.stored == 0 && !scan_only {
        d.push(if can_prepare {
            "Prepare shaders searches the game files for bytecode, and the layer captures more during play."
        } else {
            "For D3D11 warm-up, play with the layer on to capture bytecode, then run Prepare shaders."
        }.to_string());
    }
    if c.skipped > 0 {
        d.push(format!("{} skipped during D3D11 preparation.", count(c.skipped)));
    }
    if c.created_only > 0 {
        d.push(format!("{} created with execution still unverified.", count(c.created_only)));
    }
    if c.pending > 0 {
        d.push(format!("{} still to prepare.", count(c.pending)));
    }
    if c.failed > 0 {
        d.push(format!("{} failed preparation.", count(c.failed)));
    }
    if c.scan_outdated == Some(false) {
        if c.unity_shader_objects > 0 {
            let failed = c.unreadable_unity_shader_objects;
            let decoded = c.unity_shader_objects.saturating_sub(failed);
            rows.push(line("Unity shader objects",
                format!("{} of {} objects read", count(decoded), count(c.unity_shader_objects)),
                Vec::new(), if failed > 0 { WARN } else { OK }));
        }
        if c.godot_packs > 0 {
            let (value, detail, tone) = if c.godot_shader_caches > 0 {
                let mut value = format!("{} baked shader stages", count(c.godot_shaders));
                if c.godot_shaders_failed > 0 {
                    value.push_str(&format!(", {} for other platforms or unreadable", count(c.godot_shaders_failed)));
                }
                (value, "Precompiled by the game's export (shader baker).", OK)
            } else if c.godot_locked > 0 {
                // Baked caches may sit in what could not be decrypted.
                ("Unknown".to_string(),
                 "Part of the game's packs is encrypted with a key that was not found.", WARN)
            } else {
                ("None baked".to_string(),
                 "The game compiles its shaders from source while playing; only a pipeline recording can prepare them.", NEUTRAL)
            };
            rows.push(line("Godot shaders", value, vec![detail.to_string()], tone));
            if c.godot_locked > 0 {
                d.push(format!("{} encrypted Godot packs or pack entries could not be opened.", count(c.godot_locked)));
            }
        }
        if c.unreal_libraries_unreadable > 0 {
            rows.push(line("Unreal shader libraries", format!("{} unreadable", count(c.unreal_libraries_unreadable)), Vec::new(), WARN));
        }
        if c.unreal_packages > 0 {
            d.push(format!("Searched {} Unreal packages.", count(c.unreal_packages)));
        }
        if c.locked_unreal_paks > 0 {
            d.push(format!("{} encrypted Unreal archives could not be opened.", c.locked_unreal_paks));
        }
        if c.unreadable_unreal_packages > 0 {
            d.push(format!("{} Unreal packages could not be decoded.", c.unreadable_unreal_packages));
        }
    }
    if let Some(cache) = disk_cache {
        let usage = if cache.bytes == 0 { "0 KB".to_string() } else { size(cache.bytes) };
        d.push(format!("NVIDIA shader cache uses {usage}."));
    }
    if !scan_only {
        rows.push(line("Shaders", value, d, tone));
    }

    // Newly captured shaders from the last recorded game session.
    let (value, tone, d) = match run {
        Some((n, new)) => {
            let mut d = vec![format!("{n} shader creations recorded during play.")];
            if new > 0 {
                d.push("New bytecode was captured for the next preparation.".to_string());
            }
            (format!("{new} new"), if new == 0 { OK } else { WARN }, d)
        }
        None => (
            "Unknown".to_string(),
            NEUTRAL,
            vec!["Play once with the D3D11 layer on to capture shaders created during play.".to_string()],
        ),
    };
    if !scan_only {
        rows.push(line("Last game session", value, d, tone));
    }

    // Damaged: bad store entries, driver refusals, bad containers in the install.
    let mut d = Vec::new();
    if c.damaged > 0 {
        d.push(format!("{} bytecode entries are cut short or fail their checksum; they are left out.", c.damaged));
    }
    if c.failed > 0 {
        d.push(format!("The driver refused {} in the warm-up.", c.failed));
    }
    let bad_files = if c.scan_outdated == Some(false) { c.bad_in_install.unwrap_or(0) } else { 0 };
    if bad_files > 0 {
        d.push(format!("{bad_files} shaders in the game files fail their checksum; the search leaves them out."));
    }
    let tone = if c.damaged > 0 { BAD } else if d.is_empty() { OK } else { WARN };
    let value = if d.is_empty() { "None".to_string() } else { (c.damaged + c.failed + bad_files).to_string() };
    if d.is_empty() {
        d.push(if c.stored > 0 || c.scan_outdated == Some(false) { "No damaged bytecode entries recorded." } else { "Nothing to check yet." }.to_string());
    }
    rows.push(line("Damaged", value, d, tone));

    // Scan freshness and driver compatibility can change independently.
    let mut d = Vec::new();
    if c.scan_outdated == Some(true) {
        let action = if scan_only { "Scan shaders" } else { "Prepare shaders" };
        d.push(format!("Run {action} to refresh the game file scan."));
    }
    if c.old_driver > 0 {
        d.push(format!("{} were compiled with an older driver and must be compiled again.", c.old_driver));
    }
    let tone = if d.is_empty() { OK } else { WARN };
    let value = if d.is_empty() {
        "None"
    } else if c.old_driver > 0 {
        "Driver updated"
    } else {
        "Scan out of date"
    };
    if tone == OK {
        if c.scan_outdated == Some(false) {
            d.push("The search matches the game as installed.".to_string());
        }
        if c.compiled > 0 {
            d.push("The warm-up matches the installed driver.".to_string());
        }
        if d.is_empty() {
            d.push("Nothing to compare yet.".to_string());
        }
    }
    if c.dropped > 0 {
        d.push(format!("{} warm-up entries have no matching bytecode (ignored).", c.dropped));
    }
    rows.push(line("Out of date", value.to_string(), d, tone));

    ShaderState { present: true, native_precompile: native_precompile.is_some(), recording: recording.is_some(),
        can_verify: recording.is_some_and(|status| status.can_play),
        rows: ModelRc::new(VecModel::from(rows)) }
}

/// Caps in millihertz, sorted; `FPS_AUTO` (last) = just below the monitor's refresh rate (VRR).
const FPS_CHOICES: [u32; 10] =
    [0, 30000, 40000, 60000, 90000, 120000, 144000, 165000, 240000, install::FPS_AUTO];

/// Values behind the settings card's choices, for the game it shows.
struct SettingsLists {
    dir: PathBuf,
    /// The game's executable: a save while it runs reaches it at once for live settings (saved_msg).
    exe: Option<PathBuf>,
    /// U1: the Unreal executable the layer loads in (None: not an Unreal game).
    ue_exe: Option<PathBuf>,
    /// U1: memory the streaming profile sizes for (ue_vram_mb).
    ue_vram_mb: u32,
    advanced: advanced::Facts,
    fps: Vec<u32>,
    vram: Vec<u32>,
}

/// U1: the DXGI budget the game had last session (what it can really use);
/// before any session, the size of the biggest card the driver lists.
fn ue_vram_mb(budget_mb: u32) -> u32 {
    if budget_mb > 0 { budget_mb } else { tessera_core::driver::vram_mb() }
}

/// What a save tells the player: a game running now takes `live` settings at once (the layer re-reads
/// tessera.ini, install::LIVE_KEYS); the others wait for its next start.
fn saved_msg(exe: Option<&Path>, live: bool) -> String {
    match (exe.is_some_and(tessera_core::warm::is_running), live) {
        (true, true) => "Saved. Applied to the running game".into(),
        (true, false) => "Saved. Applies the next time the game starts (this setting does not change while it runs)".into(),
        _ => "Saved. Applies the next time the game starts".into(),
    }
}

/// The settings card shown now (None while loading or not installed).
static SETTINGS: Mutex<Option<SettingsLists>> = Mutex::new(None);

/// Choice lists for the settings card; a value set by hand in tessera.ini is
/// kept as an extra entry so the card never rewrites it by accident.
fn game_settings(
    dir: &Path,
    exe: Option<PathBuf>,
    ue_exe: Option<PathBuf>,
    (budget_mb, suggest_mb, peak_mb): (u32, Option<u32>, u32),
    facts: advanced::Facts,
    d3d11: bool,
) -> (GameSettings, SettingsLists) {
    let cur = install::settings(dir);
    // Whole divisors of the current refresh rate (every frame shows for the same
    // number of refreshes), then Auto; the fixed list when the rate is unknown.
    let mut fps: Vec<u32> = match nvidia_limit::refresh_hz() {
        Some(hz) => {
            let mut v: Vec<u32> = nvidia_limit::divisors(hz).into_iter().map(|f| f * 1000).collect();
            v.reverse();
            [vec![0], v, vec![install::FPS_AUTO]].concat()
        }
        None => FPS_CHOICES.to_vec(),
    };
    // Caps from 3 GB up to the real budget (or 12 GB when no session measured it).
    let top = if budget_mb > 0 { budget_mb / 1024 } else { 12 };
    let mut vram: Vec<u32> = std::iter::once(0).chain((3..=top.max(3)).map(|g| g * 1024)).collect();
    for (list, v) in [(&mut fps, cur.fps_limit_mhz), (&mut vram, cur.vram_budget_mb)] {
        if !list.contains(&v) {
            list.push(v);
            list.sort_unstable();
        }
    }
    let labels = |list: &[u32], off: &str, f: &dyn Fn(u32) -> String| -> ModelRc<SharedString> {
        let v: Vec<SharedString> = list.iter().map(|&x| if x == 0 { off.into() } else { f(x).into() }).collect();
        ModelRc::new(VecModel::from(v))
    };
    let idx = |list: &[u32], v: u32| list.iter().position(|&x| x == v).unwrap_or(0) as i32;
    let hint = if let (true, Some(cap)) = (budget_mb > 0, suggest_mb) {
        format!(
            "Windows gives this game {}; the textures it used last time fit in {}.",
            gb(budget_mb),
            gb(cap)
        )
    } else if budget_mb > 0 {
        format!(
            "Windows gives this game {}. A lower cap makes it free memory sooner.",
            gb(budget_mb)
        )
    } else {
        "Makes the game free memory sooner. Play once to see how much it gets.".to_string()
    };
    let dxvk = install::dxvk_installed(dir);
    let blocked = install::dxvk_blocked(dir);
    let mut dxvk_help = String::from(
        "Runs the game's D3D11 on Vulkan with the bundled DXVK (asynchronous shader compilation), with Tessera \
         pacing each frame to the display. Uses more VRAM than D3D11. Change it with the game closed.",
    );
    if let Some(why) = blocked.filter(|_| !dxvk) {
        dxvk_help = format!("{dxvk_help} {why}");
    } else if budget_mb > 0 && peak_mb * 100 > budget_mb * 85 {
        dxvk_help = format!(
            "{dxvk_help} Last session used {} of the {} this game gets: with DXVK it may run out of VRAM and stutter.",
            gb(peak_mb),
            gb(budget_mb)
        );
    } else if budget_mb == 0 && (1..=6144).contains(&tessera_core::driver::vram_mb()) {
        // Before any session: a small card is the case DXVK's extra VRAM hurts most.
        dxvk_help = format!(
            "{dxvk_help} This card has {}: play once without DXVK to see how much this game uses.",
            gb(tessera_core::driver::vram_mb())
        );
    }
    let gs = GameSettings {
        present: true,
        process: cur.process,
        residency: cur.residency,
        priority_blocked: facts.priority_blocked,
        flip_model: cur.flip_model,
        rt_recycle: cur.rt_recycle,
        ue_streaming: cur.ue_streaming,
        upscale_available: ue_exe.is_some(),
        upscaler_index: cur.upscaler as i32,
        upscale_index: upscale_index(cur.upscale_pct),
        upscaler_preset_index: UPSCALER_PRESETS.iter().position(|&p| p == cur.upscaler_preset).unwrap_or(0) as i32,
        upscaler_sharpness: cur.upscaler_sharpness as i32,
        d3d11,
        dxvk,
        dxvk_enabled: d3d11 && (dxvk || blocked.is_none()),
        dxvk_help: dxvk_help.into(),
        fps_options: labels(&fps, "Off", &|x| {
            if x == install::FPS_AUTO { "Auto (below refresh)".into() } else { format!("{} fps", install::format_fps(x)) }
        }),
        fps_index: idx(&fps, cur.fps_limit_mhz),
        vram_options: labels(&vram, "Off", &|x| {
            if x % 1024 == 0 { format!("{} GB", x / 1024) } else { format!("{x} MB") }
        }),
        vram_index: idx(&vram, cur.vram_budget_mb),
        vram_hint: hint.into(),
        advanced: facts.view(install::advanced_settings(dir)),
    };
    (gs, SettingsLists {
        dir: dir.to_path_buf(), exe, ue_exe, ue_vram_mb: ue_vram_mb(budget_mb), fps, vram, advanced: facts,
    })
}

struct NativePrecompileView {
    last_result: Option<String>,
}

#[derive(Default)]
struct GameView {
    session: SessionInfo,
    /// Last session: VRAM budget, suggested cap, peak use (MB).
    budget: (u32, Option<u32>, u32),
    run: Option<(u64, u64)>,
    facts: Option<advanced::Facts>,
    shader_checks: Option<[ShaderCheck; 4]>,
    native_precompilers: [Option<NativePrecompileView>; 4],
    recordings: [Option<tessera_core::recording::Status>; 4],
    pak_key: Option<Option<(tessera_core::scan::PakKeySource, bool)>>,
    disk_cache: Option<tessera_core::driver::NvidiaGameCache>,
    /// Q1: the upscaler DLLs the game ships (none listed for anti-cheat games).
    upscalers: Vec<upscalers::Found>,
}

fn is_unreal(game: &GameInfo) -> bool {
    matches!(game.engine, tessera_core::engine::Engine::Unreal { .. })
}

impl GameView {
    fn read(game: &GameInfo, nvidia: Option<&tessera_core::driver::NvidiaCacheIndex>) -> Self {
        let Some(exe) = &game.exe else { return Self::default() };
        let root = Some(game.entry.root.as_path());
        let (session, budget, run) = session_info(exe);
        let gpus = tessera_core::driver::gpus();
        let facts = game.exe_dir().filter(|_| game.install.is_installed())
            .map(|dir| advanced::Facts::read(exe, dir, root, session.tiled_tier, &gpus));
        let drivers: Vec<_> = gpus.iter()
            .filter_map(|g| tessera_core::driver::umd_version(&g.driver_version))
            .collect();
        let key = shader_check::has_scan(exe).then(|| scan::current_key(exe, &game.entry.root));
        Self {
            session, budget, run, facts,
            shader_checks: Some(ShaderApi::SELECTABLE.map(|api| shader_check::check_for(exe, api, key.as_deref(), &drivers))),
            native_precompilers: ShaderApi::SELECTABLE.map(|api| {
                pipeline_warm::NativePrecompiler::detect(exe, api).map(|native| NativePrecompileView {
                    last_result: native.last_result(exe),
                })
            }),
            recordings: ShaderApi::SELECTABLE.map(|api| tessera_core::recording::status(exe, api)),
            pak_key: is_unreal(game).then(|| tessera_core::scan::unreal_key_status(exe)),
            disk_cache: nvidia.and_then(|index| index.game(exe)),
            upscalers: if game.anticheat.is_empty() { upscalers::find(&game.entry.root) } else { Vec::new() },
        }
    }
}

/// The anti-cheat game shown now and the FPS limits its driver-profile row offers.
static DRIVER_LIMIT: Mutex<Option<(PathBuf, Vec<u32>)>> = Mutex::new(None);

/// Q2: the upscaler mode row's index for a render scale (install::UPSCALE_PCT; Native when unknown).
fn upscale_index(pct: u32) -> i32 {
    install::UPSCALE_PCT.iter().position(|&p| p == pct).unwrap_or(0) as i32
}

/// Q2: the DLSS presets the layer's row offers (`upscaler_preset`): default, J, K, L, M.
const UPSCALER_PRESETS: [u32; 5] = [0, 10, 11, 12, 13];

fn has_nvidia() -> bool {
    static NVIDIA: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *NVIDIA.get_or_init(|| {
        tessera_core::driver::gpus().iter().any(|g| g.vendor == tessera_core::driver::Vendor::Nvidia)
    })
}

/// The NVIDIA driver profile limit, for anti-cheat games (the layer never goes in).
fn driver_limit_view(game: &GameInfo) -> (DriverLimit, Option<(PathBuf, Vec<u32>)>) {
    let Some(exe) = game.exe.clone().filter(|_| !game.anticheat.is_empty() && has_nvidia()) else {
        return (DriverLimit::default(), None);
    };
    let refresh = nvidia_limit::refresh_hz();
    let applied = nvidia_limit::applied(&exe);
    let mut fps: Vec<u32> = refresh.map(nvidia_limit::divisors).unwrap_or_else(|| vec![60, 120]);
    fps.extend(applied.filter(|a| !fps.contains(a)));
    fps.push(0);
    fps.sort_unstable();
    let options: Vec<SharedString> =
        fps.iter().map(|&f| if f == 0 { "Off".into() } else { format!("{f} fps").into() }).collect();
    let index = fps.iter().position(|&f| f == applied.unwrap_or(0)).unwrap_or(0) as i32;
    let divides = refresh.map_or(String::new(), |r| {
        format!(" These limits divide the {r} Hz refresh, so every frame shows for the same time.")
    });
    let help = format!(
        "Written to the game's NVIDIA driver profile with V-Sync and Low Latency Mode on, like the NVIDIA \
         Control Panel does: nothing enters the game.{divides} Change it with the game closed; Off puts the \
         profile back as it was."
    );
    let view = DriverLimit { present: true, options: ModelRc::new(VecModel::from(options)), index, help: help.into() };
    (view, Some((exe, fps)))
}


/// The game shown now: its root, executable (for the DLSS driver profile) and the presets offered.
static UPSCALERS: Mutex<Option<(PathBuf, Option<PathBuf>, Vec<u32>)>> = Mutex::new(None);

/// DLSS presets offered: game default, the newest the DLL has, then the transformer models.
const DLSS_PRESETS: [u32; 6] = [0, nvidia_limit::DLSS_PRESET_LATEST, 10, 11, 12, 13];

fn dlss_preset_name(p: u32) -> String {
    match p {
        0 => "Game default".into(),
        nvidia_limit::DLSS_PRESET_LATEST => "Latest".into(),
        1..=26 => format!("Preset {}", (b'A' + (p - 1) as u8) as char),
        _ => format!("{p}"),
    }
}

/// Q1: the upscaler DLLs the game ships and the DLSS preset in its driver profile.
fn upscalers_view(exe: Option<&Path>, found: &[upscalers::Found]) -> (Upscalers, Vec<u32>) {
    if found.is_empty() {
        return (Upscalers::default(), Vec::new());
    }
    let swapped = found.iter().any(upscalers::Found::swapped);
    let names: Vec<String> = found.iter().map(|f| {
        let family = match f.family {
            upscalers::Family::Dlss => "DLSS",
            upscalers::Family::Xess => "XeSS",
            upscalers::Family::Fsr => "FSR",
        };
        let name = f.path.file_name().map_or_else(String::new, |n| n.to_string_lossy().into_owned());
        match f.original_version {
            Some(o) => format!("{family} {name} {} (was {})", upscalers::version_text(f.version), upscalers::version_text(Some(o))),
            None => format!("{family} {name} {}", upscalers::version_text(f.version)),
        }
    }).collect();
    let help = format!(
        "In this game: {}. On: the current official DLLs (downloaded once from NVIDIA, Intel and AMD, each \
         checked by its SHA-256) replace these; ones already as new are left alone. Off: the originals come \
         back. Change it with the game closed.",
        names.join("; ")
    );
    let dlss = has_nvidia() && found.iter().any(|f| f.family == upscalers::Family::Dlss) && exe.is_some();
    let mut presets = DLSS_PRESETS.to_vec();
    let applied = exe.and_then(nvidia_limit::dlss_applied);
    presets.extend(applied.filter(|a| !presets.contains(a)));
    let index = presets.iter().position(|&p| p == applied.unwrap_or(0)).unwrap_or(0) as i32;
    let options: Vec<SharedString> = presets.iter().map(|&p| dlss_preset_name(p).into()).collect();
    let view = Upscalers {
        present: true,
        swapped,
        help: help.into(),
        dlss,
        presets: ModelRc::new(VecModel::from(options)),
        preset_index: index,
        preset_help: "Written to the game's NVIDIA driver profile, like the NVIDIA app's DLSS override: the \
            game's DLSS runs with this preset. K and J: transformer models for quality and balanced; L and M: \
            for performance and ultra performance. Change it with the game closed; Game default puts the \
            profile back as it was."
            .into(),
    };
    (view, presets)
}

/// Swaps the game's upscaler DLLs (downloading the official ones first) or puts the originals back.
fn upscalers_action(ui: &MainWindow, state: &Shared, view_idx: i32, on: bool) {
    if ui.get_busy() {
        return;
    }
    let target = {
        let st = state.lock().unwrap();
        st.view.get(view_idx as usize).map(|&gi| (st.games[gi].entry.root.clone(), st.games[gi].exe.clone()))
    };
    let Some((root, exe)) = target else { return };
    if exe.as_deref().is_some_and(tessera_core::warm::is_running) {
        ui.set_status_text("Close the game first: its upscaler DLLs are changed only while it is not running".into());
        return;
    }
    ui.set_busy(true);
    ui.set_status_text(if on { "Downloading and swapping upscaler DLLs…" } else { "Putting the original upscaler DLLs back…" }.into());
    let weak = ui.as_weak();
    let state = state.clone();
    std::thread::spawn(move || {
        let msg = if on {
            let found = upscalers::find(&root);
            match upscalers::fetch(&upscalers::needed(&found)).and_then(|()| upscalers::swap(&found)) {
                Ok(r) if r.swapped.is_empty() => "The game's upscaler DLLs are already current".to_string(),
                Ok(r) => format!("{} upscaler DLL(s) updated; the originals are kept beside them", r.swapped.len()),
                Err(e) => format!("Could not update the upscaler DLLs: {e}"),
            }
        } else {
            match upscalers::restore(&root) {
                Ok(n) => format!("{n} original upscaler DLL(s) back"),
                Err(e) => format!("Could not put the upscaler DLLs back: {e}"),
            }
        };
        let _ = weak.upgrade_in_event_loop(move |ui| {
            ui.set_busy(false);
            let mut st = state.lock().unwrap();
            match visible_index(&st, &root).filter(|_| st.shown_root.as_ref() == Some(&root)) {
                Some(i) => request_view(&ui, &state, &mut st, i, true), // the switch shows what is on disk
                None => {
                    invalidate_view(&mut st, &root);
                    start_view_worker(&ui, &state, &mut st);
                }
            }
            ui.set_status_text(msg.into());
        });
    });
}
static SESSION_GEN: AtomicU64 = AtomicU64::new(0);

fn visible_index(st: &State, root: &Path) -> Option<i32> {
    st.view.iter().position(|&gi| st.games[gi].entry.root == root).map(|i| i as i32)
}

fn show_requested_view(ui: &MainWindow, st: &mut State) {
    let Some(root) = st.requested_root.as_ref() else { return };
    let Some(index) = visible_index(st, root) else { return };
    let Some(view) = st.ready_views.get(root) else { return };
    let game = &st.games[st.view[index as usize]];
    let (settings, lists) = match (view.facts, game.exe_dir()) {
        (Some(facts), Some(dir)) => {
            let ue_exe = game.exe.clone().filter(|_| is_unreal(game) && game.scan.architecture == Some(Architecture::X64));
            let (settings, lists) =
                game_settings(dir, game.exe.clone(), ue_exe, view.budget, facts, game.layer_proxy() == Some(install::PROXY_D3D11));
            (settings, Some(lists))
        }
        _ => (GameSettings::default(), None),
    };
    let shaders = view.shader_checks.as_ref().map_or_else(ShaderStates::default, |checks| {
        let render = |i: usize| {
            shader_state(&checks[i], view.run, can_prepare(game), ShaderApi::SELECTABLE[i],
                view.native_precompilers[i].as_ref(),
                view.recordings[i].as_ref(),
                view.pak_key, view.disk_cache.as_ref())
        };
        let [d3d11, d3d12, vulkan, opengl] = std::array::from_fn(render);
        ShaderStates { d3d11, d3d12, vulkan, opengl }
    });

    let (driver_limit, driver_lists) = driver_limit_view(game);
    let (upscalers, presets) = upscalers_view(game.exe.as_deref(), &view.upscalers);

    // Publish the models and selection together before the next frame.
    SESSION_GEN.fetch_add(1, Ordering::Relaxed);
    *SETTINGS.lock().unwrap() = lists;
    *DRIVER_LIMIT.lock().unwrap() = driver_lists;
    *UPSCALERS.lock().unwrap() = Some((game.entry.root.clone(), game.exe.clone(), presets));
    ui.set_session(view.session.clone());
    ui.set_settings(settings);
    ui.set_driver_limit(driver_limit);
    ui.set_upscalers(upscalers);
    ui.set_shader_states(shaders);
    ui.set_selected(index);
    st.shown_root = st.requested_root.take();
    st.settings_sync = game.install.is_installed().then(|| (game.clone(), view.budget.0));
}

enum ViewJob {
    Read(GameInfo, u64),
    SyncSettings(GameInfo, u32),
}

fn next_view_job(st: &mut State) -> Option<ViewJob> {
    let unread = |game: &&GameInfo| !st.ready_views.contains_key(&game.entry.root);
    if let Some(game) = st.requested_root.iter().chain(&st.hovered_root)
        .find_map(|root| st.games.iter().filter(unread).find(|game| &game.entry.root == root)) {
        return Some(ViewJob::Read(game.clone(), st.view_epoch));
    }
    if let Some((game, budget)) = st.settings_sync.take() {
        return Some(ViewJob::SyncSettings(game, budget));
    }
    st.games.iter().find(unread).map(|game| ViewJob::Read(game.clone(), st.view_epoch))
}

fn start_view_worker(ui: &MainWindow, state: &Shared, st: &mut State) {
    if st.view_worker_running {
        return;
    }
    st.view_worker_running = true;
    let weak = ui.as_weak();
    let state = state.clone();
    // The DXCache index is rebuilt once per refresh (epoch), not once per game.
    let mut nvidia: Option<(u64, Option<tessera_core::driver::NvidiaCacheIndex>)> = None;
    std::thread::spawn(move || loop {
        let job = {
            let mut st = state.lock().unwrap();
            let Some(job) = next_view_job(&mut st) else {
                st.view_worker_running = false;
                return;
            };
            job
        };
        match job {
            ViewJob::Read(game, epoch) => {
                if nvidia.as_ref().is_none_or(|(built, _)| *built != epoch) {
                    nvidia = Some((epoch, tessera_core::driver::nvidia_cache_index()));
                }
                let view = GameView::read(&game, nvidia.as_ref().and_then(|(_, index)| index.as_ref()));
                let mut st = state.lock().unwrap();
                if epoch != st.view_epoch {
                    continue;
                }
                let root = game.entry.root;
                let requested = st.requested_root.as_ref() == Some(&root);
                st.ready_views.insert(root, view);
                if requested {
                    let state = state.clone();
                    let _ = weak.upgrade_in_event_loop(move |ui| {
                        let mut st = state.lock().unwrap();
                        show_requested_view(&ui, &mut st);
                        start_view_worker(&ui, &state, &mut st);
                    });
                }
            }
            ViewJob::SyncSettings(game, budget) => {
                if let Some((dir, exe)) = game.exe_dir().zip(game.exe.as_deref()) {
                    if is_unreal(&game) && game.scan.architecture == Some(Architecture::X64) {
                        let _ = install::apply_ue_cvars(dir, exe, ue_vram_mb(budget));
                    }
                }
            }
        }
    });
}

fn request_view(ui: &MainWindow, state: &Shared, st: &mut State, index: i32, refresh: bool) {
    let Some(&gi) = st.view.get(index as usize) else { return };
    let root = st.games[gi].entry.root.clone();
    if refresh {
        invalidate_view(st, &root);
    } else if st.shown_root.as_ref() == Some(&root) && ui.get_selected() == index &&
        st.requested_root.as_ref() != Some(&root) {
        st.requested_root = None;
        return;
    }
    st.requested_root = Some(root);
    show_requested_view(ui, st);
    start_view_worker(ui, state, st);
}

fn invalidate_view(st: &mut State, root: &Path) {
    st.ready_views.remove(root);
    st.view_epoch += 1;
    if st.settings_sync.as_ref().is_some_and(|(game, _)| game.entry.root == root) {
        st.settings_sync = None;
    }
}

fn apply_view(ui: &MainWindow, st: &mut State) {
    let f = st.filter.to_lowercase();
    st.view = (0..st.games.len()).filter(|&i| f.is_empty() || st.games[i].entry.name.to_lowercase().contains(&f)).collect();
    let rows: Vec<GameRow> = st.view.iter().map(|&i| {
        let game = &st.games[i];
        row(game, st.icons.get(&game.entry.root))
    }).collect();
    ui.set_games(ModelRc::new(VecModel::from(rows)));
    ui.set_selected(st.shown_root.as_deref().and_then(|root| visible_index(st, root)).unwrap_or(-1));
    if st.requested_root.as_deref().is_some_and(|root| visible_index(st, root).is_none()) {
        st.requested_root = None;
    }
}

fn refresh(ui: &MainWindow, state: &Shared, added: Option<String>) {
    ui.set_busy(true);
    ui.set_status_text("Looking for games…".into());
    let weak = ui.as_weak();
    let state = state.clone();
    let folders = state.lock().unwrap().folders.clone();
    let folder_model = |paths: &[PathBuf]| ModelRc::new(VecModel::from(
        paths.iter().map(|path| SharedString::from(path.to_string_lossy().as_ref())).collect::<Vec<_>>(),
    ));
    ui.set_game_folders(folder_model(&folders.games));
    ui.set_library_folders(folder_model(&folders.libraries));
    ui.set_legacy_folders(folder_model(&folders.legacy));
    std::thread::spawn(move || {
        let t = std::time::Instant::now();
        let games = tessera_core::analyze_all(tessera_core::library::discover_with_folders(
            &folders.legacy, &folders.games, &folders.libraries,
        ));
        let icons = games.iter()
            .filter_map(|game| Some((game.entry.root.clone(), art::icon(game)?))).collect();
        let updated = update_installed_layers(&games);
        let ms = t.elapsed().as_millis();
        let _ = weak.upgrade_in_event_loop(move |ui| {
            let mut st = state.lock().unwrap();
            let n = games.len();
            st.games = games;
            st.icons = icons;
            st.ready_views.clear();
            st.view_epoch += 1;
            st.settings_sync = None;
            apply_view(&ui, &mut st);
            let added_index = added.as_ref().and_then(|key| st.view.iter().position(|&gi| {
                tessera_core::library::install_key(&st.games[gi].entry.root) == *key
            })).map(|i| i as i32);
            // TESSERA_SELECT=<name part>: preselect a game (scripted screenshots).
            let scripted_index = if let (true, Ok(want)) = (ui.get_selected() < 0 && added_index.is_none(), std::env::var("TESSERA_SELECT")) {
                let want = want.to_lowercase();
                let index = st.view.iter().position(|&gi| st.games[gi].entry.name.to_lowercase().contains(&want));
                if index.is_some() {
                    // TESSERA_TAB=<0..4>: open that tab (4 = Textures) (scripted screenshots).
                    if let Some(t) = std::env::var("TESSERA_TAB").ok().and_then(|v| v.parse().ok()) {
                        ui.set_tab(t);
                    }
                }
                index.map(|i| i as i32)
            } else {
                None
            };
            if let Some(i) = added_index.or(scripted_index).or_else(|| {
                st.requested_root.as_deref().and_then(|root| visible_index(&st, root))
            }).or_else(|| (ui.get_selected() >= 0).then(|| ui.get_selected())) {
                st.requested_root = st.view.get(i as usize).map(|&gi| st.games[gi].entry.root.clone());
            }
            start_view_worker(&ui, &state, &mut st);
            ui.set_busy(false);
            let note = if updated > 0 { format!(", layer updated in {updated}") } else { String::new() };
            ui.set_status_text(format!("{n} games found in {ms} ms{note}").into());
        });
    });
}

fn app_dir() -> PathBuf {
    std::env::current_exe().ok().and_then(|p| p.parent().map(Path::to_path_buf)).unwrap_or_default()
}

fn payload_path(architecture: Architecture, proxy: &str) -> PathBuf {
    let x86 = architecture == Architecture::X86;
    app_dir().join(match proxy {
        install::PROXY_DXGI => if x86 { PAYLOAD_DXGI_X86 } else { PAYLOAD_DXGI },
        install::PROXY_VULKAN => if x86 { PAYLOAD_VULKAN_X86 } else { PAYLOAD_VULKAN },
        _ => if x86 { PAYLOAD_D3D11_X86 } else { PAYLOAD_D3D11 },
    })
}

/// The bundled DXVK and the Vulkan layer for a game of `architecture`.
fn dxvk_files(architecture: Architecture) -> install::DxvkFiles {
    let x86 = architecture == Architecture::X86;
    let dxvk = app_dir().join("dxvk").join(if x86 { "x32" } else { "x64" });
    install::DxvkFiles {
        d3d11: dxvk.join("d3d11.dll"),
        dxgi: dxvk.join("dxgi.dll"),
        vklayer: app_dir().join(if x86 { "tessera_vklayer_x86.dll" } else { install::VKLAYER }),
        vklayer_json: app_dir().join(install::VKLAYER_JSON),
    }
}

/// S1 + S5: finds shader bytecode in the install files (again only when the
/// install changed), then compiles everything stored in the driver, off the
/// UI thread.
fn warm_action(ui: &MainWindow, state: &Shared, view_idx: i32, api: SharedString) {
    use tessera_core::pe::ApiSet;
    if ui.get_busy() {
        return;
    }
    let Some((exe, root, scope, architecture)) = ({
        let st = state.lock().unwrap();
        st.view.get(view_idx as usize).and_then(|&gi| {
            let g = &st.games[gi];
            let apis = g.graphics_apis();
            let scope = match api.as_str() {
                "D3D11" if can_prepare(g) => ShaderApi::D3d11,
                "D3D12" if apis.has(ApiSet::D3D12) => ShaderApi::D3d12,
                "Vulkan" if apis.has(ApiSet::VULKAN) => ShaderApi::Vulkan,
                "OpenGL" if apis.has(ApiSet::OPENGL) => ShaderApi::OpenGl,
                _ => return None,
            };
            g.exe.clone().map(|e| (e, g.entry.root.clone(), scope, g.scan.architecture))
        })
    }) else {
        return;
    };
    ui.set_busy(true);
    ui.set_shader_progress_active(true);
    ui.set_shader_progress(-1.0);
    ui.set_shader_progress_label("".into());
    ui.set_status_text(format!("Preparing {api} shaders…").into());
    let (weak, state) = (ui.as_weak(), state.clone());
    std::thread::spawn(move || {
        // Both read files on disk; keep them off the UI thread.
        let mut recording = tessera_core::recording::status(&exe, scope).is_some();
        let native = pipeline_warm::NativePrecompiler::detect(&exe, scope);
        let prepare = matches!(scope, ShaderApi::D3d11 | ShaderApi::D3d12) || native.is_some() || recording;
        let t0 = std::time::Instant::now();
        let status = |m: &'static str| {
            let _ = weak.upgrade_in_event_loop(move |ui| ui.set_status_text(m.into()));
        };
        if !prepare { status("Scanning shaders…"); }
        let running = tessera_core::warm::is_running(&exe);
        let missing_d3d12_store = scope == ShaderApi::D3d12 && !tessera_core::warm::d3d12_store_exists(&exe);
        let scan_error = if !recording && native.is_none() && !running
            && (!prepare || missing_d3d12_store || !scan::up_to_date_for(&exe, &root, scope))
        {
            status("Searching the game files for shaders (read only)…");
            scan_isolated(&exe, &root, scope).err()
        } else {
            None
        };
        // Vulkan: compute pipelines made from the scanned SPIR-V join the recording (or start one).
        let mut scanned_note = None;
        if scope == ShaderApi::Vulkan && native.is_none() && !running && scan_error.is_none()
            && scan::up_to_date_for(&exe, &root, scope)
        {
            status("Building Vulkan pipelines from the scanned shaders…");
            match tessera_core::recording::add_scanned_vulkan(&exe) {
                Ok(_) => recording = true,
                Err(error) => scanned_note = Some(format!(" Pipelines from the scan: {error}.")),
            }
        }
        let stall = |s: u64| {
            let m = format!("Warming shaders: the driver has been on one shader for {s} s (left running, it may finish)…");
            let _ = weak.upgrade_in_event_loop(move |ui| ui.set_status_text(m.into()));
        };
        let msg = if recording {
            status("Replaying recorded pipelines…");
            match tessera_core::recording::prepare(&exe, scope, &app_dir()) {
                Ok(summary) => summary,
                Err(error) => format!("Pipeline replay failed ({error})."),
            }
        } else if let Some(native) = native {
            status("Running the game's offline precompiler…");
            match native.run(&exe) {
                Ok(stats) => format!("{api} precompile: {stats} ({:.1} s).", t0.elapsed().as_secs_f64()),
                Err(e) => format!("{api} preparation failed ({e})."),
            }
        } else if !prepare {
            if running { "Close the game before scanning shaders.".to_string() }
            else if let Some(e) = scan_error { format!("{api} shader scan failed ({e}).") }
            else if let Some(path) = scan::export_path_for(&exe, scope) {
                format!("{api} shader scan complete. Export saved to {}.", path.display())
            } else {
                format!("{api} shader scan complete.")
            }
        } else if scope != ShaderApi::D3d11 && scan_error.is_some() {
            format!("{api} shader scan failed ({}).", scan_error.unwrap())
        } else {
            status("Warming shaders (outside the game)…");
            let helper = if architecture == Some(Architecture::X86) {
                tessera_core::warm::WARM_EXE_X86
            } else {
                tessera_core::warm::WARM_EXE
            };
            let progress = |done: u64, total: u64| {
                let label = format!("{done} / {total}");
                let value = (done as f64 / total as f64) as f32;
                let _ = weak.upgrade_in_event_loop(move |ui| {
                    ui.set_shader_progress(value);
                    ui.set_shader_progress_label(label.into());
                });
            };
            let helper = app_dir().join(helper);
            if scope == ShaderApi::D3d12 {
                match tessera_core::warm::run_d3d12(&exe, &helper, &stall, &progress) {
                    Ok(stats) if stats.ok + stats.failed == 0 => "No D3D12 shaders to build.".into(),
                    Ok(stats) => format!("D3D12 pipelines: {} shaders prepared, {} failed, {} without a pairing ({:.1} s).",
                        stats.ok, stats.failed, stats.skipped, t0.elapsed().as_secs_f64()),
                    Err(e) => format!("D3D12 preparation failed ({e})."),
                }
            } else {
                let scan_status = scan_error.map(|e| format!("search failed ({e}), ")).unwrap_or_default();
                match tessera_core::warm::run_with_progress(&exe, &helper, &stall, &progress) {
                    Ok(_) => {
                        let drivers: Vec<_> = tessera_core::driver::gpus()
                            .iter()
                            .filter_map(|gpu| tessera_core::driver::umd_version(&gpu.driver_version))
                            .collect();
                        let w = tessera_core::shader_check::check(&exe, None, &drivers);
                        format!(
                            "Shaders: {scan_status}{} exercised, {} created only, {} pending, {} failed ({:.1} s)",
                            w.compiled,
                            w.created_only,
                            w.pending,
                            w.failed,
                            t0.elapsed().as_secs_f64()
                        )
                    }
                    Err(e) => format!("Shaders: {scan_status}{e}"),
                }
            }
        };
        let msg = msg + scanned_note.as_deref().unwrap_or("");
        let _ = weak.upgrade_in_event_loop(move |ui| {
            ui.set_busy(false);
            ui.set_shader_progress_active(false);
            ui.set_status_text(msg.into());
            // The selection may have moved while this ran: reload only this game.
            let mut st = state.lock().unwrap();
            let sel = ui.get_selected();
            let same = st.view.get(sel as usize).is_some_and(|&gi| st.games[gi].exe.as_deref() == Some(&exe));
            if same {
                request_view(&ui, &state, &mut st, sel, true);
            } else if let Some(game) = st.games.iter().find(|g| g.exe.as_deref() == Some(&exe)) {
                let root = game.entry.root.clone();
                invalidate_view(&mut st, &root);
                start_view_worker(&ui, &state, &mut st);
            }
        });
    });
}

fn recording_api(api: &str) -> Option<ShaderApi> {
    match api {
        "D3D12" | "d3d12" => Some(ShaderApi::D3d12),
        "Vulkan" | "vulkan" => Some(ShaderApi::Vulkan),
        _ => None,
    }
}

fn import_recording_action(ui: &MainWindow, state: &Shared, view_idx: i32, api: SharedString) {
    if ui.get_busy() { return; }
    let Some(scope) = recording_api(api.as_str()) else { return };
    let exe = {
        let st = state.lock().unwrap();
        st.view.get(view_idx as usize).and_then(|&gi| st.games[gi].exe.clone())
    };
    let Some(exe) = exe else { return };
    let Some(path) = rfd::FileDialog::new().set_title("Import pipeline recording")
        .add_filter("Tessera recordings", &["td12", "tvc", "capture"]).pick_file() else { return };
    ui.set_busy(true);
    ui.set_status_text("Importing pipeline recording…".into());
    let (weak, state) = (ui.as_weak(), state.clone());
    std::thread::spawn(move || {
        let result = tessera_core::recording::import(&exe, scope, &path);
        let message = match result {
            Ok(count) => format!("{count} unique pipelines in the {api} recording."),
            Err(error) => format!("Pipeline import failed ({error})."),
        };
        let _ = weak.upgrade_in_event_loop(move |ui| {
            finish_recording_action(&ui, &state, &exe, message);
        });
    });
}

fn finish_recording_action(ui: &MainWindow, state: &Shared, exe: &Path, message: String) {
    ui.set_busy(false);
    ui.set_status_text(message.into());
    let mut st = state.lock().unwrap();
    let sel = ui.get_selected();
    if st.view.get(sel as usize).is_some_and(|&gi| st.games[gi].exe.as_deref() == Some(exe)) {
        request_view(ui, state, &mut st, sel, true);
    } else if let Some(game) = st.games.iter().find(|game| game.exe.as_deref() == Some(exe)) {
        let root = game.entry.root.clone();
        invalidate_view(&mut st, &root);
        start_view_worker(ui, state, &mut st);
    }
}

fn pipeline_session_action(ui: &MainWindow, state: &Shared, index: i32, api: SharedString, verify: bool) {
    if ui.get_busy() { return; }
    let Some(scope) = recording_api(api.as_str()) else { return };
    if verify && scope != ShaderApi::Vulkan { return; }
    let game = {
        let st = state.lock().unwrap();
        st.view.get(index as usize).and_then(|&i| {
            let game = &st.games[i];
            if !game.anticheat.is_empty() { return None; }
            game.exe.clone().map(|exe| (exe, game.entry.root.clone()))
        })
    };
    let Some((exe, root)) = game else { return };
    if !verify && scope == ShaderApi::D3d12 {
        let answer = rfd::MessageDialog::new()
            .set_title("Record D3D12 pipelines")
            .set_description("Tessera opens the game with its recorder and removes the temporary d3d12.dll when the game closes.")
            .set_buttons(rfd::MessageButtons::OkCancel).show();
        if answer != rfd::MessageDialogResult::Ok { return; }
    }
    ui.set_busy(true);
    ui.set_status_text(if verify { "Playing with the prepared Vulkan cache…" } else { "Recording pipelines while the game is open…" }.into());
    let (weak, state) = (ui.as_weak(), state.clone());
    std::thread::spawn(move || {
        use tessera_core::recording_session;
        let result = if verify {
            recording_session::play_vulkan(&exe, &root, &app_dir())
        } else {
            recording_session::record(&exe, &root, scope, &app_dir())
                .map(|count| format!("{count} unique {api} pipelines recorded."))
        };
        let message = result.unwrap_or_else(|error| format!("Pipeline session failed ({error})."));
        let _ = weak.upgrade_in_event_loop(move |ui| {
            finish_recording_action(&ui, &state, &exe, message);
        });
    });
}

fn clear_shader_action(ui: &MainWindow, state: &Shared, view_idx: i32) {
    if ui.get_busy() {
        return;
    }
    let Some((exe, root, name, shared_with, nvidia)) = ({
        let st = state.lock().unwrap();
        st.view.get(view_idx as usize).and_then(|&gi| {
            let game = &st.games[gi];
            let exe = game.exe.clone()?;
            // NVIDIA cache files only name the executable, not its folder.
            let shared_with: Vec<String> = st.games.iter().enumerate()
                .filter(|&(i, other)| i != gi && other.exe.as_ref().is_some_and(|o| o.file_name()
                    .zip(exe.file_name())
                    .is_some_and(|(a, b)| a.eq_ignore_ascii_case(b))))
                .map(|(_, other)| other.entry.name.clone())
                .collect();
            // Counted by the view worker; the dialog must not rescan DXCache on the UI thread.
            let nvidia = st.ready_views.get(&game.entry.root).and_then(|v| v.disk_cache.as_ref())
                .map_or((0, 0), |c| (c.files, c.bytes));
            Some((exe, game.entry.root.clone(), game.entry.name.clone(), shared_with, nvidia))
        })
    }) else {
        return;
    };
    let exe_name = exe.file_name().unwrap_or_default().to_string_lossy().into_owned();
    let driver = shared_with.is_empty();
    let description = if driver {
        format!("Clear Tessera's shader data for {name} and {} NVIDIA cache file(s) ({:.1} MiB) named after {exe_name}? Other programs with an executable named {exe_name} that are not in the library lose their NVIDIA cache too.",
            nvidia.0, nvidia.1 as f64 / (1024.0 * 1024.0))
    } else {
        format!("Clear Tessera's shader data for {name}? The NVIDIA cache is kept because {} also use(s) an executable named {exe_name}.",
            shared_with.join(", "))
    };
    let answer = rfd::MessageDialog::new()
        .set_title("Clear shader cache")
        .set_description(description)
        .set_level(rfd::MessageLevel::Warning)
        .set_buttons(rfd::MessageButtons::OkCancel)
        .show();
    if answer != rfd::MessageDialogResult::Ok {
        return;
    }
    ui.set_busy(true);
    ui.set_status_text("Clearing shader cache…".into());
    let (weak, state) = (ui.as_weak(), state.clone());
    std::thread::spawn(move || {
        let msg = match tessera_core::warm::clear_shader_cache(&exe, driver) {
            Ok(0) => format!("No matching shader cache files for {name}."),
            Ok(_) if driver => format!("Cleared Tessera shader data and matching NVIDIA cache files for {name}."),
            Ok(_) => format!("Cleared Tessera shader data for {name}; the shared NVIDIA cache was kept."),
            Err(e) => format!("Could not clear the shader cache: {e}"),
        };
        let _ = weak.upgrade_in_event_loop(move |ui| {
            ui.set_busy(false);
            ui.set_status_text(msg.into());
            let mut st = state.lock().unwrap();
            if st.shown_root.as_ref() == Some(&root) {
                request_view(&ui, &state, &mut st, ui.get_selected(), true);
            } else {
                invalidate_view(&mut st, &root);
                start_view_worker(&ui, &state, &mut st);
            }
        });
    });
}

fn proxy_api_name(proxy: &str) -> &'static str {
    match proxy {
        install::PROXY_DXGI => "D3D12",
        install::PROXY_VULKAN => "Vulkan",
        _ => "D3D11",
    }
}

/// Reinstalls the layer of the selected game under the proxy of another API.
fn layer_api_action(ui: &MainWindow, state: &Shared, view_idx: i32, api: &str) {
    let mut st = state.lock().unwrap();
    let Some(&gi) = st.view.get(view_idx as usize) else { return };
    let g = &st.games[gi];
    let Some(dir) = g.exe_dir().map(Path::to_path_buf) else { return };
    let Some(proxy) = g.layer_proxies().into_iter().find(|&p| proxy_api_name(p) == api) else { return };
    let Some(architecture) = g.scan.architecture else { return };
    if !g.install.is_installed() || g.layer_proxy() == Some(proxy) || !g.can_install() {
        return;
    }
    if g.exe.as_deref().is_some_and(tessera_core::warm::is_running) {
        ui.set_status_text("Close the game first: the layer is installed or removed only while it is not running".into());
        ui.set_shader_api_index(header_apis(g).2); // back to the installed layer's API
        request_view(ui, state, &mut st, view_idx, true);
        return;
    }
    let msg = match install::switch_proxy(&dir, &payload_path(architecture, proxy), proxy) {
        Ok(_) => format!("The layer now loads with {} ({proxy}). Applies the next time the game starts", proxy_api_name(proxy)),
        Err(e) => format!("Error: {e}"),
    };
    st.games[gi].install = install::state(&dir, proxy);
    apply_view(ui, &mut st);
    ui.set_shader_api_index(header_apis(&st.games[gi]).2);
    request_view(ui, state, &mut st, view_idx, true);
    ui.set_status_text(msg.into());
}

/// Puts the app's current layer in games where an older one is installed
/// (only while the game is not running). Returns how many were updated.
fn update_installed_layers(games: &[GameInfo]) -> usize {
    games.iter().filter(|g| {
        let (Some(dir), Some(architecture)) = (g.exe_dir(), g.scan.architecture) else { return false };
        let Some(proxy) = install::installed_proxy(dir) else { return false };
        let payload = payload_path(architecture, &proxy);
        if g.exe.as_deref().is_some_and(tessera_core::warm::is_running) {
            return false;
        }
        let layer = install::layer_outdated(dir, &payload) && install::install(dir, &payload, &proxy).is_ok();
        let files = dxvk_files(architecture);
        let dxvk = install::dxvk_outdated(dir, &files) && install::install_dxvk(dir, &files).is_ok();
        layer || dxvk
    }).count()
}

/// Puts the bundled DXVK and the Vulkan layer in the selected game, or takes them out.
fn dxvk_action(ui: &MainWindow, state: &Shared, view_idx: i32, on: bool) {
    let mut st = state.lock().unwrap();
    let Some(&gi) = st.view.get(view_idx as usize) else { return };
    let g = &st.games[gi];
    let (Some(dir), Some(architecture)) = (g.exe_dir().map(Path::to_path_buf), g.scan.architecture) else { return };
    let msg = if g.exe.as_deref().is_some_and(tessera_core::warm::is_running) {
        "Close the game first: DXVK is installed or removed only while it is not running".to_string()
    } else {
        match if on { install::install_dxvk(&dir, &dxvk_files(architecture)) } else { install::uninstall_dxvk(&dir) } {
            Ok(()) if on => "DXVK installed: the game runs on Vulkan the next time it starts".to_string(),
            Ok(()) => "DXVK removed: the game runs on D3D11 again".to_string(),
            Err(e) => format!("Error: {e}"),
        }
    };
    request_view(ui, state, &mut st, view_idx, true); // the toggle shows what is on disk
    ui.set_status_text(msg.into());
}

/// Runs install/uninstall on the selected game and refreshes its row.
fn layer_action(ui: &MainWindow, state: &Shared, view_idx: i32, do_install: bool, api: &str) {
    let mut st = state.lock().unwrap();
    let Some(&gi) = st.view.get(view_idx as usize) else { return };
    let g = &st.games[gi];
    let Some(dir) = g.exe_dir().map(Path::to_path_buf) else { return };
    if do_install && !g.can_install() {
        return;
    }
    // The app prepares a game before it starts and never changes its folder while it runs.
    if g.exe.as_deref().is_some_and(tessera_core::warm::is_running) {
        ui.set_status_text("Close the game first: the layer is installed or removed only while it is not running".into());
        return;
    }
    // The API picked in the header, when the layer can load with it; else the default.
    let proxy = g.layer_proxies().into_iter().find(|&p| proxy_api_name(p) == api)
        .or(g.layer_proxy()).unwrap_or(install::PROXY_D3D11);
    let result = if do_install {
        let Some(architecture) = g.scan.architecture else { return };
        install::install(&dir, &payload_path(architecture, proxy), proxy).and_then(|r| {
            // Unreal games start with render target reuse and, on x64 (the
            // executable scan), the texture streaming profile: both measured
            // as gains in FF7R. The view that follows writes the variables.
            if is_unreal(g) {
                let keys: &[(&str, &str)] = if architecture == Architecture::X64 {
                    &[("rt_recycle", "1"), ("ue_streaming", "1")]
                } else {
                    &[("rt_recycle", "1")]
                };
                install::set_missing_keys(&dir, keys)?;
            }
            Ok(r)
        })
    } else {
        install::uninstall(&dir)
    };
    let msg = match &result {
        Ok(_) if do_install => format!("Layer installed in {}", dir.display()),
        Ok(_) => format!("Layer removed from {}", dir.display()),
        Err(e) => format!("Error: {e}"),
    };
    st.games[gi].install = install::state(&dir, proxy);
    apply_view(ui, &mut st);
    if do_install {
        ui.set_shader_api_index(header_apis(&st.games[gi]).2);
    }
    request_view(ui, state, &mut st, view_idx, true); // the settings card follows the install state
    ui.set_status_text(msg.into());
}

fn quality_action(ui: &MainWindow, state: &Shared, view_idx: i32) {
    if ui.get_busy() {
        return;
    }
    let target = {
        let st = state.lock().unwrap();
        st.view.get(view_idx as usize).and_then(|&i| {
            let game = &st.games[i];
            if game.install.is_installed() && game.can_install() && game.layer_proxy() == Some(install::PROXY_D3D11) {
                game.exe.clone().map(|exe| (exe, game.entry.root.clone()))
            } else {
                None
            }
        })
    };
    let Some((exe, root)) = target else { return };
    let gen = SESSION_GEN.load(Ordering::Relaxed);
    ui.set_busy(true);
    ui.set_status_text("Preparing quality caches…".into());
    let weak = ui.as_weak();
    let state = state.clone();
    std::thread::spawn(move || {
        let texcomp = app_dir().join(tessera_core::quality::TEXCOMP_EXE);
        let msg = match tessera_core::quality::prepare(&exe, &texcomp) {
            Ok(report) => report.lines().collect::<Vec<_>>().join(" "),
            Err(error) => format!("Could not prepare quality: {error}"),
        };
        let status = tessera_core::quality::status(&exe);
        let _ = weak.upgrade_in_event_loop(move |ui| {
            ui.set_busy(false);
            if SESSION_GEN.load(Ordering::Relaxed) == gen {
                if let Some(lists) = SETTINGS.lock().unwrap().as_mut() {
                    lists.advanced.quality = status;
                    let mut view = ui.get_settings();
                    view.advanced = lists.advanced.view(install::advanced_settings(&lists.dir));
                    ui.set_settings(view);
                }
            }
            let mut st = state.lock().unwrap();
            invalidate_view(&mut st, &root);
            start_view_worker(&ui, &state, &mut st);
            ui.set_status_text(msg.into());
        });
    });
}

/// Runs the install scan (S1) in a child `tessera.exe --scan`, so a crash in
/// the game's own Oodle DLL cannot take the app down. The scan writes its
/// store whole (temp file, then rename), so a crash leaves the old one.
fn scan_isolated(exe: &Path, root: &Path, api: ShaderApi) -> Result<u64, String> {
    use std::os::windows::process::CommandExt;
    const CREATE_NO_WINDOW: u32 = 0x0800_0000;
    let me = std::env::current_exe().map_err(|e| e.to_string())?;
    let out = std::process::Command::new(me)
        .arg("--scan")
        .arg(exe)
        .arg(root)
        .arg(api.slug())
        .creation_flags(CREATE_NO_WINDOW)
        .output()
        .map_err(|e| e.to_string())?;
    match out.status.code() {
        Some(0) => String::from_utf8_lossy(&out.stdout).trim().parse().map_err(|_| "no result".to_string()),
        Some(1) => Err(String::from_utf8_lossy(&out.stderr).trim().to_string()),
        Some(c) => Err(format!("the search crashed, code {:#x}", c as u32)),
        None => Err("the search was stopped".into()),
    }
}

/// `tessera.exe --scan <game exe> <install folder> [api]`: the child side of
/// scan_isolated. Prints the total of extracted bytecode and detected GLSL sources.
fn scan_child(args: &[String]) -> i32 {
    let api = match args.get(2).map(String::as_str) {
        None => ShaderApi::All,
        Some(slug) => match ShaderApi::SELECTABLE.into_iter().find(|api| api.slug() == slug) {
            Some(api) => api,
            None => {
                eprintln!("unknown shader API: {slug}");
                return 1;
            }
        },
    };
    match scan::scan_game_for(Path::new(&args[0]), Path::new(&args[1]), api) {
        Ok(st) => {
            println!("{}", st.usable + st.skipped + st.glsl + st.spirv);
            0
        }
        Err(e) => {
            eprintln!("{e}");
            1
        }
    }
}

fn main() -> Result<(), slint::PlatformError> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if let [command, exe, api, rest @ ..] = args.as_slice() {
        let action = match (command.as_str(), rest) {
            ("--import-pipeline-recording", [path]) => Some(recording_api(api)
                .ok_or_else(|| std::io::Error::other("unsupported pipeline recording API"))
                .and_then(|api| tessera_core::recording::import(Path::new(exe), api, Path::new(path)))
                .map(|count| format!("{count} unique pipelines imported"))),
            ("--prepare-imported-pipelines", []) => Some(recording_api(api)
                .ok_or_else(|| std::io::Error::other("unsupported pipeline recording API"))
                .and_then(|api| tessera_core::recording::prepare(Path::new(exe), api, &app_dir()))),
            ("--record-pipelines", [root]) => Some(recording_api(api)
                .ok_or_else(|| std::io::Error::other("unsupported pipeline recording API"))
                .and_then(|api| tessera_core::recording_session::record(Path::new(exe), Path::new(root), api, &app_dir()))
                .map(|count| format!("{count} unique pipelines recorded"))),
            ("--verify-pipeline-cache", [root]) if recording_api(api) == Some(ShaderApi::Vulkan) =>
                Some(tessera_core::recording_session::play_vulkan(Path::new(exe), Path::new(root), &app_dir())),
            _ => None,
        };
        if let Some(result) = action {
            match result {
                Ok(summary) => { println!("{summary}"); std::process::exit(0); }
                Err(error) => { eprintln!("{error}"); std::process::exit(1); }
            }
        }
    }
    if args.len() == 3 && args[0] == "--prepare-d3d12-capture" {
        let helper = tessera_core::warm::warm_exe_for(Path::new(&args[1]), &app_dir());
        match tessera_core::warm::replay_d3d12_capture(Path::new(&args[1]), &helper, Path::new(&args[2])) {
            Ok(summary) => {
                println!("{summary}");
                std::process::exit(0);
            }
            Err(error) => {
                eprintln!("{error}");
                std::process::exit(1);
            }
        }
    }
    if args.len() == 3 && args[0] == "--prepare-native" {
        let exe = Path::new(&args[1]);
        let result = ShaderApi::SELECTABLE.into_iter().find(|api| api.slug() == args[2])
            .and_then(|api| pipeline_warm::NativePrecompiler::detect(exe, api))
            .ok_or_else(|| std::io::Error::other("no offline precompiler for this game and API"))
            .and_then(|native| native.run(exe));
        match result {
            Ok(stats) => {
                println!("{stats}");
                std::process::exit(0);
            }
            Err(e) => {
                eprintln!("{e}");
                std::process::exit(1);
            }
        }
    }
    if matches!(args.len(), 3 | 4) && args[0] == "--scan" {
        std::process::exit(scan_child(&args[1..]));
    }
    if args.len() == 2 && args[0] == "--prepare-quality" {
        let tool = app_dir().join(tessera_core::quality::TEXCOMP_EXE);
        match tessera_core::quality::prepare(Path::new(&args[1]), &tool) {
            Ok(report) => println!("{report}"),
            Err(error) => {
                eprintln!("{error}");
                std::process::exit(1);
            }
        }
        return Ok(());
    }
    let ui = MainWindow::new()?;
    let theme = preferences::load_theme();
    ui.set_app_theme(theme);
    ui.set_dark_theme(preferences::is_dark(theme));
    ui.set_start_with_windows(preferences::starts_with_windows());
    let _system_theme = slint::Timer::default();
    {
        let w = ui.as_weak();
        _system_theme.start(slint::TimerMode::Repeated, std::time::Duration::from_secs(1), move || {
            if let Some(ui) = w.upgrade().filter(|ui| ui.get_app_theme() == AppTheme::System) {
                ui.set_dark_theme(preferences::is_dark(AppTheme::System));
            }
        });
    }
    {
        let w = ui.as_weak();
        ui.on_app_theme_changed(move |theme| {
            let ui = w.unwrap();
            match preferences::save_theme(theme) {
                Ok(()) => {
                    ui.set_app_theme(theme);
                    ui.set_dark_theme(preferences::is_dark(theme));
                    ui.set_status_text("Theme saved.".into());
                }
                Err(e) => ui.set_status_text(format!("Could not save the theme: {e}").into()),
            }
        });
    }
    {
        let w = ui.as_weak();
        ui.on_startup_changed(move |enabled| {
            let ui = w.unwrap();
            let msg = match preferences::set_starts_with_windows(enabled) {
                Ok(()) if enabled => "Tessera will start when you sign in to Windows.".to_owned(),
                Ok(()) => "Tessera startup disabled.".to_owned(),
                Err(e) => {
                    ui.set_start_with_windows(preferences::starts_with_windows());
                    format!("Could not change Windows startup: {e}")
                }
            };
            ui.set_status_text(msg.into());
        });
    }
    let state: Shared = Arc::new(Mutex::new(State {
        folders: ManualFolders {
            legacy: load_folders(FolderSource::Legacy.file()),
            games: load_folders(FolderSource::Game.file()),
            libraries: load_folders(FolderSource::Library.file()),
        },
        ..Default::default()
    }));

    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_refresh(move || refresh(&w.unwrap(), &s, None));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_filter_changed(move |t| {
            let mut st = s.lock().unwrap();
            st.filter = t.to_string();
            apply_view(&w.unwrap(), &mut st);
        });
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_add_folder(move |library| add_folder(&w.unwrap(), &s, library));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_remove_folder(move |source, index| remove_folder(&w.unwrap(), &s, source, index));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_install(move |i, api| layer_action(&w.unwrap(), &s, i, true, &api));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_layer_api_changed(move |i, api| layer_api_action(&w.unwrap(), &s, i, &api));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_uninstall(move |i| layer_action(&w.unwrap(), &s, i, false, ""));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_dxvk_changed(move |i, on| dxvk_action(&w.unwrap(), &s, i, on));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_upscalers_changed(move |i, on| upscalers_action(&w.unwrap(), &s, i, on));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_select(move |i| request_view(&w.unwrap(), &s, &mut s.lock().unwrap(), i, false));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_hover_game(move |i| {
            let mut st = s.lock().unwrap();
            st.hovered_root = st.view.get(i as usize).map(|&gi| st.games[gi].entry.root.clone());
            start_view_worker(&w.unwrap(), &s, &mut st);
        });
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_reset_safe_mode(move |i| {
            let ui = w.unwrap();
            let mut st = s.lock().unwrap();
            let Some(exe) = st.view.get(i as usize).and_then(|&gi| st.games[gi].exe.clone()) else { return };
            let msg = match session::reset_safe_mode(&exe) {
                Ok(()) => "Safe mode off: the layer loads again next time the game starts".to_string(),
                Err(e) => format!("Error: {e}"),
            };
            ui.set_status_text(msg.into());
            request_view(&ui, &s, &mut st, i, true);
        });
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_warm_shaders(move |i, api| warm_action(&w.unwrap(), &s, i, api));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_import_recording(move |i, api| import_recording_action(&w.unwrap(), &s, i, api));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_pipeline_session(move |i, api, verify| pipeline_session_action(&w.unwrap(), &s, i, api, verify));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_clear_shaders(move |i| clear_shader_action(&w.unwrap(), &s, i));
    }
    {
        let (w, s) = (ui.as_weak(), state.clone());
        ui.on_prepare_quality(move |i| quality_action(&w.unwrap(), &s, i));
    }
    {
        let w = ui.as_weak();
        ui.on_advanced_changed(move |i, key, value| {
            let ui = w.unwrap();
            if i != ui.get_selected() || ui.get_busy() {
                return;
            }
            let slot = SETTINGS.lock().unwrap();
            let Some(l) = slot.as_ref() else { return };
            let mut view = ui.get_settings();
            let current = install::advanced_settings(&l.dir);
            let msg = match u32::try_from(value) {
                Ok(value) if l.advanced.permits(key.as_str(), value, current) => {
                    match install::save_advanced_setting(&l.dir, key.as_str(), value, l.advanced.root_levels) {
                        // Under DXVK the OSD and the refresh lock are set up when the swap chain is made.
                        Ok(()) => saved_msg(
                            l.exe.as_deref(),
                            install::is_live_key(key.as_str())
                                && !(matches!(key.as_str(), "osd" | "limiter_vblank") && install::dxvk_installed(&l.dir)),
                        ),
                        Err(e) => format!("Could not save tessera.ini: {e}"),
                    }
                }
                _ => "This option is unavailable for the selected game.".to_owned(),
            };
            view.advanced = l.advanced.view(install::advanced_settings(&l.dir));
            ui.set_settings(view);
            ui.set_status_text(msg.into());
        });
    }
    {
        // Anti-cheat games: the NVIDIA driver profile, written off the UI thread with the game closed.
        let w = ui.as_weak();
        ui.on_driver_limit_changed(move |_i, index| {
            let Some((exe, fps)) = DRIVER_LIMIT.lock().unwrap().clone() else { return };
            let target = fps.get(index as usize).copied().unwrap_or(0);
            let w = w.clone();
            std::thread::spawn(move || {
                let result = if tessera_core::warm::is_running(&exe) {
                    Err("close the game first".to_string())
                } else if target == 0 {
                    nvidia_limit::remove(&exe).map(|()| "Driver profile put back as it was.".to_string())
                } else {
                    nvidia_limit::apply(&exe, target)
                        .map(|()| format!("{target} fps set in the NVIDIA driver profile. Applies the next time the game starts."))
                };
                let msg = result.unwrap_or_else(|e| format!("Could not change the driver profile: {e}"));
                let applied = nvidia_limit::applied(&exe).unwrap_or(0);
                let _ = w.upgrade_in_event_loop(move |ui| {
                    // Still the same game: show what the profile holds now.
                    if DRIVER_LIMIT.lock().unwrap().as_ref().is_some_and(|(shown, _)| *shown == exe) {
                        let mut view = ui.get_driver_limit();
                        view.index = fps.iter().position(|&f| f == applied).unwrap_or(0) as i32;
                        ui.set_driver_limit(view);
                    }
                    ui.set_status_text(msg.into());
                });
            });
        });
    }
    {
        // Q1: the DLSS preset in the NVIDIA driver profile, written off the UI thread with the game closed.
        let w = ui.as_weak();
        ui.on_dlss_preset_changed(move |_i, index| {
            let Some((root, Some(exe), presets)) = UPSCALERS.lock().unwrap().clone() else { return };
            let target = presets.get(index as usize).copied().unwrap_or(0);
            let w = w.clone();
            std::thread::spawn(move || {
                let result = if tessera_core::warm::is_running(&exe) {
                    Err("close the game first".to_string())
                } else if target == 0 {
                    nvidia_limit::dlss_remove(&exe).map(|()| "DLSS preset: the game's own again.".to_string())
                } else {
                    nvidia_limit::dlss_apply(&exe, target).map(|()| {
                        format!("DLSS {} set in the NVIDIA driver profile. Applies the next time the game starts.", dlss_preset_name(target))
                    })
                };
                let msg = result.unwrap_or_else(|e| format!("Could not change the driver profile: {e}"));
                let applied = nvidia_limit::dlss_applied(&exe).unwrap_or(0);
                let _ = w.upgrade_in_event_loop(move |ui| {
                    if UPSCALERS.lock().unwrap().as_ref().is_some_and(|(shown, _, _)| *shown == root) {
                        let mut view = ui.get_upscalers();
                        view.preset_index = presets.iter().position(|&p| p == applied).unwrap_or(0) as i32;
                        ui.set_upscalers(view);
                    }
                    ui.set_status_text(msg.into());
                });
            });
        });
    }
    {
        // Q2/Q3: sharpening after any upscaler; only tessera.ini changes.
        let w = ui.as_weak();
        ui.on_upscaler_sharpness_changed(move |_i, value| {
            let ui = w.unwrap();
            let slot = SETTINGS.lock().unwrap();
            let Some(l) = slot.as_ref() else { return };
            let new = install::Settings { upscaler_sharpness: value.clamp(0, 100) as u32, ..install::settings(&l.dir) };
            let msg = match install::save_settings(&l.dir, &new) {
                Ok(()) => {
                    let mut view = ui.get_settings();
                    view.upscaler_sharpness = new.upscaler_sharpness as i32;
                    ui.set_settings(view);
                    saved_msg(l.exe.as_deref(), true)
                }
                Err(e) => format!("Could not save tessera.ini: {e}"),
            };
            ui.set_status_text(msg.into());
        });
    }
    {
        // Q2: an upscaler in place of Unreal's TAA; the hashes and render scale go to tessera.ini off the UI thread.
        let w = ui.as_weak();
        ui.on_upscaler_changed(move |_i, kind, mode, preset| {
            let ui = w.unwrap();
            let slot = SETTINGS.lock().unwrap();
            let Some(l) = slot.as_ref() else { return };
            let Some(exe) = l.ue_exe.clone() else { return };
            let old = install::settings(&l.dir);
            let mut new = old;
            new.upscaler = (kind.max(0) as u32).min(install::UPSCALER_FSR4);
            new.upscale_pct = install::UPSCALE_PCT.get(mode.max(0) as usize).copied().unwrap_or(100);
            new.upscaler_preset = UPSCALER_PRESETS.get(preset.max(0) as usize).copied().unwrap_or(0);
            // Saved on the thread below, once the upscaler's DLLs are in the cache: a running game re-reads
            // tessera.ini at once and would find none.
            let mut view = ui.get_settings();
            view.upscaler_index = new.upscaler as i32;
            view.upscale_index = upscale_index(new.upscale_pct);
            view.upscaler_preset_index = UPSCALER_PRESETS.iter().position(|&p| p == new.upscaler_preset).unwrap_or(0) as i32;
            ui.set_settings(view);
            let note = match new.upscaler {
                install::UPSCALER_DLSS if !has_nvidia() => Some("DLSS needs an NVIDIA card: the game keeps its TAA"),
                _ => None,
            };
            // FSR 4: where it comes from, added to the save's own result.
            let fsr4_note = (new.upscaler == install::UPSCALER_FSR4).then(|| match tessera_core::upscalers::own_fsr4() {
                Some(p) => format!(" FSR 4 from your own DLL ({}); with DXVK, FSR 3.1.", p.display()),
                None => format!(
                    " FSR 4 runs on Radeon RX 9000 cards; elsewhere, and with DXVK, FSR 3.1 runs, unless you put an FSR 4 upscaler DLL of your own in {}.",
                    tessera_core::upscalers::fsr4_dir().display()
                ),
            });
            // While the game runs: the upscaler, its preset and the render scale change at once; the texture
            // LOD bias of the new scale, and DLSS under DXVK when the game started without it, wait for its next start.
            let running = l.exe.as_deref().is_some_and(tessera_core::warm::is_running);
            let live_note = if !running {
                ""
            } else if new.upscaler == install::UPSCALER_DLSS && old.upscaler != install::UPSCALER_DLSS && install::dxvk_installed(&l.dir) {
                " With DXVK, DLSS starts with the game: it applies the next time the game starts."
            } else if new.upscale_pct != old.upscale_pct {
                " Texture detail for the new render scale comes with the next start."
            } else {
                ""
            };
            let saved = saved_msg(l.exe.as_deref(), true);
            let (dir, vram, weak) = (l.dir.clone(), l.ue_vram_mb, ui.as_weak());
            let upscaler = new.upscaler;
            std::thread::spawn(move || {
                // FSR and XeSS run from the official DLLs in the download cache (the layer loads them there).
                // Without them the cvars below keep the full render scale, so the game is never left blurred.
                let fetched = tessera_core::upscalers::fetch(&tessera_core::upscalers::layer_downloads(upscaler));
                if let Err(e) = fetched {
                    let msg = format!("Not saved: the upscaler could not be downloaded ({e})");
                    let _ = weak.upgrade_in_event_loop(move |ui| ui.set_status_text(msg.into()));
                    return;
                }
                // The other settings as they are now (another change may have been saved meanwhile).
                let new = install::Settings { upscaler, upscale_pct: new.upscale_pct, upscaler_preset: new.upscaler_preset, ..install::settings(&dir) };
                if let Err(e) = install::save_settings(&dir, &new) {
                    let msg = format!("Could not save tessera.ini: {e}");
                    let _ = weak.upgrade_in_event_loop(move |ui| ui.set_status_text(msg.into()));
                    return;
                }
                let applied = install::apply_ue_cvars(&dir, &exe, vram);
                let msg = match applied {
                    _ if note.is_some() => format!("Saved. {}", note.unwrap_or_default()),
                    Ok(r) if r.skipped.is_empty() => format!("{saved}.{live_note}"),
                    Ok(r) => format!("Saved, but not everything applies: {}", r.skipped.join(", ")),
                    Err(e) => format!("Could not set the upscaler: {e}"),
                };
                let msg = msg + fsr4_note.as_deref().unwrap_or_default();
                let _ = weak.upgrade_in_event_loop(move |ui| ui.set_status_text(msg.into()));
            });
        });
    }
    {
        let w = ui.as_weak();
        ui.on_settings_changed(move |_i, process, residency, flip_model, rt_recycle, ue_streaming, fps_i, vram_i| {
            let ui = w.unwrap();
            let slot = SETTINGS.lock().unwrap();
            let Some(l) = slot.as_ref() else { return };
            let pick = |list: &[u32], i: i32| list.get(i as usize).copied().unwrap_or(0);
            let old = install::settings(&l.dir);
            let new = install::Settings {
                process,
                residency: residency && !l.advanced.priority_blocked,
                fps_limit_mhz: pick(&l.fps, fps_i),
                vram_budget_mb: pick(&l.vram, vram_i),
                flip_model,
                rt_recycle,
                ue_streaming,
                ..install::settings(&l.dir)
            };
            let msg = match install::save_settings(&l.dir, &new) {
                Ok(()) => {
                    let mut view = ui.get_settings();
                    view.process = new.process;
                    view.residency = new.residency;
                    view.flip_model = new.flip_model;
                    view.rt_recycle = new.rt_recycle;
                    view.ue_streaming = new.ue_streaming;
                    view.fps_index = fps_i;
                    view.vram_index = vram_i;
                    ui.set_settings(view);
                    // Live: the FPS limit, and the streaming profile (Unreal variables); the rest at the next start.
                    let rest = install::Settings { fps_limit_mhz: old.fps_limit_mhz, ue_streaming: old.ue_streaming, ..new };
                    saved_msg(l.exe.as_deref(), rest == old)
                }
                Err(e) => format!("Could not save tessera.ini: {e}"),
            };
            ui.set_status_text(msg.into());
            // U1: scanning the executable takes up to a second; off the UI thread.
            if let Some(exe) = l.ue_exe.clone() {
                let (dir, vram, weak) = (l.dir.clone(), l.ue_vram_mb, ui.as_weak());
                let when = if l.exe.as_deref().is_some_and(tessera_core::warm::is_running) { "apply to the running game" } else { "apply the next time the game starts" };
                std::thread::spawn(move || {
                    let r = install::apply_ue_cvars(&dir, &exe, vram);
                    let msg = match r {
                        Ok(r) if !ue_streaming => return drop(r),
                        Ok(r) if r.skipped.is_empty() => {
                            format!("Saved. {} Unreal variables {when}", r.set)
                        }
                        Ok(r) => format!(
                            "Saved. {} Unreal variables {when}; not found in this game: {}",
                            r.set,
                            r.skipped.join(", ")
                        ),
                        Err(e) => format!("Could not set Unreal variables: {e}"),
                    };
                    let _ = weak.upgrade_in_event_loop(move |ui| ui.set_status_text(msg.into()));
                });
            }
        });
    }
    {
        let s = state.clone();
        ui.on_open_folder(move |i| {
            let st = s.lock().unwrap();
            if let Some(&gi) = st.view.get(i as usize) {
                let g = &st.games[gi];
                let dir = g.exe_dir().unwrap_or(&g.entry.root);
                let _ = std::process::Command::new("explorer").arg(dir).spawn();
            }
        });
    }

    refresh(&ui, &state, None);
    {
        // S7: read-only driver shader cache check, off the UI thread.
        let weak = ui.as_weak();
        std::thread::spawn(move || {
            let notice = tessera_core::driver::check().advice().join("\n");
            let _ = weak.upgrade_in_event_loop(move |ui| ui.set_driver_notice(notice.into()));
        });
    }
    // TESSERA_SNAPSHOT=<file.bmp>: render the window to a file after a few
    // seconds and quit (scripted screenshots; works with the screen locked).
    let _snap_timer = std::env::var("TESSERA_SNAPSHOT").ok().map(|out| {
        // TESSERA_SNAPSHOT_H=<px>: window height for the snapshot (default 1400).
        let h = std::env::var("TESSERA_SNAPSHOT_H").ok().and_then(|v| v.parse().ok()).unwrap_or(1400.0);
        ui.window().set_size(slint::LogicalSize::new(1300.0, h));
        let w = ui.as_weak();
        let t = slint::Timer::default();
        t.start(slint::TimerMode::SingleShot, std::time::Duration::from_secs(6), move || {
            if let Some(Ok(img)) = w.upgrade().map(|ui| ui.window().take_snapshot()) {
                let _ = std::fs::write(&out, bmp(img.width(), img.height(), img.as_bytes()));
            }
            let _ = slint::quit_event_loop();
        });
        t
    });
    ui.run()
}

/// Top-down 32-bit BMP from RGBA8 pixels.
fn bmp(w: u32, h: u32, rgba: &[u8]) -> Vec<u8> {
    let size = 54 + rgba.len() as u32;
    let mut b = Vec::with_capacity(size as usize);
    b.extend_from_slice(b"BM");
    for v in [size, 0, 54, 40, w, (h as i32).wrapping_neg() as u32] {
        b.extend_from_slice(&v.to_le_bytes());
    }
    b.extend_from_slice(&1u16.to_le_bytes());
    b.extend_from_slice(&32u16.to_le_bytes());
    for v in [0u32, rgba.len() as u32, 2835, 2835, 0, 0] {
        b.extend_from_slice(&v.to_le_bytes());
    }
    for p in rgba.chunks_exact(4) {
        b.extend_from_slice(&[p[2], p[1], p[0], p[3]]);
    }
    b
}
