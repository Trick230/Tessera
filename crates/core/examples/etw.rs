// SPDX-License-Identifier: GPL-3.0-or-later
//! Stutter autopsy: reads a kernel CPU trace (WPR "CPU" profile: sampled
//! profile with stacks, context switches) next to a PresentMon capture of the
//! same run (`--qpc_time`) and says, for each slow frame, what the game's
//! threads did: CPU time by module and by function (functions of the game's
//! executable from its unwind table, named by the strings they reference),
//! time spent waiting and who woke them.
//! `cargo run --release -p tessera-core --example etw -- <trace.etl> <presentmon.csv> [slow ms=25]`
//! ETW_ROLES=<tid>=name,... labels threads; ETW_FULL=<tid> keeps system frames in
//! that thread's chains; ETW_DEBUG=1 counts events by provider and opcode.
//! ETW_CHAINS=<n> prints n stack chains per thread (default 3).
//! ETW_THREADS=<n> lists n threads per slow frame (default 5).
//! ETW_ECORE_FROM=<cpu> first E-core logical CPU (default 16) for the P/E sample split.
//! Windows only (the trace is read with the system's ETW consumer API).

#[cfg(not(windows))]
fn main() {
    eprintln!("etw: Windows only");
}

#[cfg(windows)]
fn main() {
    win::main();
}

#[cfg(windows)]
mod win {
    use std::cell::RefCell;
    use std::collections::{HashMap, HashSet};
    use std::ffi::c_void;
    use std::path::{Path, PathBuf};

    #[repr(C)]
    #[derive(Clone, Copy, PartialEq, Eq)]
    struct Guid(u32, u16, u16, [u8; 8]);

    const PERFINFO: Guid = Guid(0xce1dbfb4, 0x137e, 0x4da6, [0x87, 0xb0, 0x3f, 0x59, 0xaa, 0x10, 0x2c, 0xbc]);
    const STACKWALK: Guid = Guid(0xdef2fe46, 0x7bd6, 0x4b80, [0xbd, 0x94, 0xf5, 0x7f, 0xe2, 0x0d, 0x0c, 0xe3]);
    const THREAD: Guid = Guid(0x3d6fa8d1, 0xfe05, 0x11d0, [0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c]);
    const IMAGE: Guid = Guid(0x2cb15d1d, 0x5fc1, 0x11d2, [0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x11, 0xf5, 0x18]);

    #[repr(C)]
    struct EventHeader {
        size: u16,
        header_type: u16,
        flags: u16,
        property: u16,
        thread_id: u32,
        process_id: u32,
        timestamp: i64,
        provider: Guid,
        id: u16,
        version: u8,
        channel: u8,
        level: u8,
        opcode: u8,
        task: u16,
        keyword: u64,
        processor_time: u64,
        activity: Guid,
    }

    #[repr(C)]
    struct EventRecord {
        header: EventHeader,
        buffer_context: u32,
        extended_count: u16,
        user_data_length: u16,
        extended: *mut c_void,
        user_data: *const u8,
        user_context: *mut c_void,
    }

    #[repr(C)]
    struct EventTrace {
        header: [u8; 48],
        instance: u32,
        parent_instance: u32,
        parent_guid: Guid,
        mof_data: *mut c_void,
        mof_length: u32,
        client_context: u32,
    }

    #[repr(C)]
    struct TraceLogfileHeader {
        buffer_size: u32,
        version: u32,
        provider_version: u32,
        processors: u32,
        end_time: i64,
        timer_resolution: u32,
        max_file_size: u32,
        log_file_mode: u32,
        buffers_written: u32,
        guid: Guid,
        logger_name: *mut u16,
        log_file_name: *mut u16,
        time_zone: [u8; 172],
        boot_time: i64,
        perf_freq: i64,
        start_time: i64,
        reserved_flags: u32,
        buffers_lost: u32,
    }

    #[repr(C)]
    struct EventTraceLogfile {
        log_file_name: *const u16,
        logger_name: *const u16,
        current_time: i64,
        buffers_read: u32,
        mode: u32,
        current_event: EventTrace,
        header: TraceLogfileHeader,
        buffer_callback: *mut c_void,
        buffer_size: u32,
        filled: u32,
        events_lost: u32,
        event_record_callback: Option<unsafe extern "system" fn(*mut EventRecord)>,
        is_kernel_trace: u32,
        context: *mut c_void,
    }

