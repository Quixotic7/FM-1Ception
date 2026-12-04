//! M-UPGRADE two-step installer (host side). Logic from Shrub `web/editor/installer.js`.

use std::io::{self, Write};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, RecvTimeoutError};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use fm1_soc::fwsc::UpgradePkg;
use midir::{Ignore, MidiInput, MidiInputConnection, MidiOutput, MidiOutputConnection};

use crate::protocol::{
    self, CMD_QUERY, CMD_READ, CeptionOp, STEP1_DONE, STEP2_DONE, SUCCESS, SYSEX_UPGRADE, decode_mupgrade,
    identity_from_query, mupgrade_frame,
};
use crate::BRIDGE_IDENTITY;

const APP_FLASH: usize = 0x4000;

/// One host process must own CoreMIDI for M-UPGRADE (probe + install cannot overlap).
static MIDI_SESSION: AtomicBool = AtomicBool::new(false);

struct MidiSessionGuard;

impl MidiSessionGuard {
    fn take() -> Result<Self, InstallError> {
        if MIDI_SESSION
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return Err(InstallError(
                "FM-1 MIDI is busy (wait for scan/flash to finish, close other MIDI apps).".into(),
            ));
        }
        Ok(Self)
    }
}

impl Drop for MidiSessionGuard {
    fn drop(&mut self) {
        MIDI_SESSION.store(false, Ordering::Release);
    }
}

#[derive(Debug)]
pub struct InstallError(pub String);

impl std::fmt::Display for InstallError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}", self.0)
    }
}

impl std::error::Error for InstallError {}

#[derive(Clone, Copy, Debug)]
pub struct Timing {
    pub handshake: Duration,
    pub handshake_tries: u32,
    pub after_upgrade: Duration,
    pub before_reply: Duration,
    pub step1_idle: Duration,
    pub step2_idle: Duration,
    pub settle: Duration,
    pub find_loader: Duration,
    pub find_app: Duration,
    pub retry: Duration,
}

impl Default for Timing {
    fn default() -> Self {
        Self {
            handshake: Duration::from_millis(1000),
            handshake_tries: 3,
            after_upgrade: Duration::from_millis(200),
            before_reply: Duration::from_millis(1),
            step1_idle: Duration::from_secs(40),
            step2_idle: Duration::from_secs(180),
            settle: Duration::from_millis(1000),
            find_loader: Duration::from_secs(60),
            find_app: Duration::from_secs(40),
            retry: Duration::from_millis(500),
        }
    }
}

#[derive(Clone, Debug)]
pub struct DeviceKind {
    pub identity: String,
    pub loader: bool,
    pub bridge: bool,
    pub stock: bool,
}

pub fn kind(identity: &str) -> Option<DeviceKind> {
    let loader = identity.to_ascii_lowercase().starts_with("ota-");
    let id = if loader { &identity[4..] } else { identity };
    let rest = id.strip_prefix("FM-1_").or_else(|| id.strip_prefix("fm-1_"))?;
    let bridge = rest == "902";
    let stock = rest.len() == 3 && rest.starts_with('0') && rest.chars().all(|c| c.is_ascii_digit());
    Some(DeviceKind {
        identity: identity.to_string(),
        loader,
        bridge,
        stock,
    })
}

struct MidiPair {
    out: MidiOutputConnection,
    in_name: String,
    rx: mpsc::Receiver<Vec<u8>>,
    _in_conn: MidiInputConnection<()>,
}

fn drain_rx(rx: &mpsc::Receiver<Vec<u8>>) {
    while rx.try_recv().is_ok() {}
}

/// Wait `d` while CoreMIDI may update this process's list of MIDI devices. On macOS that list
/// changes only while the run loop that made the process's first MIDI client runs. A command-line
/// tool never runs it, so after step 1 it would still see the port the unit had before it restarted
/// into its update loader, and never the loader's own ("USB Composite Device" for Felucca's). In
/// the plug-in the message thread runs that loop and this one has no sources: then it just sleeps.
fn idle(d: Duration) {
    #[cfg(target_os = "macos")]
    mac::run_loop_for(d);
    #[cfg(not(target_os = "macos"))]
    thread::sleep(d);
}

