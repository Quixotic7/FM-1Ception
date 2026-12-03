//! An .rfm1's manifest and the checks a host makes before running it (the RemoteFM1 format's
//! RFM1-FORMAT.md sections 3, 5 and 7, and CAPABILITIES.md "Fantasy CFW").

use super::wasm::{self, ImportKind};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

/// What the `rfm1` custom section says.
#[derive(Clone, Debug, Default, Deserialize, Serialize)]
#[serde(default)]
pub struct Manifest {
    pub rfm1: u32,
    pub abi: u32,
    pub id: String,
    pub name: String,
    pub version: String,
    pub license: String,
    pub source_url: String,
    pub authors: Vec<String>,
    pub memory_mib: Option<f64>,
    /// a Fantasy CFW: runs only in hosts, with more memory and the shared folder
    #[serde(rename = "virtual")]
    pub fantasy: bool,
    pub needs: Vec<String>,
    pub wants: Vec<String>,
    /// shared-folder access: "audio" / "code" / "data" -> "r" or "rw"
    pub folders: BTreeMap<String, String>,
}

impl Manifest {
    pub fn needs(&self, what: &str) -> bool {
        self.needs.iter().any(|n| n == what)
    }

    /// The access the manifest gives a folder ("audio", "code", "data"): (read, write).
    pub fn access(&self, folder: &str) -> (bool, bool) {
        match self.folders.get(folder).map(String::as_str) {
            Some("rw") | Some("wr") => (true, true),
            Some("r") => (true, false),
            Some("w") => (false, true),
            _ => (false, false),
        }
    }
}

/// The WASI functions an .rfm1 may import, with their wasm3 signatures.
pub const WASI: [(&str, &str); 6] = [
    ("fd_write", "i(iiii)"),
    ("fd_read", "i(iiii)"),
    ("fd_close", "i(i)"),
    ("fd_seek", "i(iIii)"),
    ("clock_time_get", "i(iIi)"),
    ("proc_exit", "v(i)"),
];

/// The shared-folder API a Fantasy CFW with `fs1` may import (module `rfm1_host_1`).
pub const HOST_FS: [(&str, &str); 4] =
    [("fs_request", "i(iiiIii)"), ("fs_poll", "i(i)"), ("fs_cancel", "v(i)"), ("fs_changed", "i()")];

/// The exports every .rfm1 has (RFM1-FORMAT.md section 4).
pub const REQUIRED: [&str; 20] = [
    "rfm1_version",
    "rfm1_get",
    "rfm1_layout",
    "rfm1_alloc",
    "rfm1_free",
    "rfm1_options",
    "rfm1_boot_options",
    "rfm1_init",
    "rfm1_tick",
    "rfm1_frame",
    "rfm1_idle",
    "rfm1_audio",
    "rfm1_midi_in",
    "rfm1_midi_out_take",
    "rfm1_halted",
    "rfm1_shutdown",
    "rfm1_flash_stage",
    "rfm1_flash",
    "rfm1_flash_dirty",
    "rfm1_flash_sync",
];

const MIB: u64 = 1 << 20;
const PAGE: u64 = 64 * 1024;

/// What a host learns from an .rfm1 without running it.
#[derive(Clone, Debug)]
pub struct Checked {
    pub manifest: Manifest,
    /// its memory, bytes
    pub memory: u64,
    /// it imports the shared-folder API
    pub uses_folder: bool,
    pub credits: Option<String>,
}

/// Reads an .rfm1's manifest and checks that this host can run it; the reason if not.
pub fn check(bytes: &[u8]) -> Result<Checked, String> {
    let m = wasm::parse(bytes)?;
    let section = m.custom("rfm1").ok_or("a WebAssembly module, but not an .rfm1 (it has no manifest)")?;
    let manifest: Manifest =
        serde_json::from_slice(section).map_err(|e| format!("the .rfm1's manifest cannot be read: {e}"))?;
    if manifest.rfm1 != 1 {
        return Err(format!("an .rfm1 of format {}; this host reads format 1", manifest.rfm1));
    }
    if manifest.abi != 5 && manifest.abi != 6 {
        return Err(format!("an .rfm1 for ABI {}; this host runs ABI 5 and 6", manifest.abi));
    }
    if manifest.id.is_empty()
        || manifest.id.len() > 31
        || !manifest.id.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || b == b'_')
    {
        return Err(format!("the .rfm1's id {:?} is not valid", manifest.id));
    }
    for need in &manifest.needs {
        match need.as_str() {
            "fs1" => {}
            "ain1" => return Err("this firmware needs audio input, which FM-1Ception does not give firmwares yet".into()),
            other => return Err(format!("this firmware needs {other:?}, which this host does not know")),
        }
    }
    if !manifest.needs.is_empty() && !manifest.fantasy {
        return Err("the .rfm1 lists needs but is not a Fantasy CFW".into());
    }
    let folder_ok = manifest.fantasy && manifest.needs("fs1");
    let mut uses_folder = false;
    for i in &m.imports {
        if i.kind != ImportKind::Func {
            return Err(format!("the .rfm1 imports {} {}.{}, which no host gives", kind(&i.kind), i.module, i.field));
        }
        let allowed = match i.module.as_str() {
            "wasi_snapshot_preview1" => WASI.iter().any(|(f, _)| *f == i.field),
            "rfm1_host_1" => {
                uses_folder = true;
                folder_ok && HOST_FS.iter().any(|(f, _)| *f == i.field)
            }
            _ => false,
        };
        if !allowed {
            return Err(format!("the .rfm1 imports {}.{}, which this host does not give it", i.module, i.field));
        }
    }
    if m.memories.len() != 1 {
        return Err("an .rfm1 has exactly one memory".into());
    }
    let mem = m.memories[0];
    if mem.flags & !1 != 0 {
        return Err("the .rfm1's memory is shared or 64-bit".into());
    }
    if mem.max != Some(mem.min) {
        return Err("the .rfm1's memory is not of a fixed size".into());
    }
    let memory = mem.min * PAGE;
    let limit = if manifest.fantasy { 512 * MIB } else { 32 * MIB };
    if memory > limit {
        return Err(format!("the .rfm1 asks for {} MiB of memory, more than its {} MiB", memory / MIB, limit / MIB));
    }
    if !m.exports.iter().any(|(n, k)| n == "memory" && *k == 2) {
        return Err("the .rfm1 does not export its memory".into());
    }
    if let Some(missing) = REQUIRED.iter().find(|f| !m.exports_func(f)) {
        return Err(format!("the .rfm1 has no {missing}"));
    }
    let credits = m.custom("rfm1.credits").map(|c| String::from_utf8_lossy(c).into_owned());
    Ok(Checked { manifest, memory, uses_folder, credits })
}

fn kind(k: &ImportKind) -> &'static str {
    match k {
        ImportKind::Func => "the function",
        ImportKind::Table => "the table",
        ImportKind::Memory => "the memory",
        ImportKind::Global => "the global",
        ImportKind::Other(_) => "something",
    }
}