    #[link(name = "advapi32")]
    extern "system" {
        fn OpenTraceW(logfile: *mut EventTraceLogfile) -> u64;
        fn ProcessTrace(handles: *const u64, count: u32, start: *const i64, end: *const i64) -> u32;
        fn CloseTrace(handle: u64) -> u32;
    }
    #[link(name = "kernel32")]
    extern "system" {
        fn QueryDosDeviceW(name: *const u16, target: *mut u16, max: u32) -> u32;
    }

    fn ecore_from() -> u32 {
        static FROM: std::sync::OnceLock<u32> = std::sync::OnceLock::new();
        *FROM.get_or_init(|| std::env::var("ETW_ECORE_FROM").ok().and_then(|v| v.parse().ok()).unwrap_or(16))
    }

    const MODE_EVENT_RECORD: u32 = 0x1000_0000;
    const MODE_RAW_TIMESTAMP: u32 = 0x0000_1000;

    struct Frame {
        start: i64,
        end: i64,
        ms: f64,
    }

    #[derive(Default)]
    struct ThreadWin {
        samples: u32,
        leaf_modules: HashMap<u32, u32>,
        // Each sample's stack, leaf first: (module index, address).
        stacks: Vec<Vec<(u32, u64)>>,
        wait_ticks: i64,
        wait_reasons: HashMap<i8, i64>,
        // Of wait_ticks, the time switched out while still ready to run (preempted: CPU contention).
        ready_ticks: i64,
        // Samples on P-cores and on E-cores (logical CPUs from ETW_ECORE_FROM, default 16: i7-13700F).
        on_p: u32,
        on_e: u32,
        woken_by: HashMap<u32, u32>,
    }

    #[derive(Default)]
    struct State {
        pid: u32,
        frames: Vec<Frame>,
        // Per slow frame, per thread.
        win: Vec<HashMap<u32, ThreadWin>>,
        game_threads: HashSet<u32>,
        names: HashMap<u32, String>,
        images: Vec<Image>,
        // Samples waiting for their stack: (timestamp, tid) -> frame index.
        pending: HashMap<(u64, u32), (usize, usize)>,
        running: HashMap<u8, u32>,
        // Per thread: switched out at, reason.
        out_since: HashMap<u32, (i64, i8)>,
        // Normal-frame CPU per thread (samples), for reference.
        busy_all: HashMap<u32, u64>,
        samples_all: u64,
        events: u64,
        debug: HashMap<String, u64>,
    }

    struct Image {
        base: u64,
        size: u64,
        pid: u32,
        path: String,
    }

    thread_local! {
        static ST: RefCell<State> = RefCell::new(State::default());
    }

    fn u32_at(d: &[u8], o: usize) -> u32 {
        d.get(o..o + 4).map_or(0, |b| u32::from_le_bytes(b.try_into().unwrap()))
    }
    fn u64_at(d: &[u8], o: usize) -> u64 {
        d.get(o..o + 8).map_or(0, |b| u64::from_le_bytes(b.try_into().unwrap()))
    }
    fn wstr_at(d: &[u8], o: usize) -> String {
        let w: Vec<u16> = d
            .get(o..)
            .unwrap_or(&[])
            .chunks_exact(2)
            .map(|c| u16::from_le_bytes([c[0], c[1]]))
            .take_while(|&c| c != 0)
            .collect();
        String::from_utf16_lossy(&w)
    }

    fn frame_at(frames: &[Frame], t: i64) -> Option<usize> {
        let i = frames.partition_point(|f| f.end < t);
        (i < frames.len() && frames[i].start <= t).then_some(i)
    }

    fn image_at(images: &[Image], pid: u32, ip: u64) -> Option<u32> {
        images
            .iter()
            .position(|m| (m.pid == pid || m.pid == 0) && ip >= m.base && ip < m.base + m.size)
            .map(|i| i as u32)
    }

