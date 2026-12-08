// SPDX-License-Identifier: GPL-3.0-or-later
//! Q1 from the command line: lists the upscaler DLLs under game folders, swaps them for the
//! current official ones or puts the originals back.
//! `cargo run --release -p tessera-core --example upscalers -- [--swap | --restore] <game root>...`
//! With no root: every installed game the library finds.

use tessera_core::upscalers;

fn main() {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    // `--dlss-preset <game exe> <A..O | latest | off>`: the driver profile's DLSS override.
    if args.first().map(String::as_str) == Some("--dlss-preset") && args.len() == 3 {
        let exe = std::path::Path::new(&args[1]);
        let p = args[2].to_ascii_lowercase();
        let r = match p.as_str() {
            "off" => tessera_core::nvidia_limit::dlss_remove(exe),
            "latest" => tessera_core::nvidia_limit::dlss_apply(exe, tessera_core::nvidia_limit::DLSS_PRESET_LATEST),
            l if l.len() == 1 => tessera_core::nvidia_limit::dlss_apply(exe, (l.as_bytes()[0] - b'a' + 1) as u32),
            _ => Err("preset: A..O, latest or off".into()),
        };
        println!("{:?}; applied now: {:?}", r, tessera_core::nvidia_limit::dlss_applied(exe));
        return;
    }
    let mode = match args.first().map(String::as_str) {
        Some("--swap") | Some("--restore") => Some(args.remove(0)),
        _ => None,
    };
    let roots: Vec<std::path::PathBuf> = if args.is_empty() {
        tessera_core::discover(&[]).into_iter().map(|g| g.root).collect()
    } else {
        args.iter().map(Into::into).collect()
    };
    for root in roots {
        if mode.as_deref() == Some("--restore") {
            match upscalers::restore(&root) {
                Ok(n) => println!("{}: {n} original(s) back", root.display()),
                Err(e) => println!("{}: restore failed: {e}", root.display()),
            }
            continue;
        }
        let found = upscalers::find(&root);
        if found.is_empty() {
            continue;
        }
        println!("{}", root.display());
        for f in &found {
            let orig = if f.swapped() { format!(" (swapped; original {})", upscalers::version_text(f.original_version)) } else { String::new() };
            println!("  {:?} {} {}{orig}", f.family, upscalers::version_text(f.version), f.path.strip_prefix(&root).unwrap_or(&f.path).display());
        }
        if mode.as_deref() == Some("--swap") {
            let r = upscalers::fetch(&upscalers::needed(&found)).and_then(|_| upscalers::swap(&found));
            match r {
                Ok(r) => println!("  swapped {}, already current {}", r.swapped.len(), r.current.len()),
                Err(e) => println!("  swap failed: {e}"),
            }
        }
    }
}
