// SPDX-License-Identifier: GPL-3.0-or-later
//! Scripted install/uninstall of the layer, for tests without the UI:
//! `cargo run -p tessera-core --example layer -- install <game exe dir> <payload dll> [proxy]`
//! (proxy: d3d11.dll by default, dxgi.dll for D3D12 games, vulkan-1.dll for Vulkan games)
//! `cargo run -p tessera-core --example layer -- uninstall <game exe dir>`
//! `cargo run -p tessera-core --example layer -- status <game exe dir> [proxy]`
//! `cargo run -p tessera-core --example layer -- crashes <game exe>` (safe-mode counter)
//! `cargo run -p tessera-core --example layer -- warm <game exe> <tessera_warm.exe>` (S5)
//! `cargo run -p tessera-core --example layer -- calls <session.tsess>` (CSV to stdout)

use std::path::Path;
use tessera_core::{install, session};

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let usage = || -> ! {
        eprintln!("usage: layer install <dir> <payload> [proxy] | uninstall <dir> | status <dir> [proxy] | ue <dir> <exe> | crashes <exe> | warm <exe> <warm exe> | calls <session.tsess>");
        std::process::exit(2)
    };
    let dir = Path::new(args.get(1).unwrap_or_else(|| usage()));
    if args[0] == "calls" {
        let result = std::fs::read(dir).map_err(session::Error::from)
            .and_then(|b| session::write_d3d11_calls_csv(&b, std::io::stdout().lock()));
        if let Err(e) = result {
            eprintln!("error: {e}");
            std::process::exit(1);
        }
        return;
    }
    let proxy = |at: usize| match args.get(at).map(|s| s.to_ascii_lowercase()).as_deref() {
        None | Some("d3d11.dll") => install::PROXY_D3D11,
        Some("dxgi.dll") => install::PROXY_DXGI,
        Some("vulkan-1.dll") => install::PROXY_VULKAN,
        Some(_) => usage(),
    };
    let result = match args[0].as_str() {
        "install" => install::install(dir, Path::new(args.get(2).unwrap_or_else(|| usage())), proxy(3)),
        "uninstall" => install::uninstall(dir),
        "status" => Ok(install::state(dir, proxy(2))),
        // U1: rewrite the game's cvar lines from its tessera.ini (A/B runs).
        "ue" => match install::apply_ue_cvars(dir, Path::new(args.get(2).unwrap_or_else(|| usage())), tessera_core::driver::vram_mb()) {
            Ok(r) => {
                println!("ue: {} set, skipped {:?}", r.set, r.skipped);
                return;
            }
            Err(e) => Err(e),
        },
        "crashes" => {
            println!("{}", session::crash_count(dir));
            return;
        }
        "warm" => match tessera_core::warm::run(dir, Path::new(args.get(2).unwrap_or_else(|| usage())), &|s| eprintln!("warm: no progress for {s} s")) {
            Ok(line) => {
                let w = tessera_core::warm::stats(dir);
                println!("{line}\nwarm log: ok {} failed {}", w.ok, w.failed);
                return;
            }
            Err(e) => Err(e),
        },
        _ => usage(),
    };
    match result {
        Ok(s) => println!("{s:?}"),
        Err(e) => {
            eprintln!("error: {e}");
            std::process::exit(1)
        }
    }
}