    unsafe extern "system" fn on_event(rec: *mut EventRecord) {
        let r = &*rec;
        let data = if r.user_data.is_null() {
            &[][..]
        } else {
            std::slice::from_raw_parts(r.user_data, r.user_data_length as usize)
        };
        let ts = r.header.timestamp;
        ST.with(|st| {
            let mut s = st.borrow_mut();
            s.events += 1;
            if std::env::var_os("ETW_DEBUG").is_some() { let k = format!("{:08x}-{:04x}-{:04x}-{:02x?} op {} v {} len {}", r.header.provider.0, r.header.provider.1, r.header.provider.2, r.header.provider.3, r.header.opcode, r.header.version, data.len()); *s.debug.entry(k).or_default() += 1; }
            let op = r.header.opcode;
            let p = r.header.provider;
            if p == IMAGE && matches!(op, 3 | 10) {
                let pid = u32_at(data, 16);
                if pid == s.pid || pid == 0 {
                    let (base, size, path) = (u64_at(data, 0), u64_at(data, 8), wstr_at(data, 56));
                    s.images.push(Image { base, size, pid, path });
                }
            } else if p == THREAD && matches!(op, 1 | 3) {
                if u32_at(data, 0) == s.pid {
                    let tid = u32_at(data, 4);
                    s.game_threads.insert(tid);
                }
            } else if p == THREAD && op == 72 {
                if u32_at(data, 0) == s.pid {
                    let tid = u32_at(data, 4);
                    let name = wstr_at(data, 8);
                    s.names.insert(tid, name);
                }
            } else if p == PERFINFO && op == 46 {
                let (ip, tid) = (u64_at(data, 0), u32_at(data, 8));
                if !s.game_threads.contains(&tid) {
                    return;
                }
                s.samples_all += 1;
                *s.busy_all.entry(tid).or_default() += 1;
                if let Some(f) = frame_at(&s.frames, ts) {
                    let m = image_at(&s.images, s.pid, ip).unwrap_or(u32::MAX);
                    let w = s.win[f].entry(tid).or_default();
                    w.samples += 1;
                    if (r.buffer_context & 0xFF) >= ecore_from() { w.on_e += 1 } else { w.on_p += 1 }
                    *w.leaf_modules.entry(m).or_default() += 1;
                    w.stacks.push(Vec::new());
                    let idx = w.stacks.len() - 1;
                    s.pending.insert((ts as u64, tid), (f, idx));
                }
            } else if p == STACKWALK && op == 32 {
                let (when, pid, tid) = (u64_at(data, 0), u32_at(data, 8), u32_at(data, 12));
                if pid != s.pid {
                    return;
                }
                let Some(&(f, idx)) = s.pending.get(&(when, tid)) else { return };
                let mut frames = Vec::new();
                for o in (16..data.len()).step_by(8) {
                    let ip = u64_at(data, o);
                    frames.push((image_at(&s.images, s.pid, ip).unwrap_or(u32::MAX), ip));
                }
                if let Some(st) = s.win[f].get_mut(&tid).and_then(|w| w.stacks.get_mut(idx)) {
                    st.extend(frames);
                }
            } else if p == THREAD && op == 36 {
                let (new_tid, old_tid) = (u32_at(data, 0), u32_at(data, 4));
                let reason = data.get(12).copied().unwrap_or(0) as i8;
                // OldThreadState 1 = Ready: switched out while runnable.
                let reason = if data.get(14).copied() == Some(1) { -1 } else { reason };
                s.running.insert(r.buffer_context as u8, new_tid);
                if s.game_threads.contains(&old_tid) {
                    s.out_since.insert(old_tid, (ts, reason));
                }
                if s.game_threads.contains(&new_tid) {
                    if let Some((since, why)) = s.out_since.remove(&new_tid) {
                        // Charge the wait to every slow frame it overlaps.
                        let i0 = s.frames.partition_point(|f| f.end < since);
                        for i in i0..s.frames.len() {
                            let (a, b) = (s.frames[i].start, s.frames[i].end);
                            if a > ts {
                                break;
                            }
                            let ov = ts.min(b) - since.max(a);
                            if ov > 0 {
                                let w = s.win[i].entry(new_tid).or_default();
                                w.wait_ticks += ov;
                                if why == -1 {
                                    w.ready_ticks += ov;
                                }
                                *w.wait_reasons.entry(why).or_default() += ov;
                            }
                        }
                    }
                }
            } else if p == THREAD && op == 50 {
                // ReadyThread: the event's thread readied TThreadId.
                let readied = u32_at(data, 0);
                if s.game_threads.contains(&readied) {
                    if let Some(f) = frame_at(&s.frames, ts) {
                        let by = s.running.get(&(r.buffer_context as u8)).copied().unwrap_or(0);
                        *s.win[f].entry(readied).or_default().woken_by.entry(by).or_default() += 1;
                    }
                }
            }
        });
    }

