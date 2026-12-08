// SPDX-License-Identifier: GPL-3.0-or-later
//! Shader warm-up (S5): runs `tessera_warm.exe` on a game's shaders before
//! the game starts, so the driver's disk cache already holds them. Two
//! stores feed it: the layer's (shaders the game created, S6) and the scan
//! store (bytecode found in the install files, S1). The exe is copied under
//! the game's exe name (drivers key their cache by it). Never runs while the
//! game is running.

use std::collections::{HashMap, HashSet};
use std::fs;
use std::io;
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;

pub const WARM_EXE: &str = "tessera_warm.exe";
pub const WARM_EXE_X86: &str = "tessera_warm_x86.exe";

/// The warm-up helper in `dir` that matches the game's architecture.
pub fn warm_exe_for(exe: &Path, dir: &Path) -> std::path::PathBuf {
    let x86 = crate::pe::scan_exe(exe).is_ok_and(|scan| scan.architecture == Some(crate::pe::Architecture::X86));
    dir.join(if x86 { WARM_EXE_X86 } else { WARM_EXE })
}
const CREATE_NO_WINDOW: u32 = 0x0800_0000;
/// Crashes or device removals tolerated in one warm-up; each relaunch skips
/// the shader that was being compiled.
const MAX_RELAUNCHES: u32 = 8;
/// Seconds without progress in the warm-up log before a stall is reported.
/// Only reported: S5 never kills a warm-up mid-way (the driver may be
/// writing its cache), so the user decides.
const STALL_S: u64 = 60;

/// Settled shaders in the warm-up logs. The logs restart on a new driver;
/// until the next warm-up they describe the driver that wrote them.
#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct WarmStats {
    /// Created and exercised in a draw or dispatch.
    pub ok: u64,
    pub created_only: u64,
    pub failed: u64,
    /// Not D3D11 shaders (DXIL).
    pub skipped: u64,
}

pub(crate) fn with_suffix(base: &Path, suffix: &str) -> PathBuf {
    let mut s = base.as_os_str().to_owned();
    s.push(suffix);
    PathBuf::from(s)
}

/// `<data>\shaders\<exe>-<key>`: the layer store's base path (.tshd/.tshi).
pub fn store_base(exe: &Path) -> Option<PathBuf> {
    let stem = crate::session::exe_key_name(exe)?;
    Some(crate::paths::data_dir().join("shaders").join(stem))
}

/// Both stores' base paths: the layer's, then the scan's.
pub fn bases(exe: &Path) -> Vec<PathBuf> {
    [store_base(exe), crate::scan::scan_base(exe)].into_iter().flatten().collect()
}

/// Clears the shader data Tessera owns and, when `driver` is set, the NVIDIA
/// cache files naming this executable. NVIDIA files only record the executable
/// name, so the caller must leave them alone when another game shares it.
pub fn clear_shader_cache(exe: &Path, driver: bool) -> io::Result<usize> {
    if process_is_running(exe)? {
        return Err(io::Error::other("close the game before clearing its shader cache"));
    }
    let key = crate::session::exe_key_name(exe).ok_or_else(|| io::Error::other("invalid game path"))?;
    // Same lock as scans, warm-ups and recordings: none of them may write while we clear.
    let _lock = crate::scan::lock(exe)
        .map_err(|_| io::Error::other("a scan or warm-up of this game is running"))?;
    // Tessera's files first: if the driver step fails, coverage reads "not warmed" rather than warm.
    let own = clear_shader_files(&crate::paths::data_dir(), &key)?;
    let nvidia = if driver { crate::driver::clear_nvidia_game_cache(exe)? } else { 0 };
    Ok(own + nvidia)
}

fn clear_shader_files(data: &Path, key: &str) -> io::Result<usize> {
    let base = data.join("shaders").join(key);
    let mut removed = 0;
    let scoped = crate::scan::ShaderApi::SELECTABLE.into_iter().flat_map(|api| {
        let prefix = format!(".scan-{}", api.slug());
        [".key", ".zip", ".tshi", ".tshd", ".rs.tshi", ".rs.tshd", ".twarm", ".treplay"]
            .map(|suffix| with_suffix(&base, &format!("{prefix}{suffix}")))
    });
    for path in [
        with_suffix(&base, ".scan.key"),
        with_suffix(&base, ".scan.tshi"),
        with_suffix(&base, ".scan.tshd"),
        with_suffix(&base, ".scan.twarm"),
        with_suffix(&base, ".scan.dxvk.twarm"),
        with_suffix(&base, ".tshi"),
        with_suffix(&base, ".tshd"),
        with_suffix(&base, ".twarm"),
        with_suffix(&base, ".dxvk.twarm"),
        data.join("feedback").join(format!("{key}.tmip")),
    ].into_iter().chain(scoped) {
        match fs::remove_file(&path) {
            Ok(()) => removed += 1,
            Err(e) if e.kind() == io::ErrorKind::NotFound => (),
            Err(e) => return Err(io::Error::new(e.kind(), format!("{}: {e}", path.display()))),
        }
    }
    Ok(removed)
}