#[cfg(target_os = "macos")]
mod mac {
    use std::ffi::c_void;
    use std::time::{Duration, Instant};

    #[link(name = "CoreFoundation", kind = "framework")]
    extern "C" {
        static kCFRunLoopDefaultMode: *const c_void;
        fn CFRunLoopRunInMode(mode: *const c_void, seconds: f64, return_after_source_handled: u8) -> i32;
    }
    const RUN_FINISHED: i32 = 1; // kCFRunLoopRunFinished: this thread's loop has no sources

    pub fn run_loop_for(d: Duration) {
        let end = Instant::now() + d;
        loop {
            let left = end.saturating_duration_since(Instant::now());
            if left.is_zero() {
                return;
            }
            // SAFETY: a plain CoreFoundation call on the current thread's own run loop
            if unsafe { CFRunLoopRunInMode(kCFRunLoopDefaultMode, left.as_secs_f64(), 0) } == RUN_FINISHED {
                std::thread::sleep(left);
                return;
            }
        }
    }
}

fn open_pair(out_name: &str, in_name: &str) -> Result<MidiPair, InstallError> {
    let mut midi_in = MidiInput::new("fm1-device-in").map_err(|e| InstallError(e.to_string()))?;
    midi_in.ignore(Ignore::None);
    let midi_out = MidiOutput::new("fm1-device-out").map_err(|e| InstallError(e.to_string()))?;
    let in_port = midi_in
        .ports()
        .into_iter()
        .find(|p| midi_in.port_name(p).ok().as_deref() == Some(in_name))
        .ok_or_else(|| InstallError(format!("MIDI input not found: {in_name}")))?;
    let out_port = midi_out
        .ports()
        .into_iter()
        .find(|p| midi_out.port_name(p).ok().as_deref() == Some(out_name))
        .ok_or_else(|| InstallError(format!("MIDI output not found: {out_name}")))?;
    let (tx, rx) = mpsc::channel();
    let in_conn = midi_in
        .connect(&in_port, "fm1-device", move |_stamp, msg, _| {
            if !msg.is_empty() && msg[0] == 0xf0 {
                let _ = tx.send(msg.to_vec());
            }
        }, ())
        .map_err(|e| InstallError(e.to_string()))?;
    let out = midi_out.connect(&out_port, "fm1-device").map_err(|e| InstallError(e.to_string()))?;
    Ok(MidiPair { out, in_name: in_name.to_string(), rx, _in_conn: in_conn })
}

fn port_is_virtual(name: &str) -> bool {
    let n = name.to_ascii_lowercase();
    ["iac", "network", "bluetooth", "midi through"]
        .iter()
        .any(|p| n.contains(p))
}

/// `any`: every real in/out pair. A guest loader renames the USB port (MONO2K, not FM-1).
fn find_port_pairs(any: bool) -> Result<Vec<(String, String)>, InstallError> {
    let mut midi_in = MidiInput::new("fm1-device-scan").map_err(|e| InstallError(e.to_string()))?;
    midi_in.ignore(Ignore::None);
    let midi_out = MidiOutput::new("fm1-device-scan").map_err(|e| InstallError(e.to_string()))?;
    let mut pairs = Vec::new();
    for out_port in midi_out.ports() {
        let out_name = midi_out.port_name(&out_port).map_err(|e| InstallError(e.to_string()))?;
        if port_is_virtual(&out_name) {
            continue;
        }
        if !any && !protocol::port_looks_like_fm1(&out_name) {
            continue;
        }
        for in_port in midi_in.ports() {
            let in_name = midi_in.port_name(&in_port).map_err(|e| InstallError(e.to_string()))?;
            if in_name == out_name {
                pairs.push((out_name.clone(), in_name));
            }
        }
    }
    pairs.sort_by_key(|(name, _)| !protocol::port_looks_like_fm1(name));
    Ok(pairs)
}

