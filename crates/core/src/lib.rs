// SPDX-License-Identifier: GPL-3.0-or-later
//! Tessera preparation core: game discovery, executable analysis and
//! installation of the graphics layer. Never touches a running game.

pub mod anticheat;
mod artdink;
mod cri;
mod godot;
pub mod driver;
pub mod engine;
pub mod game;
pub mod install;
pub mod library;
pub mod mip_feedback;
pub mod oodle;
mod unreal_key;
mod unreal_io;
mod unreal_pak;
mod unreal_shader;
pub mod nvidia_limit;
pub mod pe;
pub mod paths;
pub mod quality;
pub mod recording;
pub mod recording_session;
mod recomp;
pub mod scan;
pub mod session;
pub mod shader_check;
pub mod shaders;
pub mod streams;
pub mod uecvars;
pub mod upscalers;
pub mod vulkan_synth;
mod unity;
pub mod unleashed;
pub mod warm;
pub mod pipeline_warm;

pub use game::{analyze, analyze_all, GameInfo};
pub use library::{discover, GameEntry, Store};