/// Shaders in both stores, each hash once (a later session may store a
/// shader the scan found first).
pub fn stored(exe: &Path) -> crate::shaders::StoreStats {
    let mut t = crate::shaders::StoreStats::default();
    let mut seen = std::collections::HashSet::new();
    for b in bases(exe) {
        let (store, index) = (with_suffix(&b, ".tshd"), with_suffix(&b, ".tshi"));
        let s = crate::shaders::stats_at(&store, &index);
        let hashes = crate::shaders::hashes_at(&store, &index);
        let fresh = hashes.iter().filter(|&&h| seen.insert(h)).count() as u64;
        t.shaders += fresh;
        // Bytes are not per hash in the index: scale the store's by the share kept.
        t.bytes += if hashes.is_empty() { 0 } else { s.bytes * fresh / hashes.len() as u64 };
    }
    t
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub(crate) enum Outcome {
    Skipped,
    Failed,
    Made,
    Ok,
}

pub(crate) fn merge_outcome(seen: &mut HashMap<u64, Outcome>, hash: u64, outcome: Outcome) {
    seen.entry(hash).and_modify(|previous| *previous = (*previous).max(outcome)).or_insert(outcome);
}

/// Adds a log's latest outcomes to `seen` and returns
/// the driver version in its header (None for a foreign file). A pending
/// "try" (the run died on it) counts as failed, as the warm exe does on its
/// next launch.
pub(crate) fn settle(text: &str, seen: &mut HashMap<u64, Outcome>) -> Option<u64> {
    let mut lines = text.lines();
    let driver = lines.next()?.strip_prefix("tessera-warm 1 driver ")?;
    // D3D12 runs append " d3d12" after the driver; the outcomes read the same.
    let driver = u64::from_str_radix(driver.split_whitespace().next()?, 16).ok()?;
    // Tried without a result: the run died there (several when the D3D12 build ran on threads).
    let mut pending = HashSet::new();
    let mut latest = HashMap::new();
    for l in lines {
        let Some((word, h)) = l.split_once(' ') else { continue };
        let Ok(h) = u64::from_str_radix(h.trim(), 16) else { continue };
        let o = match word {
            "try" => {
                pending.insert(h);
                continue;
            }
            "ok" => Outcome::Ok,
            "made" => Outcome::Made,
            "fail" => Outcome::Failed,
            "skip" => Outcome::Skipped,
            _ => continue,
        };
        pending.remove(&h);
        latest.insert(h, o);
    }
    for h in pending {
        latest.insert(h, Outcome::Failed);
    }
    for (hash, outcome) in latest {
        merge_outcome(seen, hash, outcome);
    }
    Some(driver)
}

fn count(seen: &HashMap<u64, Outcome>) -> WarmStats {
    let mut st = WarmStats::default();
    for o in seen.values() {
        match o {
            Outcome::Ok => st.ok += 1,
            Outcome::Made => st.created_only += 1,
            Outcome::Failed => st.failed += 1,
            Outcome::Skipped => st.skipped += 1,
        }
    }
    st
}

/// Parses one warm-up log; each hash counts once.
pub fn parse_log(text: &str) -> WarmStats {
    let mut seen = HashMap::new();
    settle(text, &mut seen);
    count(&seen)
}

/// Both stores' logs, each hash once.
pub fn stats(exe: &Path) -> WarmStats {
    let mut seen = HashMap::new();
    let drivers: Vec<_> = crate::driver::gpus().iter()
        .filter_map(|g| crate::driver::umd_version(&g.driver_version)).collect();
    for b in bases(exe) {
        if let Ok(text) = fs::read_to_string(with_suffix(&b, ".twarm")) {
            let mut log = HashMap::new();
            if settle(&text, &mut log).is_some_and(|driver| drivers.contains(&driver)) {
                for (hash, outcome) in log {
                    merge_outcome(&mut seen, hash, outcome);
                }
            }
        }
    }
    count(&seen)
}

/// True when a process with this exe file name is running.
pub fn is_running(exe: &Path) -> bool {
    process_is_running(exe).unwrap_or(false)
}

fn process_is_running(exe: &Path) -> io::Result<bool> {
    let name = exe.file_name().and_then(|n| n.to_str())
        .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "invalid executable name"))?;
    let out = Command::new("tasklist")
        .args(["/FI", &format!("IMAGENAME eq {name}"), "/NH", "/FO", "CSV"])
        .creation_flags(CREATE_NO_WINDOW)
        .output()?;
    if !out.status.success() {
        return Err(io::Error::other("could not check whether the game is running"));
    }
    let needle = format!("\"{}\"", name.to_ascii_lowercase());
    Ok(String::from_utf8_lossy(&out.stdout).to_ascii_lowercase().contains(&needle))
}