fn find_ports() -> Result<Vec<(String, String)>, InstallError> {
    find_port_pairs(false)
}

fn recv_sysex(rx: &mpsc::Receiver<Vec<u8>>, timeout: Duration) -> Option<Vec<u8>> {
    match rx.recv_timeout(timeout) {
        Ok(m) => Some(m),
        Err(RecvTimeoutError::Timeout) => None,
        Err(RecvTimeoutError::Disconnected) => None,
    }
}

fn handshake(pair: &mut MidiPair, t: &Timing) -> Option<String> {
    for _ in 0..t.handshake_tries {
        let _ = pair.out.send(&mupgrade_frame(CMD_QUERY, &[]));
        let deadline = Instant::now() + t.handshake;
        while Instant::now() < deadline {
            let left = deadline.saturating_duration_since(Instant::now());
            let m = recv_sysex(&pair.rx, left.min(Duration::from_millis(250)))?;
            if let Some(id) = identity_from_query(&m) {
                return Some(id);
            }
        }
    }
    None
}

pub fn find_device(t: &Timing, want: impl Fn(&DeviceKind) -> bool) -> Result<Option<(String, String, DeviceKind)>, InstallError> {
    let _g = MidiSessionGuard::take()?;
    find_device_inner(t, want)
}

/// Find an FM-1 running Bridge (`FM-1_902`). When `hello` is set, also a unit that answers Ception
/// HELLO by becoming the panel. The bool is true when the identity is the Bridge.
pub fn find_remote(t: &Timing, hello: bool) -> Result<Option<(String, bool)>, InstallError> {
    let _g = MidiSessionGuard::take()?;
    for (out, inp) in find_port_pairs(true)? {
        let mut pair = match open_pair(&out, &inp) {
            Ok(p) => p,
            Err(_) => continue,
        };
        let wait = if protocol::port_looks_like_fm1(&out) {
            t.handshake
        } else {
            Duration::from_millis(400)
        };
        let Some(id) = query_identity(&mut pair, wait) else {
            continue;
        };
        let k = kind_of(&id);
        if k.bridge {
            return Ok(Some((out, true)));
        }
        if k.loader || !hello {
            continue;
        }
        drain_rx(&pair.rx);
        let hello = [0xf0u8, 0x7d, b'C', b'B', 1, CeptionOp::Hello as u8, 0xf7];
        if pair.out.send(&hello).is_err() {
            continue;
        }
        let deadline = Instant::now() + Duration::from_millis(250);
        while Instant::now() < deadline {
            let rem = deadline.saturating_duration_since(Instant::now());
            if let Some(m) = recv_sysex(&pair.rx, rem.min(Duration::from_millis(50))) {
                if m.len() >= 8
                    && m[0] == 0xf0
                    && m[m.len() - 1] == 0xf7
                    && m[1..6] == [0x7d, b'C', b'B', 1, CeptionOp::Hello as u8]
                {
                    return Ok(Some((out, false)));
                }
            }
        }
    }
    Ok(None)
}

fn find_device_inner(t: &Timing, want: impl Fn(&DeviceKind) -> bool) -> Result<Option<(String, String, DeviceKind)>, InstallError> {
    Ok(open_device(t, want)?.map(|(_, o, i, k)| (o, i, k)))
}

/// One MIDI session plus identity (keeps the port open — needed for macOS / Web MIDI parity).
pub fn open_device(
    t: &Timing,
    want: impl Fn(&DeviceKind) -> bool,
) -> Result<Option<(MidiPair, String, String, DeviceKind)>, InstallError> {
    for (out, inp) in find_port_pairs(true)? {
        let mut pair = match open_pair(&out, &inp) {
            Ok(p) => p,
            Err(_) => continue,
        };
        let wait = if protocol::port_looks_like_fm1(&out) {
            t.handshake
        } else {
            Duration::from_millis(400)
        };
        if let Some(id) = query_identity(&mut pair, wait) {
            let k = kind_of(&id);
            if want(&k) {
                return Ok(Some((pair, out, inp, k)));
            }
        }
    }
    Ok(None)
}