    // \Device\HarddiskVolumeN\... -> C:\...
    fn dos_path(nt: &str) -> PathBuf {
        let mut name = [0u16; 512];
        for letter in b'A'..=b'Z' {
            let drive: Vec<u16> = format!("{}:", letter as char).encode_utf16().chain([0]).collect();
            let n = unsafe { QueryDosDeviceW(drive.as_ptr(), name.as_mut_ptr(), name.len() as u32) };
            if n == 0 {
                continue;
            }
            let dev = String::from_utf16_lossy(&name[..name.iter().position(|&c| c == 0).unwrap_or(0)]);
            if !dev.is_empty() && nt.len() > dev.len() && nt[..dev.len()].eq_ignore_ascii_case(&dev) {
                return PathBuf::from(format!("{}:{}", letter as char, &nt[dev.len()..]));
            }
        }
        let lower = nt.to_ascii_lowercase();
        if let Some(i) = lower.find("\\windows\\") {
            return PathBuf::from(format!("C:{}", &nt[i..]));
        }
        if let Some(rest) = lower.strip_prefix("\\systemroot\\") {
            return PathBuf::from(format!("C:\\Windows\\{}", &nt[nt.len() - rest.len()..]));
        }
        PathBuf::from(nt)
    }

    /// Function starts (unwind table) and exports of one module on disk.
    struct Symbols {
        starts: Vec<u32>,
        exports: Vec<(u32, String)>,
        file: Option<memmap2::Mmap>,
    }

    fn load_symbols(path: &Path) -> Symbols {
        use object::read::pe::PeFile64;
        let mut out = Symbols { starts: Vec::new(), exports: Vec::new(), file: None };
        let Ok(f) = std::fs::File::open(path) else { return out };
        let Ok(map) = (unsafe { memmap2::Mmap::map(&f) }) else { return out };
        if let Ok(pe) = PeFile64::parse(&*map) {
            let dirs = pe.data_directories();
            if let Some(dir) = dirs.get(object::pe::IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
                if let Ok(d) = dir.data(&*map, &pe.section_table()) {
                    for e in d.chunks_exact(12) {
                        out.starts.push(u32::from_le_bytes(e[0..4].try_into().unwrap()));
                    }
                }
            }
            if let Ok(Some(table)) = pe.export_table() {
                if let Ok(exports) = table.exports() {
                    for e in exports {
                        if let (Some(n), object::read::pe::ExportTarget::Address(rva)) = (e.name, e.target) {
                            out.exports.push((rva, String::from_utf8_lossy(n).into_owned()));
                        }
                    }
                }
            }
        }
        out.starts.sort_unstable();
        out.starts.dedup();
        out.exports.sort_unstable();
        out.file = Some(map);
        out
    }

    impl Symbols {
        fn function(&self, rva: u32) -> u32 {
            let i = self.starts.partition_point(|&s| s <= rva);
            if i > 0 { self.starts[i - 1] } else { rva }
        }
        fn export(&self, rva: u32) -> Option<(&str, u32)> {
            let i = self.exports.partition_point(|e| e.0 <= rva);
            (i > 0).then(|| (self.exports[i - 1].1.as_str(), rva - self.exports[i - 1].0))
        }
        /// Strings the function's code references (RIP-relative), as a name hint.
        fn hints(&self, start: u32) -> Vec<String> {
            use iced_x86::{Decoder, DecoderOptions};
            use object::read::pe::PeFile64;
            let Some(map) = &self.file else { return Vec::new() };
            let Ok(pe) = PeFile64::parse(&**map) else { return Vec::new() };
            let base = pe.nt_headers().optional_header.image_base.get(object::LittleEndian);
            let read = |rva: u32, len: usize| -> Option<&[u8]> {
                for s in pe.section_table().iter() {
                    let va = s.virtual_address.get(object::LittleEndian);
                    let raw = s.pointer_to_raw_data.get(object::LittleEndian);
                    let size = s.size_of_raw_data.get(object::LittleEndian);
                    if rva >= va && rva < va + size {
                        let off = (raw + rva - va) as usize;
                        return map.get(off..(off + len).min(raw as usize + size as usize));
                    }
                }
                None
            };
            let end = {
                let i = self.starts.partition_point(|&s| s <= start);
                self.starts.get(i).copied().unwrap_or(start + 0x400).min(start + 0x4000)
            };
            let Some(code) = read(start, (end - start) as usize) else { return Vec::new() };
            let mut out = Vec::new();
            let mut dec = Decoder::with_ip(64, code, base + start as u64, DecoderOptions::NONE);
            while dec.can_decode() && out.len() < 4 {
                let ins = dec.decode();
                if !ins.is_ip_rel_memory_operand() {
                    continue;
                }
                let target = ins.ip_rel_memory_address();
                let Some(rva) = target.checked_sub(base).and_then(|v| u32::try_from(v).ok()) else { continue };
                let Some(bytes) = read(rva, 160) else { continue };
                let wide: String = bytes
                    .chunks_exact(2)
                    .map(|c| u16::from_le_bytes([c[0], c[1]]))
                    .take_while(|&c| c != 0)
                    .map(|c| char::from_u32(c as u32).unwrap_or('?'))
                    .collect();
                let ascii: String = bytes.iter().take_while(|&&c| c != 0).map(|&c| c as char).collect();
                let pick = if wide.chars().count() >= 6 && wide.chars().all(|c| (' '..='~').contains(&c)) {
                    Some(wide)
                } else if ascii.len() >= 6 && ascii.chars().all(|c| (' '..='~').contains(&c)) {
                    Some(ascii)
                } else {
                    None
                };
                if let Some(s) = pick {
                    if !out.contains(&s) {
                        out.push(s);
                    }
                }
            }
            out
        }
    }