/// Warms every store of `exe` with `warm_exe`; returns the warm exe's summary
/// lines. Blocks until done: call it off the UI thread. `on_stall` gets the
/// seconds the log has not moved, from STALL_S on, every 10 s.
pub fn run(exe: &Path, warm_exe: &Path, on_stall: &dyn Fn(u64)) -> io::Result<String> {
    run_with_progress(exe, warm_exe, on_stall, &|_, _| {})
}

/// Reports processed and total store entries across the layer and scan stores.
pub fn run_with_progress(
    exe: &Path, warm_exe: &Path, on_stall: &dyn Fn(u64), on_progress: &dyn Fn(u64, u64),
) -> io::Result<String> {
    let other = |m: &str| io::Error::other(m.to_string());
    let base = store_base(exe).ok_or_else(|| other("invalid game path"))?;
    let todo: Vec<PathBuf> = bases(exe).into_iter().filter(|b| with_suffix(b, ".tshi").is_file()).collect();
    if todo.is_empty() || stored(exe).shaders == 0 {
        return Err(other("no shaders yet: search the files or play once with the layer"));
    }
    if is_running(exe) {
        return Err(other("close the game before warming shaders"));
    }
    let copy = stage_helper_with(exe, &base, warm_exe, true)?;
    // The helper keeps a separate log when it warms through DXVK.
    let log = if exe.parent().is_some_and(|d| !dxvk_dlls(d).is_empty()) { ".dxvk.twarm" } else { ".twarm" };
    let counts: Vec<_> = todo.iter().map(|b| {
        crate::shaders::stats_at(&with_suffix(b, ".tshd"), &with_suffix(b, ".tshi")).shaders
    }).collect();
    let total = counts.iter().sum::<u64>();
    let mut completed = 0;
    let mut lines = Vec::new();
    for (b, count) in todo.iter().zip(counts) {
        let peer = bases(exe).into_iter().find(|other| other != b);
        let latest = std::cell::Cell::new(completed);
        lines.push(run_one(&copy, b, peer.as_deref(), false, log, on_stall, &|processed| {
            let done = completed + processed.min(count);
            if done >= latest.get() && total != 0 {
                latest.set(done);
                on_progress(done, total);
            }
        })?);
        completed += count;
        if total != 0 {
            on_progress(completed, total);
        }
    }
    Ok(lines.join("\n"))
}

fn stage_helper(exe: &Path, base: &Path, warm_exe: &Path) -> io::Result<PathBuf> {
    stage_helper_with(exe, base, warm_exe, false)
}

/// `dxvk`: a D3D11 warm-up of a game that runs on DXVK goes through the game's
/// own DXVK (copied beside the helper), so it fills the caches the game reads:
/// DXVK's own and the driver's Vulkan cache. Other runs remove those copies.
fn stage_helper_with(exe: &Path, base: &Path, warm_exe: &Path, dxvk: bool) -> io::Result<PathBuf> {
    let name = exe.file_name().ok_or_else(|| io::Error::other("invalid game path"))?;
    let dir = crate::paths::data_dir().join("warm").join(base.file_name().unwrap_or_default());
    fs::create_dir_all(&dir)?;
    let copy = dir.join(name);
    fs::copy(warm_exe, &copy)?;
    let found = if dxvk { exe.parent().map(dxvk_dlls).unwrap_or_default() } else { Vec::new() };
    for target in ["d3d11.dll", "dxgi.dll"] {
        match found.iter().find(|(_, t)| *t == target) {
            Some((src, _)) => { fs::copy(src, dir.join(target))?; }
            None => match fs::remove_file(dir.join(target)) {
                Err(e) if e.kind() != io::ErrorKind::NotFound => return Err(e),
                _ => {}
            },
        }
    }
    Ok(copy)
}