fn wake_link(pair: &mut MidiPair, t: &Timing) {
    for _ in 0..t.handshake_tries {
        let _ = pair.out.send(&mupgrade_frame(CMD_QUERY, &[]));
        let deadline = Instant::now() + t.handshake;
        while Instant::now() < deadline {
            if let Some(m) = recv_sysex(&pair.rx, Duration::from_millis(100)) {
                if identity_from_query(&m).is_some() {
                    return;
                }
            }
        }
    }
}

fn is_device_read_request(d: &[u8]) -> bool {
    d.len() == 15
        && d[2] == CMD_READ
        && (d[3] as u16 | ((d[4] as u16) << 8)) == 8
}

fn serve_step(pair: &mut MidiPair, pkg: &UpgradePkg, done: u32, t: &Timing, mut on_bytes: impl FnMut(usize)) -> Result<(), InstallError> {
    drain_rx(&pair.rx);
    if done == STEP1_DONE {
        pair
            .out
            .send(&SYSEX_UPGRADE)
            .map_err(|e| InstallError(format!("MIDI UPGRADE send failed: {e}")))?;
    } else {
        wake_link(pair, t);
        drain_rx(&pair.rx);
        pair
            .out
            .send(&SYSEX_UPGRADE)
            .map_err(|e| InstallError(format!("MIDI UPGRADE send failed: {e}")))?;
    }
    let start = Instant::now();
    let mut last = Instant::now();
    let idle = if done == STEP1_DONE { t.step1_idle } else { t.step2_idle };
    let mut raw_in = 0u32;
    loop {
        let m = match recv_sysex(&pair.rx, Duration::from_millis(250)) {
            Some(m) => m,
            None => {
                if last.elapsed() > idle + t.after_upgrade {
                    if std::env::var_os("FM1_DEBUG").is_some() {
                        eprintln!("serve_step timeout (raw sysex in: {raw_in})");
                    }
                    let msg = if done == STEP1_DONE {
                        "device did not request package data (step 1 timeout). Power-cycle the FM-1 to Bridge home, then flash again."
                    } else {
                        "device stopped requesting package data (step 2 timeout)"
                    };
                    return Err(InstallError(msg.into()));
                }
                continue;
            }
        };
        raw_in += 1;
        let Some(d) = decode_mupgrade(&m) else {
            if std::env::var_os("FM1_DEBUG").is_some() {
                eprintln!("install: sysex len={} (not M-UPGRADE)", m.len());
            }
            continue;
        };
        if !is_device_read_request(&d) {
            if std::env::var_os("FM1_DEBUG").is_some() {
                eprintln!("mupgrade skip: len={} cmd={:02x}", d.len(), d[2]);
            }
            continue;
        }
        let mut sum = 0u32;
        for &b in &d[6..14] {
            sum += b as u32;
        }
        if !(sum as u8) != d[14] {
            if std::env::var_os("FM1_DEBUG").is_some() {
                eprintln!(
                    "mupgrade skip: bad csum (have {:02x} want {:02x})",
                    d[14],
                    !(sum as u8)
                );
            }
            continue;
        }
        last = Instant::now();
        if std::env::var_os("FM1_DEBUG").is_some() {
            eprintln!(
                "serve read addr=0x{:x} len={} body={:02x?}",
                u32::from_le_bytes([d[7], d[8], d[9], d[10]]),
                d[11] as u32 | ((d[12] as u32) << 8) | ((d[13] as u32) << 16),
                &d[6..14]
            );
        }
        let addr = u32::from_le_bytes([d[7], d[8], d[9], d[10]]);
        let len = d[11] as u32 | ((d[12] as u32) << 8) | ((d[13] as u32) << 16);
        let data = if addr == STEP1_DONE || addr == STEP2_DONE {
            SUCCESS[..len as usize].to_vec()
        } else {
            if len < 1 || len > 512 {
                return Err(InstallError(format!("bad read length {len}")));
            }
            let addr = addr as usize;
            let len = len as usize;
            if addr + len > pkg.logical.len() {
                return Err(InstallError(format!("read past package 0x{addr:x}+{len}")));
            }
            let from = addr.max(pkg.flash_offset);
            let to = (addr + len).min(pkg.flash_offset + pkg.flash_len);
            if to > from {
                on_bytes(to - from);
            }
            pkg.logical[addr..addr + len].to_vec()
        };
        let mut wait = t.before_reply;
        let since = start.elapsed();
        if since < t.after_upgrade {
            wait = wait.max(t.after_upgrade - since);
        }
        thread::sleep(wait);
        let mut body = d[6..14].to_vec();
        body.extend(data);
        let frame = mupgrade_frame(CMD_READ, &body);
        if let Err(e) = pair.out.send(&frame) {
            return Err(InstallError(format!("MIDI send failed ({} B): {e}", frame.len())));
        }
        // CoreMIDI accepts the reply before it is on the wire. confirm() is blocked until
        // this packet arrives, and it retries for 5 s. Hold the port, answer a repeat, and
        // only then close — closing early drops the success byte and the unit never resets.
        if addr == done {
            let grace_end = Instant::now() + Duration::from_secs(6);
            let mut sent_at = Instant::now();
            while Instant::now() < grace_end {
                let quiet = Duration::from_millis(1200).saturating_sub(sent_at.elapsed());
                if quiet.is_zero() {
                    break;
                }
                let Some(m) = recv_sysex(&pair.rx, quiet.min(Duration::from_millis(200))) else {
                    continue;
                };
                let Some(d) = decode_mupgrade(&m) else {
                    continue;
                };
                if !is_device_read_request(&d) {
                    continue;
                }
                let again = u32::from_le_bytes([d[7], d[8], d[9], d[10]]);
                if again != done {
                    continue;
                }
                let len = d[11] as usize | ((d[12] as usize) << 8) | ((d[13] as usize) << 16);
                let data = SUCCESS[..len.min(SUCCESS.len())].to_vec();
                let mut body = d[6..14].to_vec();
                body.extend(data);
                if pair.out.send(&mupgrade_frame(CMD_READ, &body)).is_err() {
                    break;
                }
                sent_at = Instant::now();
            }
            return Ok(());
        }
    }
}