    fn read_presentmon(path: &str, slow_ms: f64, freq: f64) -> (u32, Vec<Frame>, usize) {
        let text = std::fs::read_to_string(path).expect("PresentMon CSV");
        let mut lines = text.lines();
        let head: Vec<&str> = lines.next().unwrap_or("").trim_start_matches('\u{feff}').split(',').collect();
        let col = |n: &str| head.iter().position(|&h| h == n).unwrap_or_else(|| panic!("no {n} column (record with --qpc_time)"));
        let (c_pid, c_start, c_ms) = (col("ProcessID"), col("CPUStartQPC"), col("FrameTime"));
        let mut pid = 0;
        let mut frames = Vec::new();
        let mut total = 0;
        for line in lines {
            let v: Vec<&str> = line.split(',').collect();
            let (Some(p), Some(st), Some(ms)) = (v.get(c_pid), v.get(c_start), v.get(c_ms)) else { continue };
            let (Ok(p), Ok(st), Ok(ms)) = (p.parse::<u32>(), st.parse::<i64>(), ms.parse::<f64>()) else { continue };
            pid = p;
            total += 1;
            if ms >= slow_ms {
                frames.push(Frame { start: st, end: st + (ms * freq / 1000.0) as i64, ms });
            }
        }
        (pid, frames, total)
    }

    pub fn main() {
        let args: Vec<String> = std::env::args().skip(1).collect();
        if args.len() < 2 {
            eprintln!("usage: etw <trace.etl> <presentmon.csv> [slow ms=25]");
            std::process::exit(2);
        }
        let slow_ms: f64 = args.get(2).and_then(|v| v.parse().ok()).unwrap_or(25.0);
        let wide: Vec<u16> = args[0].encode_utf16().chain([0]).collect();
        let mut lf: EventTraceLogfile = unsafe { std::mem::zeroed() };
        lf.log_file_name = wide.as_ptr();
        lf.mode = MODE_EVENT_RECORD | MODE_RAW_TIMESTAMP;
        lf.event_record_callback = Some(on_event);
        let h = unsafe { OpenTraceW(&mut lf) };
        if h == u64::MAX || h == 0xFFFF_FFFF {
            eprintln!("cannot open {}", args[0]);
            std::process::exit(1);
        }
        let clock = lf.header.reserved_flags;
        let freq = lf.header.perf_freq as f64;
        if clock != 1 {
            eprintln!("trace clock type {clock}: needs the QPC clock (1) to match PresentMon");
            std::process::exit(1);
        }
        let (pid, frames, total) = read_presentmon(&args[1], slow_ms, freq);
        eprintln!("pid {pid}: {} of {total} frames at {slow_ms} ms or more; reading the trace...", frames.len());
        ST.with(|st| {
            let mut s = st.borrow_mut();
            s.pid = pid;
            s.win = (0..frames.len()).map(|_| HashMap::new()).collect();
            s.frames = frames;
        });
        let rc = unsafe { ProcessTrace(&h, 1, std::ptr::null(), std::ptr::null()) };
        unsafe { CloseTrace(h) };
        let s = ST.with(|st| std::mem::take(&mut *st.borrow_mut()));
        eprintln!("ProcessTrace {rc}: {} events, {} game samples, {} game threads, {} images", s.events, s.samples_all, s.game_threads.len(), s.images.len());
        if std::env::var_os("ETW_DEBUG").is_some() { let mut d: Vec<_> = s.debug.iter().collect(); d.sort(); for (k, n) in d { eprintln!("{k}: {n}"); } }
        report(&s, freq);
    }