/// DXVK's DLLs in a game folder, with the name each loads under: its d3d11.dll
/// (or the one our layer chains: dxvk_d3d11.dll from the app, d3d11.next.dll)
/// and its dxgi.dll.
pub fn dxvk_dlls(dir: &Path) -> Vec<(PathBuf, &'static str)> {
    // Every DXVK DLL reads this environment variable; ours and the system's do not.
    let is_dxvk = |p: &Path| fs::read(p).is_ok_and(|b| b.windows(14).any(|w| w == b"DXVK_LOG_LEVEL"));
    let Some(d3d11) = [crate::install::DXVK_D3D11, "d3d11.next.dll", "d3d11.dll"].into_iter().map(|n| dir.join(n)).find(|p| is_dxvk(p)) else {
        return Vec::new();
    };
    let mut out = vec![(d3d11, "d3d11.dll")];
    let dxgi = dir.join("dxgi.dll");
    if is_dxvk(&dxgi) {
        out.push((dxgi, "dxgi.dll"));
    }
    out
}

pub fn d3d12_store_exists(exe: &Path) -> bool {
    crate::scan::scan_base_for(exe, crate::scan::ShaderApi::D3d12)
        .is_some_and(|base| with_suffix(&base, ".tshi").is_file() && with_suffix(&base, ".tshd").is_file())
}

pub fn replay_d3d12_capture(exe: &Path, warm_exe: &Path, capture: &Path) -> io::Result<String> {
    if !exe.is_file() {
        return Err(io::Error::other("the game executable does not exist"));
    }
    let base = crate::scan::scan_base_for(exe, crate::scan::ShaderApi::D3d12)
        .ok_or_else(|| io::Error::other("invalid game path"))?;
    let capture = fs::canonicalize(capture)?;
    let _lock = crate::scan::lock(exe)?;
    replay_d3d12_locked(exe, warm_exe, &capture, &base)
}

pub(crate) fn replay_d3d12_locked(exe: &Path, warm_exe: &Path, capture: &Path, base: &Path) -> io::Result<String> {
    if is_running(exe) {
        return Err(io::Error::other("close the game before replaying pipelines"));
    }
    let copy = stage_helper(exe, base, warm_exe)?;
    // Per-pipeline log: a relaunch after a driver crash skips the pipeline that crashed.
    let log = with_suffix(base, ".treplay");
    for _ in 0..=MAX_RELAUNCHES {
        let mut cmd = Command::new(&copy);
        cmd.arg("--replay-d3d12").arg(capture).arg("--log").arg(&log).arg("--progress");
        let output = wait_reporting(cmd, &log, STALL_S, &|_| {}, &|_| {})?;
        let summary = String::from_utf8_lossy(&output.stdout);
        match output.status.code() {
            Some(0) => return Ok(summary.trim().to_string()),
            Some(1) => {
                let detail = String::from_utf8_lossy(&output.stderr);
                let message = if detail.trim().is_empty() { summary.trim() } else { detail.trim() };
                return Err(io::Error::other(format!("D3D12 replay failed: {message}")));
            }
            // Device removed (2) or a crash in the driver: relaunch past it.
            _ => continue,
        }
    }
    Err(io::Error::other("the driver failed too many times during the D3D12 replay; try again"))
}

pub fn run_d3d12(
    exe: &Path, warm_exe: &Path, on_stall: &dyn Fn(u64), on_progress: &dyn Fn(u64, u64),
) -> io::Result<WarmStats> {
    let base = crate::scan::scan_base_for(exe, crate::scan::ShaderApi::D3d12)
        .ok_or_else(|| io::Error::other("invalid game path"))?;
    if is_running(exe) {
        return Err(io::Error::other("close the game before warming shaders"));
    }
    let _lock = crate::scan::lock(exe)?;
    let shaders = crate::shaders::hashes_at(&with_suffix(&base, ".tshd"), &with_suffix(&base, ".tshi"));
    let total = shaders.len() as u64;
    if total == 0 {
        return Ok(WarmStats::default());
    }
    let copy = stage_helper(exe, &base, warm_exe)?;
    run_one(&copy, &base, None, true, ".twarm", on_stall, &|done| on_progress(done.min(total), total))?;
    let mut outcomes = HashMap::new();
    let log = fs::read_to_string(with_suffix(&base, ".twarm"))?;
    settle(&log, &mut outcomes);
    outcomes.retain(|hash, _| shaders.binary_search(hash).is_ok());
    Ok(count(&outcomes))
}