/// Install a `.fwsc` onto the attached FM-1 (any firmware with a working step-1, unless already in loader).
pub fn install_pkg(
    pkg: &UpgradePkg,
    t: &Timing,
    allow_overwrite: bool,
    mut status: impl FnMut(&str),
    mut progress: impl FnMut(f32),
) -> Result<String, InstallError> {
    let _midi = MidiSessionGuard::take()?;
    status("Looking for FM-1…");
    let open = open_device(t, |_| true)?.ok_or_else(|| InstallError("No FM-1 on USB-MIDI.".into()))?;
    let (mut pair, mut out, mut inp, mut kind) = open;

    if kind.loader {
        status(&format!("Already in update loader ({}).", kind.identity));
    } else if !allow_overwrite {
        return Err(InstallError(format!(
            "FM-1 runs {}. Pass --yes to install {}.",
            kind.identity, pkg.identity
        )));
    }

    let total = pkg.flash_len
        + pkg.flash_len.saturating_sub(APP_FLASH)
        + 2 * pkg.res_len;
    let served = Arc::new(Mutex::new(0usize));

    if !kind.loader {
        status(&format!("Found {}. Step 1: stage update loader…", kind.identity));
        let served_c = served.clone();
        serve_step(&mut pair, pkg, STEP1_DONE, t, move |n| {
            *served_c.lock().unwrap() += n;
        })?;
        drop(pair);
        status("Step 1 done. The firmware is not on the unit yet — waiting for its update loader…");
        idle(t.settle);
        let dev = wait_loader(t, &mut status)?.ok_or_else(|| {
            InstallError(
                "The update loader did not start, so nothing was written. The FM-1 is still running the firmware it had. Power-cycle it and flash again.".into(),
            )
        })?;
        out = dev.0;
        inp = dev.1;
        kind = dev.2;
    } else {
        drop(pair);
    }

    status("Step 2: writing firmware…");
    let mut pair = open_pair(&out, &inp)?;
    let served_c = served.clone();
    serve_step(&mut pair, pkg, STEP2_DONE, t, move |n| {
        *served_c.lock().unwrap() += n;
        progress((*served_c.lock().unwrap() as f32 / total as f32).min(1.0));
    })?;
    status("Restarting…");
    idle(t.settle);

    let back = wait_app(t)?;
    Ok(back
        .map(|(_, _, k)| k.identity)
        .unwrap_or_else(|| pkg.identity.clone()))
}

