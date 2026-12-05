// SPDX-License-Identifier: GPL-3.0-or-later
//! The NVIDIA driver profile limit for a game, without the UI:
//! `cargo run -p tessera-core --example nvidia_limit -- <game exe> [status | <fps> | off]`

use std::path::Path;
use tessera_core::nvidia_limit;

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let (exe, cmd) = match args.as_slice() {
        [exe] => (Path::new(exe), "status"),
        [exe, cmd] => (Path::new(exe), cmd.as_str()),
        _ => {
            eprintln!("usage: nvidia_limit <game exe> [status | <fps> | off]");
            std::process::exit(2);
        }
    };
    let result = match cmd {
        "status" => Ok(()),
        "off" => nvidia_limit::remove(exe),
        fps => fps.parse().map_err(|_| "not a number".to_string()).and_then(|fps| nvidia_limit::apply(exe, fps)),
    };
    if let Err(e) = result {
        eprintln!("error: {e}");
        std::process::exit(1);
    }
    println!("refresh    {:?} Hz", nvidia_limit::refresh_hz());
    println!("applied    {:?}", nvidia_limit::applied(exe));
    match nvidia_limit::current(exe) {
        Ok(v) => v.iter().for_each(|(id, value)| println!("setting    0x{id:08X} = {}", value.map_or("-".into(), |v| format!("0x{v:X}")))),
        Err(e) => println!("current    {e}"),
    }
}