/// Runs one warm-up to its end, reporting (never acting on) a log that stops
/// growing: the warm exe flushes it before each risky driver call.
fn read_warm_output(mut reader: impl io::BufRead, on_progress: impl Fn(u64)) -> io::Result<Vec<u8>> {
    let mut output = Vec::new();
    let mut line = Vec::new();
    while reader.read_until(b'\n', &mut line)? != 0 {
        let progress = std::str::from_utf8(&line).ok().and_then(|line| {
            let (done, total) = line.trim_end().strip_prefix("tessera-progress ")?.split_once(' ')?;
            let (done, total) = (done.parse::<u64>().ok()?, total.parse::<u64>().ok()?);
            (done <= total).then_some(done)
        });
        if let Some(done) = progress {
            on_progress(done);
        } else {
            output.extend_from_slice(&line);
        }
        line.clear();
    }
    Ok(output)
}

fn wait_reporting(
    mut cmd: Command, log: &Path, stall_s: u64, on_stall: &dyn Fn(u64), on_progress: &dyn Fn(u64),
) -> io::Result<std::process::Output> {
    use std::io::Read;
    use std::process::Stdio;
    use std::time::{Duration, Instant};
    let mut child = cmd
        .creation_flags(CREATE_NO_WINDOW)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()?;
    // Drained on their own threads so a full pipe never blocks the child.
    fn drain<R: Read + Send + 'static>(p: Option<R>) -> std::thread::JoinHandle<Vec<u8>> {
        std::thread::spawn(move || {
            let mut v = Vec::new();
            if let Some(mut p) = p {
                let _ = p.read_to_end(&mut v);
            }
            v
        })
    }
    let (send, progress) = std::sync::mpsc::channel();
    let stdout = child.stdout.take();
    let out = std::thread::spawn(move || {
        stdout.map_or_else(|| Ok(Vec::new()), |stdout| {
            read_warm_output(io::BufReader::new(stdout), |done| { let _ = send.send(done); })
        }).unwrap_or_default()
    });
    let err = drain(child.stderr.take());
    let size = || fs::metadata(log).map(|m| m.len()).unwrap_or(0);
    let (mut last, mut moved, mut next) = (size(), Instant::now(), stall_s);
    let status = loop {
        if let Some(done) = progress.try_iter().last() {
            on_progress(done);
        }
        if let Some(st) = child.try_wait()? {
            break st;
        }
        std::thread::sleep(Duration::from_millis(500));
        let now = size();
        if now != last {
            (last, moved, next) = (now, Instant::now(), stall_s);
        }
        let idle = moved.elapsed().as_secs();
        if idle >= next {
            next = idle + 10;
            on_stall(idle);
        }
    };
    let (stdout, stderr) = (out.join().unwrap_or_default(), err.join().unwrap_or_default());
    if let Some(done) = progress.try_iter().last() {
        on_progress(done);
    }
    Ok(std::process::Output { status, stdout, stderr })
}