    fn module_name(s: &State, m: u32) -> String {
        s.images
            .get(m as usize)
            .map(|i| i.path.rsplit('\\').next().unwrap_or(&i.path).to_owned())
            .unwrap_or_else(|| "?".to_owned())
    }

    /// Names addresses: exports of system modules, else the function start
    /// from the unwind table (module+0xRVA), with string hints for the exe.
    struct Namer {
        syms: HashMap<u32, Symbols>,
        hints: HashMap<(u32, u32), String>,
    }

    impl Namer {
        fn name(&mut self, s: &State, m: u32, ip: u64) -> String {
            let Some(img) = s.images.get(m as usize) else { return format!("?{ip:x}") };
            let sym = self.syms.entry(m).or_insert_with(|| load_symbols(&dos_path(&img.path)));
            let rva = (ip - img.base) as u32;
            let module = module_name(s, m);
            if let Some((e, off)) = sym.export(rva).filter(|&(_, off)| off < 0x200) {
                return format!("{module}!{e}+0x{off:x}");
            }
            let f = sym.function(rva);
            let exe = module.to_ascii_lowercase().ends_with(".exe");
            let hint = if exe {
                self.hints
                    .entry((m, f))
                    .or_insert_with(|| {
                        let h = sym.hints(f);
                        if h.is_empty() { String::new() } else { format!("  \"{}\"", h.join("\" \"")) }
                    })
                    .clone()
            } else {
                String::new()
            };
            format!("{module}+0x{f:x}{hint}")
        }
    }

    fn system_module(name: &str) -> bool {
        let n = name.to_ascii_lowercase();
        ["ntdll.dll", "kernel32.dll", "kernelbase.dll", "ntoskrnl.exe", "vcruntime140.dll", "ucrtbase.dll", "?"]
            .iter()
            .any(|m| n == *m)
    }