fn wait_until(t: &Timing, max_wait: Duration, want: impl Fn(&DeviceKind) -> bool) -> Result<Option<(String, String, DeviceKind)>, InstallError> {
    let end = Instant::now() + max_wait;
    while Instant::now() < end {
        if let Some(d) = find_device_inner(t, &want)? {
            return Ok(Some(d));
        }
        idle(t.retry);
    }
    Ok(None)
}

fn query_identity(pair: &mut MidiPair, wait: Duration) -> Option<String> {
    let _ = pair.out.send(&mupgrade_frame(CMD_QUERY, &[]));
    let deadline = Instant::now() + wait;
    while Instant::now() < deadline {
        let left = deadline.saturating_duration_since(Instant::now());
        let Some(m) = recv_sysex(&pair.rx, left.min(Duration::from_millis(200))) else {
            continue;
        };
        if let Some(id) = identity_from_query(&m) {
            return Some(id);
        }
    }
    None
}

fn kind_of(identity: &str) -> DeviceKind {
    if let Some(k) = kind(identity) {
        return k;
    }
    let loader = identity.to_ascii_lowercase().contains("ota");
    DeviceKind {
        identity: identity.to_string(),
        loader,
        bridge: false,
        stock: false,
    }
}

fn wait_loader(t: &Timing, status: &mut impl FnMut(&str)) -> Result<Option<(String, String, DeviceKind)>, InstallError> {
    let end = Instant::now() + t.find_loader;
    let mut reported = String::new();
    while Instant::now() < end {
        let mut ports = find_port_pairs(true)?;
        ports.sort_by_key(|(name, _)| !protocol::port_looks_like_fm1(name));
        let mut saw_app = None;
        let mut found = None;
        for (out, inp) in &ports {
            let mut pair = match open_pair(out, inp) {
                Ok(p) => p,
                Err(_) => continue,
            };
            let wait = if protocol::port_looks_like_fm1(out) {
                Duration::from_millis(800)
            } else {
                Duration::from_millis(400)
            };
            let Some(id) = query_identity(&mut pair, wait) else {
                if std::env::var_os("FM1_DEBUG").is_some() {
                    eprintln!("wait_loader: no answer on {out}");
                }
                continue;
            };
            let k = kind_of(&id);
            if std::env::var_os("FM1_DEBUG").is_some() {
                eprintln!("wait_loader: {out} answers {}", k.identity);
            }
            if k.loader {
                status(&format!("Update loader is up ({} on {out}).", k.identity));
                found = Some((out.clone(), inp.clone(), k));
                break;
            }
            saw_app = Some(k.identity);
        }
        if let Some(dev) = found {
            return Ok(Some(dev));
        }
        let msg = if let Some(id) = saw_app {
            format!("Waiting for update loader… the unit is still {id}, so the new firmware is not loaded")
        } else if ports.is_empty() {
            "Waiting for update loader… USB-MIDI is not up yet".into()
        } else {
            let list = ports.iter().map(|(n, _)| n.as_str()).collect::<Vec<_>>().join(", ");
            format!("Waiting for update loader… no answer from {list}")
        };
        if msg != reported {
            reported = msg.clone();
            status(&msg);
        }
        idle(Duration::from_millis(250));
    }
    Ok(None)
}