fn run_one(
    copy: &Path, base: &Path, peer: Option<&Path>, d3d12: bool, log: &str, on_stall: &dyn Fn(u64),
    on_progress: &dyn Fn(u64),
) -> io::Result<String> {
    for attempt in 0..=MAX_RELAUNCHES {
        let mut cmd = Command::new(copy);
        // DXVK writes its logs to the working folder: keep them in the helper's.
        if let Some(dir) = copy.parent() {
            cmd.current_dir(dir);
        }
        cmd.arg(base).arg(peer.unwrap_or_else(|| Path::new("")));
        cmd.arg(if attempt == 0 { "--retry-failed" } else { "" }).arg("--progress");
        if d3d12 { cmd.arg("--d3d12"); }
        let out = wait_reporting(cmd, &with_suffix(base, log), STALL_S, on_stall, on_progress)?;
        match out.status.code() {
            Some(0) => return Ok(String::from_utf8_lossy(&out.stdout).trim().to_string()),
            Some(1) => {
                let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
                return Err(io::Error::other(if err.is_empty() { "o aquecimento falhou".to_string() } else { err }));
            }
            // Device removed (2) or a crash in the driver: the log marks the
            // pending shader failed and the relaunch goes on past it.
            _ => continue,
        }
    }
    Err(io::Error::other("o driver falhou demasiadas vezes; tenta outra vez"))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finds_dxvk_own_or_chained_under_our_layer() {
        let dir = tempfile::tempdir().unwrap();
        let d = dir.path();
        assert!(dxvk_dlls(d).is_empty());
        fs::write(d.join("d3d11.dll"), b"MZ tessera layer").unwrap();
        fs::write(d.join("d3d11.next.dll"), b"MZ ... DXVK_LOG_LEVEL ...").unwrap();
        fs::write(d.join("dxgi.dll"), b"MZ system copy").unwrap();
        assert_eq!(dxvk_dlls(d), vec![(d.join("d3d11.next.dll"), "d3d11.dll")]);
        fs::write(d.join("dxgi.dll"), b"MZ DXVK_LOG_LEVEL").unwrap();
        assert_eq!(dxvk_dlls(d).len(), 2);
    }

    #[test]
    fn clears_only_the_selected_games_shader_files() {
        let dir = tempfile::tempdir().unwrap();
        let data = dir.path();
        fs::create_dir(data.join("shaders")).unwrap();
        fs::create_dir(data.join("feedback")).unwrap();
        let files = ["shaders/game-a.tshd", "shaders/game-a.tshi", "shaders/game-a.twarm",
            "shaders/game-a.scan.tshd", "shaders/game-a.scan.tshi", "shaders/game-a.scan.twarm",
            "shaders/game-a.scan.key", "shaders/game-a.scan-d3d11.key",
            "shaders/game-a.scan-d3d12.zip", "shaders/game-a.scan-d3d12.rs.tshd", "shaders/game-a.scan-vulkan.key",
            "feedback/game-a.tmip"];
        let other = data.join("shaders/game-b.tshd");
        fs::write(&other, b"keep").unwrap();
        for file in files {
            fs::write(data.join(file), []).unwrap();
        }

        assert_eq!(clear_shader_files(data, "game-a").unwrap(), files.len());
        assert!(files.iter().all(|file| !data.join(file).exists()));
        assert_eq!(fs::read(other).unwrap(), b"keep");
        assert_eq!(clear_shader_files(data, "game-a").unwrap(), 0);
    }

    #[test]
    fn separates_progress_updates_from_the_warm_summary() {
        let output = b"tessera-progress 3 7\r\ntessera-progress 7 7\r\nstored 7, compiled now 4\r\n";
        let progress = std::cell::RefCell::new(Vec::new());
        let summary = read_warm_output(&output[..], |done| progress.borrow_mut().push(done)).unwrap();
        assert_eq!(progress.into_inner(), [3, 7]);
        assert_eq!(summary, b"stored 7, compiled now 4\r\n");
    }

    #[test]
    fn reports_a_stalled_warm_up_and_lets_it_finish() {
        let mut cmd = Command::new("ping");
        cmd.args(["-n", "4", "127.0.0.1"]); // about 3 s, no log written
        let told = std::cell::Cell::new(0u32);
        let out = wait_reporting(cmd, Path::new("no such log"), 1, &|_| told.set(told.get() + 1), &|_| {}).unwrap();
        assert!(out.status.success(), "never killed");
        assert!(!out.stdout.is_empty(), "output still collected");
        assert_eq!(told.get(), 1, "told once at the limit, then every 10 s");
    }

    #[test]
    fn counts_each_hash_once_and_a_pending_try_as_failed() {
        let log = "tessera-warm 1 driver 0000000000000001\ntry a\nok a\ntry b\nfail b\ntry d\nmade d\nskip e\ntry c\n";
        assert_eq!(parse_log(log), WarmStats { ok: 1, created_only: 1, failed: 2, skipped: 1 });
        let retried = "tessera-warm 1 driver 0000000000000001\nfail a\ntry a\nok a\n";
        assert_eq!(parse_log(retried), WarmStats { ok: 1, ..WarmStats::default() });
        let d3d12 = "tessera-warm 1 driver 0000000000000001 d3d12\nok a\nskip b\n";
        assert_eq!(parse_log(d3d12), WarmStats { ok: 1, skipped: 1, ..WarmStats::default() });
        // Threads: every try left without a result counts as failed.
        let threaded = "tessera-warm 1 driver 0000000000000001 d3d12\ntry a\ntry b\ntry c\nok b\n";
        assert_eq!(parse_log(threaded), WarmStats { ok: 1, failed: 2, ..WarmStats::default() });
        assert_eq!(parse_log("something else\nok a\n"), WarmStats::default());
    }
}