    fn report(s: &State, freq: f64) {
        let ms = |ticks: i64| ticks as f64 * 1000.0 / freq;
        let mut namer = Namer { syms: HashMap::new(), hints: HashMap::new() };
        let roles: HashMap<u32, &str> = std::env::var("ETW_ROLES")
            .ok()
            .map(|v| {
                v.split(',')
                    .filter_map(|kv| kv.split_once('=').and_then(|(t, n)| t.parse().ok().map(|t| (t, &*Box::leak(n.to_owned().into_boxed_str())))))
                    .collect()
            })
            .unwrap_or_default();
        let tname = |tid: u32| match roles.get(&tid) {
            Some(r) => format!("{r} ({tid})"),
            None => s.names.get(&tid).filter(|n| !n.is_empty()).cloned().unwrap_or_else(|| format!("tid {tid}")),
        };
        let mut busy: Vec<_> = s.busy_all.iter().collect();
        busy.sort_by(|a, b| b.1.cmp(a.1));
        println!("busiest game threads over the run (samples ~ ms):");
        for (tid, n) in busy.iter().take(8) {
            println!("  {:<28} {n}", tname(**tid));
        }
        // Across slow frames: where each thread's samples sat (first frame
        // outside system modules), with the chain of callers.
        let mut total: HashMap<(String, String), u32> = HashMap::new();
        // ETW_INCLUSIVE=<tid>: that thread's functions by inclusive samples over the slow frames.
        let inclusive_tid = std::env::var("ETW_INCLUSIVE").ok().and_then(|v| v.parse::<u32>().ok());
        let mut inclusive: HashMap<String, u32> = HashMap::new();
        let mut inclusive_n = 0u32;
        for (i, f) in s.frames.iter().enumerate() {
            let w = &s.win[i];
            let at_s = (f.start - s.frames[0].start) as f64 / freq;
            println!("\n== slow frame {} at +{:.2} s: {:.1} ms", i + 1, (f.start - s.frames[0].start) as f64 / freq, f.ms);
            let mut threads: Vec<_> = w.iter().filter(|(_, t)| t.samples >= 3 || ms(t.wait_ticks) >= 10.0).collect();
            threads.sort_by(|a, b| b.1.samples.cmp(&a.1.samples));
            for (tid, t) in threads.iter().take(std::env::var("ETW_THREADS").ok().and_then(|v| v.parse().ok()).unwrap_or(5)) {
                let mut mods: Vec<_> = t.leaf_modules.iter().collect();
                mods.sort_by(|a, b| b.1.cmp(a.1));
                let mods: Vec<String> = mods.iter().take(4).map(|(m, n)| format!("{} {n}", module_name(s, **m))).collect();
                let mut wakers: Vec<_> = t.woken_by.iter().collect();
                wakers.sort_by(|a, b| b.1.cmp(a.1));
                let wakers: Vec<String> = wakers.iter().take(3).map(|(by, n)| format!("{} x{n}", tname(**by))).collect();
                println!(
                    "  {:<24} cpu ~{:>3} ms (P {} E {})  waited {:>5.1} ms (ready {:.1})  leaf: {}{}",
                    tname(**tid),
                    t.samples,
                    t.on_p,
                    t.on_e,
                    ms(t.wait_ticks),
                    ms(t.ready_ticks),
                    mods.join(", "),
                    if wakers.is_empty() { String::new() } else { format!("  woken by {}", wakers.join(", ")) }
                );
                if t.samples < 3 {
                    continue;
                }
                // ETW_FROM=<s>: only slow frames from then (past start-up and loading).
                let from_s = std::env::var("ETW_FROM").ok().and_then(|v| v.parse::<f64>().ok()).unwrap_or(0.0);
                if inclusive_tid == Some(**tid) && at_s >= from_s {
                    for st in &t.stacks {
                        inclusive_n += 1;
                        let mut seen: Vec<String> = Vec::new();
                        for &(m, ip) in st.iter() {
                            let n = namer.name(s, m, ip);
                            if !seen.contains(&n) {
                                *inclusive.entry(n.clone()).or_default() += 1;
                                seen.push(n);
                            }
                        }
                    }
                }
                let mut chains: HashMap<Vec<String>, u32> = HashMap::new();
                for st in &t.stacks {
                    // Skip system frames at the leaf, then up to 6 callers.
                    let full = std::env::var("ETW_FULL").ok().and_then(|v| v.parse::<u32>().ok()) == Some(**tid);
                    let start = if full { 0 } else { st.iter().position(|&(m, _)| !system_module(&module_name(s, m))).unwrap_or(0) };
                    let mut chain: Vec<String> = Vec::new();
                    for &(m, ip) in st.iter().skip(start) {
                        let n = namer.name(s, m, ip);
                        if chain.last() != Some(&n) {
                            chain.push(n);
                        }
                        if chain.len() == if full { 14 } else { 6 } {
                            break;
                        }
                    }
                    *chains.entry(chain).or_default() += 1;
                }
                let mut chains: Vec<_> = chains.into_iter().collect();
                chains.sort_by(|a, b| b.1.cmp(&a.1));
                for (chain, n) in chains.iter().take(std::env::var("ETW_CHAINS").ok().and_then(|v| v.parse().ok()).unwrap_or(3)) {
                    if *n < 2 {
                        break;
                    }
                    println!("      {n:>3} samples:");
                    for (k, name) in chain.iter().enumerate() {
                        println!("            {}{name}", if k == 0 { "" } else { "<- " });
                    }
                    if let Some(leaf) = chain.first() {
                        *total.entry((tname(**tid), leaf.clone())).or_default() += n;
                    }
                }
            }
        }
        if inclusive_n > 0 {
            println!("\n== thread {} over slow frames: functions by inclusive samples (of {inclusive_n})", inclusive_tid.unwrap_or(0));
            let mut v: Vec<_> = inclusive.into_iter().collect();
            v.sort_by(|a, b| b.1.cmp(&a.1));
            for (name, n) in v.iter().take(60) {
                println!("  {n:>5}  {name}");
            }
        }
        println!("\n== across slow frames: where the time went (thread, first non-system function), samples");
        let mut all: Vec<_> = total.into_iter().collect();
        all.sort_by(|a, b| b.1.cmp(&a.1));
        for ((thread, leaf), n) in all.iter().take(30) {
            println!("  {n:>5}  {thread:<24} {leaf}");
        }
    }
}
