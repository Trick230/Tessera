// SPDX-License-Identifier: GPL-3.0-or-later
//! Engine detection from the install layout.

use std::path::Path;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Engine {
    Unreal { io_store: bool },
    Unity,
    ReEngine,
    Godot,
    Unknown,
}

impl Engine {
    pub fn label(self) -> &'static str {
        match self {
            // The pak layout (IoStore or not) is a detail for the shader tools, not the label.
            Engine::Unreal { .. } => "Unreal",
            Engine::Unity => "Unity",
            Engine::ReEngine => "RE Engine",
            Engine::Godot => "Godot",
            Engine::Unknown => "Unknown",
        }
    }
}

pub fn detect(root: &Path) -> Engine {
    if root.join("Engine").is_dir() {
        return Engine::Unreal { io_store: has_io_store(root) };
    }
    if root.join("UnityPlayer.dll").is_file() {
        return Engine::Unity;
    }
    if root.join("re_chunk_000.pak").is_file() {
        return Engine::ReEngine;
    }
    if is_godot(root) {
        return Engine::Godot;
    }
    Engine::Unknown
}

/// A top-level executable with a Godot pack beside it or inside it.
fn is_godot(root: &Path) -> bool {
    let Ok(files) = std::fs::read_dir(root) else { return false };
    files.flatten().map(|f| f.path()).any(|p| {
        p.extension().is_some_and(|e| e.eq_ignore_ascii_case("exe")) && crate::godot::is_game(&p)
    })
}

/// `<Project>/Content/Paks/*.utoc` means UE 4.26+ IoStore containers.
fn has_io_store(root: &Path) -> bool {
    let Ok(dirs) = std::fs::read_dir(root) else { return false };
    for d in dirs.flatten() {
        let paks = d.path().join("Content").join("Paks");
        if let Ok(files) = std::fs::read_dir(&paks) {
            if files.flatten().any(|f| f.path().extension().is_some_and(|e| e.eq_ignore_ascii_case("utoc"))) {
                return true;
            }
        }
    }
    false
}

/// The RHI an Unreal game loaded last time, from its own log
/// (`%LOCALAPPDATA%\<Project>\Saved\Logs\<Project>.log`), for executables that
/// hide their imports (packed or encrypted).
pub fn unreal_logged_rhi(exe: &Path) -> crate::pe::ApiSet {
    let project = exe.ancestors().nth(3).and_then(|p| p.file_name()).and_then(|n| n.to_str());
    let (Some(project), Some(local)) = (project, std::env::var_os("LOCALAPPDATA")) else {
        return crate::pe::ApiSet::default();
    };
    let log = Path::new(&local).join(project).join("Saved").join("Logs").join(format!("{project}.log"));
    std::fs::read(log).map(|text| rhi_from_log(&String::from_utf8_lossy(&text))).unwrap_or_default()
}

fn rhi_from_log(text: &str) -> crate::pe::ApiSet {
    use crate::pe::ApiSet;
    let line = text.lines().find(|l| l.contains("LogRHI") && l.contains("Loading RHI module"));
    match line.and_then(|l| l.rsplit(' ').next()).map(str::trim) {
        Some("D3D12RHI") => ApiSet(ApiSet::D3D12),
        Some("D3D11RHI") => ApiSet(ApiSet::D3D11),
        Some("VulkanRHI") => ApiSet(ApiSet::VULKAN),
        _ => ApiSet::default(),
    }
}

#[cfg(test)]
mod rhi_tests {
    use super::*;
    use crate::pe::ApiSet;

    #[test]
    fn unreal_log_names_the_loaded_rhi() {
        let log = "LogRHI: Using Default RHI: D3D12\nLogRHI: Loading RHI module D3D12RHI\n";
        assert!(rhi_from_log(log).has(ApiSet::D3D12));
        assert!(rhi_from_log("LogRHI: Loading RHI module D3D11RHI\r\n").has(ApiSet::D3D11));
        assert!(rhi_from_log("nothing here").is_empty());
    }
}