fn wait_app(t: &Timing) -> Result<Option<(String, String, DeviceKind)>, InstallError> {
    wait_until(t, t.find_app, |k| !k.loader)
}

/// Query only: print identity or Bridge hint.
/// Send UPGRADE and print every SysEx received for `secs` (diagnostics).
pub fn sniff_upgrade(t: &Timing, secs: u64) -> Result<(), InstallError> {
    let _midi = MidiSessionGuard::take()?;
    let (mut pair, _, _, _) = open_device(t, |_| true)?
        .ok_or_else(|| InstallError("No FM-1 on USB-MIDI.".into()))?;
    drain_rx(&pair.rx);
    let _ = pair.out.send(&SYSEX_UPGRADE);
    eprintln!("sent UPGRADE; listening {secs}s…");
    let end = Instant::now() + Duration::from_secs(secs);
    let mut n = 0u32;
    while Instant::now() < end {
        if let Some(m) = recv_sysex(&pair.rx, Duration::from_millis(200)) {
            n += 1;
            eprintln!("#{n} sysex len={}", m.len());
            if let Some(d) = decode_mupgrade(&m) {
                let body_len = d[3] as u32 | ((d[4] as u32) << 8) | ((d[5] as u32) << 16);
                let sum: u32 = d[6..14].iter().map(|&b| b as u32).sum();
                let ok = ((!(sum as u8)) & 0xff) == d[14];
                eprintln!(
                    "    mupgrade cmd={:02x} body_len={body_len} inner_len={} csum_ok={ok} d14={:02x}",
                    d[2],
                    d.len(),
                    d[14]
                );
                if d.len() >= 15 {
                    eprintln!(
                        "    bytes {:02x?}",
                        &d[..15]
                    );
                }
            }
        }
    }
    eprintln!("done; {n} sysex");
    Ok(())
}

pub fn probe(t: &Timing) -> Result<(), InstallError> {
    let dev = find_device(t, |_| true)?;
    match dev {
        Some((out, _, k)) => {
            println!("port: {out}");
            println!("identity: {}", k.identity);
            if k.bridge {
                println!("mode: FM-1CeptionBridge");
            } else if k.loader {
                println!("mode: update loader");
            } else {
                println!("mode: guest / other firmware");
            }
            if !k.bridge && k.identity != BRIDGE_IDENTITY {
                println!("hint: install Bridge with `fm1-device install-bridge <FM-1CeptionBridge.fwsc>`");
            }
        }
        None => println!("No FM-1 found on USB-MIDI."),
    }
    Ok(())
}

pub fn load_pkg(path: &str) -> Result<UpgradePkg, InstallError> {
    let bytes = std::fs::read(path).map_err(|e| InstallError(e.to_string()))?;
    fm1_soc::fwsc::upgrade_pkg(&bytes).map_err(InstallError)
}

pub fn confirm(question: &str, yes: bool) -> Result<(), InstallError> {
    if yes {
        return Ok(());
    }
    eprint!("{question} [y/N] ");
    let _ = io::stderr().flush();
    let mut line = String::new();
    io::stdin().read_line(&mut line).map_err(|e| InstallError(e.to_string()))?;
    if line.trim().eq_ignore_ascii_case("y") {
        Ok(())
    } else {
        Err(InstallError("Aborted.".into()))
    }
}