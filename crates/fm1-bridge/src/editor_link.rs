//! Shrub's editor link, the same session the SHRUB VST's DeviceHub opens.
//!
//! A real FM-1 running Shrub answers `F0 22 24 35 20 <seq> F7` (HELLO). The bridge does not: it is
//! `FM-1_902` and speaks `F0 7D`. Once HELLO lands, `WATCH` with argument 1 asks for parameter
//! records only. Argument 3 would also stream the screen model (VIEW); this link never sends that,
//! and it never sends Big Screen pixels. The unit keeps drawing itself.
//!
//! The computer's engine is pushed onto the unit (SET PARAMS), and knobs on either side follow,
//! which is what DeviceHub does with `pushActivePatch` and `CHANGED`.

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, RecvTimeoutError};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use midir::{Ignore, MidiInput, MidiInputConnection, MidiOutput, MidiOutputConnection};

const PREFIX: [u8; 4] = [0xf0, 0x22, 0x24, 0x35];
const HELLO: u8 = 0x20;
const STATE: u8 = 0x21;
const GET_PATCH: u8 = 0x22;
const SET_PARAMS: u8 = 0x23;
const WATCH: u8 = 0x27;
const SYSTEM: u8 = 0x2f;
const CHANGED: u8 = 0x40;
const REPLACED: u8 = 0x41;
const RESET: u8 = 1;
const HOLD: u8 = 2;
const SYS_NAME: u8 = 5;
const SYS_NOTICE: u8 = 16;
/// Raw record bytes per SET PARAMS, under the device's 320-byte frame once packed.
const RAW_FRAME: usize = 210;

/// The emulated engine at the other end of the mirror. Called on the link thread.
pub struct EngineEnd {
    pub token: Box<dyn Fn() -> usize + Send + Sync>,
    pub send: Box<dyn Fn(&[u8]) + Send + Sync>,
    pub take: Box<dyn Fn() -> Option<Vec<u8>> + Send + Sync>,
    pub clear: Box<dyn Fn() + Send + Sync>,
}

struct Port {
    out: MidiOutputConnection,
    rx: mpsc::Receiver<Vec<u8>>,
    _in: MidiInputConnection<()>,
}

struct Live {
    stop: Arc<AtomicBool>,
    thread: Option<JoinHandle<()>>,
}

static LIVE: Mutex<Option<Live>> = Mutex::new(None);

pub fn running() -> bool {
    LIVE.lock().map(|g| g.is_some()).unwrap_or(false)
}

pub fn stop() {
    let live = LIVE.lock().ok().and_then(|mut g| g.take());
    if let Some(mut live) = live {
        live.stop.store(true, Ordering::Release);
        if let Some(t) = live.thread.take() {
            let _ = t.join();
        }
    }
}

/// Open `port` and start the link. `identity` is the M-UPGRADE name already read (FM-1_901, …).
/// `on_status(connected, text)` runs on the link thread.
pub fn start(
    port: &str,
    identity: &str,
    engine: EngineEnd,
    on_status: Box<dyn Fn(bool, &str) + Send>,
) -> bool {
    if port.is_empty() {
        return false;
    }
    stop();
    let stop = Arc::new(AtomicBool::new(false));
    let stop_th = stop.clone();
    let port = port.to_string();
    let identity = identity.to_string();
    let thread = thread::Builder::new()
        .name("fm1-shrub-link".into())
        .spawn(move || session(&port, &identity, engine, on_status, &stop_th))
        .ok();
    let Some(thread) = thread else {
        return false;
    };
    if let Ok(mut g) = LIVE.lock() {
        *g = Some(Live { stop, thread: Some(thread) });
    }
    true
}

fn session(port_name: &str, identity: &str, engine: EngineEnd, on_status: Box<dyn Fn(bool, &str) + Send>, stop: &AtomicBool) {
    let Some(mut port) = open_port(port_name) else {
        on_status(false, "Could not open the FM-1's MIDI port.");
        return;
    };
    let mut seq = 1u8;
    let mut pending = std::collections::VecDeque::new();
    let hello = request(HELLO, seq, &[]);
    let Some(reply) = transact(&mut port, &mut pending, &hello, HELLO + 0x10, seq, Duration::from_millis(600), stop) else {
        on_status(false, &format!("{identity} did not answer Shrub's editor hello. It is not Shrub, so the screen mirror is used instead."));
        return;
    };
    seq = seq.wrapping_add(1).max(1);
    let version = hello_version(&reply).unwrap_or_default();
    let ver = if version.is_empty() { identity.to_string() } else { format!("{version} · {identity}") };
    // WATCH 1: parameter records. Not 3, which would add the screen model.
    let watch = request(WATCH, seq, &[1]);
    let _ = transact(&mut port, &mut pending, &watch, WATCH + 0x10, seq, Duration::from_millis(400), stop);
    seq = seq.wrapping_add(1).max(1);
    on_status(true, &format!("Shrub {ver}. The screen stays on the unit."));

    let mut token = 0usize;
    let mut mirrored = false;
    let mut last_try = Instant::now() - Duration::from_secs(2);
    let mut quiet_unit = Instant::now();
    let mut quiet_engine = Instant::now();
    let mut edits = 0u32;
    let mut last_status = Instant::now();
    let mut said_waiting = false;

    while !stop.load(Ordering::Acquire) {
        while let Some(msg) = pending.pop_front().or_else(|| port.rx.try_recv().ok()) {
            dispatch_unit(&msg, &engine, &mut quiet_unit, &mut quiet_engine, &mut edits, &mut seq, &mut port, &mut pending, stop);
        }
        let now_token = (engine.token)();
        let switched = now_token != token;
        if now_token != 0 && (switched || !mirrored) && (switched || last_try.elapsed() >= Duration::from_secs(1)) {
            last_try = Instant::now();
            token = now_token;
            (engine.clear)();
            match mirror_engine(&engine, &mut port, &mut pending, &mut seq, identity, stop) {
                Ok(()) => {
                    mirrored = true;
                    quiet_unit = Instant::now() + Duration::from_millis(200);
                    quiet_engine = quiet_unit;
                    on_status(true, &format!("Shrub {ver}. This engine is on the unit. The screen stays there."));
                    said_waiting = false;
                }
                Err(_) => {
                    mirrored = false;
                    if !said_waiting {
                        said_waiting = true;
                        on_status(true, &format!("Shrub {ver} is on the unit. The engine has not answered yet, so nothing was copied."));
                    }
                }
            }
        }
        if mirrored {
            while let Some(msg) = (engine.take)() {
                if Instant::now() < quiet_engine {
                    continue;
                }
                if let Some(raw) = changed_records(&msg) {
                    send_records(&mut port, &mut pending, &mut seq, &raw, 0, stop);
                    quiet_unit = Instant::now() + Duration::from_millis(150);
                    edits = edits.saturating_add(1);
                } else if is_cmd(&msg, REPLACED) {
                    if let Some(patch) = read_engine_patch(&engine, &mut seq) {
                        for (flags, raw) in set_param_chunks(&patch) {
                            send_records(&mut port, &mut pending, &mut seq, &raw, flags, stop);
                        }
                        if let Some(preset) = read_engine_preset(&engine, &mut seq) {
                            send_name_to_unit(&mut port, &mut pending, &mut seq, &preset, stop);
                        }
                        quiet_unit = Instant::now() + Duration::from_millis(200);
                    }
                }
            }
        }
        if edits > 0 && last_status.elapsed() >= Duration::from_millis(200) {
            last_status = Instant::now();
            on_status(true, &format!("Shrub {ver}. This engine is on the unit · {edits}. The screen stays there."));
        }
        if pending.is_empty() {
            if let Ok(msg) = port.rx.recv_timeout(Duration::from_millis(30)) {
                pending.push_back(msg);
            }
        }
    }
    let off = request(WATCH, next_seq(&mut seq), &[0]);
    let _ = port.out.send(&off);
}

/// HELLO the engine, copy its patch onto the unit, then watch the engine for later edits.
fn mirror_engine(
    engine: &EngineEnd,
    port: &mut Port,
    pending: &mut std::collections::VecDeque<Vec<u8>>,
    seq: &mut u8,
    identity: &str,
    stop: &AtomicBool,
) -> Result<(), ()> {
    let s = next_seq(seq);
    (engine.send)(&request(HELLO, s, &[]));
    if wait_engine(engine, HELLO + 0x10, s, Duration::from_millis(400)).is_none() {
        return Err(());
    }
    let Some(patch) = read_engine_patch(engine, seq) else {
        return Err(());
    };
    for (flags, raw) in set_param_chunks(&patch) {
        send_records(port, pending, seq, &raw, flags, stop);
    }
    send_notice(port, pending, seq, "FM-1CEPTION", identity, stop);
    let s = next_seq(seq);
    (engine.send)(&request(WATCH, s, &[1]));
    let _ = wait_engine(engine, WATCH + 0x10, s, Duration::from_millis(400));
    Ok(())
}

fn dispatch_unit(
    msg: &[u8],
    engine: &EngineEnd,
    quiet_unit: &mut Instant,
    quiet_engine: &mut Instant,
    edits: &mut u32,
    seq: &mut u8,
    port: &mut Port,
    pending: &mut std::collections::VecDeque<Vec<u8>>,
    stop: &AtomicBool,
) {
    if Instant::now() < *quiet_unit {
        return;
    }
    if (engine.token)() == 0 {
        return;
    }
    if let Some(raw) = changed_records(msg) {
        push_to_engine(engine, seq, &raw, 0);
        *quiet_engine = Instant::now() + Duration::from_millis(150);
        *edits = edits.saturating_add(1);
    } else if is_cmd(msg, REPLACED) {
        if let Some(patch) = read_patch(port, pending, seq, stop) {
            for (flags, raw) in set_param_chunks(&patch) {
                push_to_engine(engine, seq, &raw, flags);
            }
            // The patch is the sound. The name is STATE's, then SYSTEM NAME, or HOME keeps the old one.
            if let Some(preset) = read_unit_preset(port, pending, seq, stop) {
                send_name_to_engine(engine, seq, &preset);
            }
            *quiet_engine = Instant::now() + Duration::from_millis(200);
        }
    }
}

struct PresetName {
    slot: u8,
    category: u8,
    name: [u8; 16],
}

fn read_unit_preset(
    port: &mut Port,
    pending: &mut std::collections::VecDeque<Vec<u8>>,
    seq: &mut u8,
    stop: &AtomicBool,
) -> Option<PresetName> {
    let s = next_seq(seq);
    let reply = transact(port, pending, &request(STATE, s, &[]), STATE + 0x10, s, Duration::from_millis(400), stop)?;
    parse_state_name(&reply)
}

fn read_engine_preset(engine: &EngineEnd, seq: &mut u8) -> Option<PresetName> {
    let s = next_seq(seq);
    (engine.send)(&request(STATE, s, &[]));
    parse_state_name(&wait_engine(engine, STATE + 0x10, s, Duration::from_millis(400))?)
}

fn send_name_to_engine(engine: &EngineEnd, seq: &mut u8, preset: &PresetName) {
    let s = next_seq(seq);
    (engine.send)(&name_request(preset, s));
    let _ = wait_engine(engine, SYSTEM + 0x10, s, Duration::from_millis(300));
}

fn send_name_to_unit(
    port: &mut Port,
    pending: &mut std::collections::VecDeque<Vec<u8>>,
    seq: &mut u8,
    preset: &PresetName,
    stop: &AtomicBool,
) {
    let s = next_seq(seq);
    let _ = transact(port, pending, &name_request(preset, s), SYSTEM + 0x10, s, Duration::from_millis(300), stop);
}

fn name_request(preset: &PresetName, seq: u8) -> Vec<u8> {
    let mut args = vec![SYS_NAME, preset.slot, preset.category];
    args.extend_from_slice(&preset.name);
    request(SYSTEM, seq, &args)
}

/// STATE's reply: preset, count, category, flags, then the 16-byte name. The patch records do not carry it.
fn parse_state_name(msg: &[u8]) -> Option<PresetName> {
    let data = payload(msg)?;
    if data.len() < 24 || data[1] != 0 {
        return None;
    }
    let slot = read_u14(&data[2..])?;
    if slot >= 128 {
        return None;
    }
    let mut name = [0u8; 16];
    name.copy_from_slice(&data[8..24]);
    Some(PresetName { slot: slot as u8, category: data[6] & 0x7f, name })
}

fn push_to_engine(engine: &EngineEnd, seq: &mut u8, raw: &[u8], flags: u8) {
    let s = next_seq(seq);
    (engine.send)(&records_request(raw, flags, s));
    let _ = wait_engine(engine, SET_PARAMS + 0x10, s, Duration::from_millis(300));
}

fn send_records(
    port: &mut Port,
    pending: &mut std::collections::VecDeque<Vec<u8>>,
    seq: &mut u8,
    raw: &[u8],
    flags: u8,
    stop: &AtomicBool,
) {
    let s = next_seq(seq);
    let frame = records_request(raw, flags, s);
    let _ = transact(port, pending, &frame, SET_PARAMS + 0x10, s, Duration::from_millis(250), stop);
}

fn send_notice(
    port: &mut Port,
    pending: &mut std::collections::VecDeque<Vec<u8>>,
    seq: &mut u8,
    title: &str,
    sub: &str,
    stop: &AtomicBool,
) {
    let mut args = vec![SYS_NOTICE];
    push_name(&mut args, title);
    push_name(&mut args, sub);
    let s = next_seq(seq);
    let frame = request(SYSTEM, s, &args);
    let _ = transact(port, pending, &frame, SYSTEM + 0x10, s, Duration::from_millis(250), stop);
}

fn read_patch(
    port: &mut Port,
    pending: &mut std::collections::VecDeque<Vec<u8>>,
    seq: &mut u8,
    stop: &AtomicBool,
) -> Option<Vec<u8>> {
    let mut got = Vec::new();
    let mut gen: Option<u32> = None;
    for _ in 0..40 {
        if stop.load(Ordering::Acquire) {
            return None;
        }
        let s = next_seq(seq);
        let frame = request(GET_PATCH, s, &u14(got.len() as u32));
        let reply = transact(port, pending, &frame, GET_PATCH + 0x10, s, Duration::from_millis(500), stop)?;
        let part = parse_patch_reply(&reply)?;
        if gen.is_some_and(|g| g != part.gen) {
            got.clear();
            gen = None;
            continue;
        }
        gen = Some(part.gen);
        if part.offset != got.len() as u32 {
            return None;
        }
        got.extend_from_slice(&part.bytes);
        if got.len() as u32 >= part.total || part.bytes.is_empty() {
            return Some(got);
        }
    }
    None
}

fn read_engine_patch(engine: &EngineEnd, seq: &mut u8) -> Option<Vec<u8>> {
    let mut got = Vec::new();
    let mut gen: Option<u32> = None;
    for _ in 0..40 {
        let s = next_seq(seq);
        (engine.send)(&request(GET_PATCH, s, &u14(got.len() as u32)));
        let reply = wait_engine(engine, GET_PATCH + 0x10, s, Duration::from_millis(500))?;
        let part = parse_patch_reply(&reply)?;
        if gen.is_some_and(|g| g != part.gen) {
            got.clear();
            gen = None;
            continue;
        }
        gen = Some(part.gen);
        if part.offset != got.len() as u32 {
            return None;
        }
        got.extend_from_slice(&part.bytes);
        if got.len() as u32 >= part.total || part.bytes.is_empty() {
            return Some(got);
        }
    }
    None
}

fn wait_engine(engine: &EngineEnd, cmd: u8, seq: u8, timeout: Duration) -> Option<Vec<u8>> {
    let end = Instant::now() + timeout;
    while Instant::now() < end {
        if let Some(msg) = (engine.take)() {
            if frame_seq(&msg) == Some((cmd, seq)) && frame_rc(&msg) == Some(0) {
                return Some(msg);
            }
        } else {
            thread::sleep(Duration::from_millis(10));
        }
    }
    None
}

/// Send one request and wait for its reply. Anything else that arrives is kept in `pending`.
fn transact(
    port: &mut Port,
    pending: &mut std::collections::VecDeque<Vec<u8>>,
    frame: &[u8],
    cmd: u8,
    seq: u8,
    timeout: Duration,
    stop: &AtomicBool,
) -> Option<Vec<u8>> {
    port.out.send(frame).ok()?;
    let end = Instant::now() + timeout;
    while Instant::now() < end && !stop.load(Ordering::Acquire) {
        let left = end.saturating_duration_since(Instant::now());
        match port.rx.recv_timeout(left.min(Duration::from_millis(50))) {
            Ok(msg) => {
                if frame_seq(&msg) == Some((cmd, seq)) {
                    return (frame_rc(&msg) == Some(0)).then_some(msg);
                }
                pending.push_back(msg);
            }
            Err(RecvTimeoutError::Timeout) => continue,
            Err(RecvTimeoutError::Disconnected) => return None,
        }
    }
    None
}

fn open_port(name: &str) -> Option<Port> {
    let mut midi_in = MidiInput::new("fm1-shrub-in").ok()?;
    midi_in.ignore(Ignore::None);
    let midi_out = MidiOutput::new("fm1-shrub-out").ok()?;
    let in_port = midi_in.ports().into_iter().find(|p| midi_in.port_name(p).ok().as_deref() == Some(name))?;
    let out_port = midi_out.ports().into_iter().find(|p| midi_out.port_name(p).ok().as_deref() == Some(name))?;
    let (tx, rx) = mpsc::channel();
    let input = midi_in
        .connect(&in_port, "fm1-shrub", move |_stamp, msg, _| {
            if !msg.is_empty() && msg[0] == 0xf0 {
                let _ = tx.send(msg.to_vec());
            }
        }, ())
        .ok()?;
    let out = midi_out.connect(&out_port, "fm1-shrub").ok()?;
    Some(Port { out, rx, _in: input })
}

fn next_seq(seq: &mut u8) -> u8 {
    let s = *seq & 0x7f;
    let s = if s == 0 { 1 } else { s };
    *seq = s.wrapping_add(1) & 0x7f;
    s
}

fn request(cmd: u8, seq: u8, args: &[u8]) -> Vec<u8> {
    let mut m = Vec::with_capacity(6 + args.len());
    m.extend_from_slice(&PREFIX);
    m.push(cmd);
    m.push(seq & 0x7f);
    m.extend_from_slice(args);
    m.push(0xf7);
    m
}

fn records_request(raw: &[u8], flags: u8, seq: u8) -> Vec<u8> {
    let mut packed = Vec::new();
    pack7(raw, &mut packed);
    let mut args = vec![flags & 0x7f];
    args.extend(packed);
    request(SET_PARAMS, seq, &args)
}

fn set_param_chunks(records: &[u8]) -> Vec<(u8, Vec<u8>)> {
    if records.is_empty() {
        return vec![(RESET, Vec::new())];
    }
    let mut chunks = Vec::new();
    let mut off = 0;
    while off < records.len() {
        let mut n = 0;
        while off + n + 2 <= records.len() {
            let rec = 2 + records[off + n + 1] as usize;
            if off + n + rec > records.len() || (n > 0 && n + rec > RAW_FRAME) {
                break;
            }
            n += rec;
        }
        if n == 0 {
            break;
        }
        chunks.push(records[off..off + n].to_vec());
        off += n;
    }
    let last = chunks.len().saturating_sub(1);
    chunks
        .into_iter()
        .enumerate()
        .map(|(i, raw)| {
            let flags = (if i == 0 { RESET } else { 0 }) | (if i == last { 0 } else { HOLD });
            (flags, raw)
        })
        .collect()
}

fn push_name(out: &mut Vec<u8>, s: &str) {
    let upper = s.to_ascii_uppercase();
    let bytes = upper.as_bytes();
    for i in 0..16 {
        let c = bytes.get(i).copied().unwrap_or(0);
        out.push(if (0x20..=0x7e).contains(&c) { c } else { b' ' });
    }
}

fn u14(v: u32) -> [u8; 2] {
    [(v & 0x7f) as u8, ((v >> 7) & 0x7f) as u8]
}

struct PatchPart {
    offset: u32,
    total: u32,
    gen: u32,
    bytes: Vec<u8>,
}

/// Reply data is offset, total, gen, then the packed bytes. Same order as editor.c and the web editor.
fn parse_patch_reply(msg: &[u8]) -> Option<PatchPart> {
    let data = payload(msg)?;
    if data.len() < 8 || data[1] != 0 {
        return None;
    }
    let offset = read_u14(&data[2..])?;
    let total = read_u14(&data[4..])?;
    let gen = read_u14(&data[6..])?;
    let bytes = unpack7(&data[8..])?;
    Some(PatchPart { offset, total, gen, bytes })
}

fn hello_version(msg: &[u8]) -> Option<String> {
    let data = payload(msg)?;
    // seq, rc, protocol u14, hash u32 (5), counts u14×4, storage u7, then the version text
    if data.len() < 18 || data[1] != 0 {
        return None;
    }
    let text = &data[18..];
    let end = text.iter().position(|&c| c == 0).unwrap_or(text.len());
    let s: String = text[..end].iter().map(|&c| c as char).collect();
    Some(s)
}

fn changed_records(msg: &[u8]) -> Option<Vec<u8>> {
    if !is_cmd(msg, CHANGED) {
        return None;
    }
    let data = payload(msg)?;
    if data.len() < 2 {
        return None;
    }
    let raw = unpack7(&data[2..])?;
    if raw.is_empty() { None } else { Some(raw) }
}

fn is_cmd(msg: &[u8], cmd: u8) -> bool {
    msg.len() >= 6 && msg[0] == 0xf0 && msg[msg.len() - 1] == 0xf7 && msg[1..4] == PREFIX[1..] && msg[4] == cmd
}

fn payload(msg: &[u8]) -> Option<&[u8]> {
    if !is_cmd(msg, msg.get(4).copied()?) {
        return None;
    }
    Some(&msg[5..msg.len() - 1])
}

fn frame_seq(msg: &[u8]) -> Option<(u8, u8)> {
    let data = payload(msg)?;
    Some((msg[4], data.first().copied()? & 0x7f))
}

fn frame_rc(msg: &[u8]) -> Option<u8> {
    payload(msg)?.get(1).copied()
}

fn read_u14(p: &[u8]) -> Option<u32> {
    Some((p.first()? & 0x7f) as u32 | ((p.get(1)? & 0x7f) as u32) << 7)
}

fn pack7(input: &[u8], out: &mut Vec<u8>) {
    let mut i = 0;
    while i < input.len() {
        let g = (input.len() - i).min(7);
        let mut top = 0u8;
        for j in 0..g {
            top |= ((input[i + j] >> 7) & 1) << j;
        }
        out.push(top);
        for j in 0..g {
            out.push(input[i + j] & 0x7f);
        }
        i += g;
    }
}

fn unpack7(input: &[u8]) -> Option<Vec<u8>> {
    if input.len() % 8 == 1 {
        return None;
    }
    let mut out = Vec::new();
    let mut i = 0;
    while i < input.len() {
        let top = input[i];
        i += 1;
        let g = (input.len() - i).min(7);
        if top >> g != 0 {
            return None;
        }
        for j in 0..g {
            out.push((input[i + j] & 0x7f) | (((top >> j) & 1) << 7));
        }
        i += g;
    }
    Some(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn watch_is_dsp_only() {
        let m = request(WATCH, 3, &[1]);
        assert_eq!(m, vec![0xf0, 0x22, 0x24, 0x35, 0x27, 3, 1, 0xf7]);
    }

    #[test]
    fn hello_version_and_patch_order_match_the_firmware() {
        // seq, rc, protocol 6, hash 0, four u14 counts, storage 0, "V1.50"
        let mut data = vec![4, 0, 6, 0];
        data.extend_from_slice(&[0, 0, 0, 0, 0]); // hash
        data.extend_from_slice(&[1, 0, 2, 0, 3, 0, 4, 0, 0]);
        data.extend_from_slice(b"V1.50");
        data.push(0);
        let mut msg = vec![0xf0, 0x22, 0x24, 0x35, 0x30];
        msg.extend(data);
        msg.push(0xf7);
        assert_eq!(hello_version(&msg).as_deref(), Some("V1.50"));

        // offset 0, total 2, gen 9, packed one record 01 01 7f
        let mut packed = Vec::new();
        pack7(&[0x01, 0x01, 0x7f], &mut packed);
        let mut reply = vec![0xf0, 0x22, 0x24, 0x35, 0x32, 1, 0, 0, 0, 2, 0, 9, 0];
        reply.extend(packed);
        reply.push(0xf7);
        let part = parse_patch_reply(&reply).unwrap();
        assert_eq!(part.offset, 0);
        assert_eq!(part.total, 2);
        assert_eq!(part.gen, 9);
        assert_eq!(part.bytes, vec![0x01, 0x01, 0x7f]);
    }

    #[test]
    fn a_patch_resets_on_the_first_frame_and_holds_until_the_last() {
        let rec = vec![1u8, 1, 0];
        let mut raw = Vec::new();
        while raw.len() < RAW_FRAME + 3 {
            raw.extend_from_slice(&rec);
        }
        let chunks = set_param_chunks(&raw);
        assert!(chunks.len() >= 2);
        assert_eq!(chunks[0].0 & RESET, RESET);
        assert_eq!(chunks[0].0 & HOLD, HOLD);
        assert_eq!(chunks.last().unwrap().0 & HOLD, 0);
    }

    #[test]
    fn state_carries_the_preset_name_the_patch_does_not() {
        let mut data = vec![1, 0, 7, 0, 0, 1, 2, 0];
        data.extend_from_slice(b"BASS 1\0\0\0\0\0\0\0\0\0\0");
        let mut msg = vec![0xf0, 0x22, 0x24, 0x35, STATE + 0x10];
        msg.extend(data);
        msg.push(0xf7);
        let preset = parse_state_name(&msg).unwrap();
        assert_eq!(preset.slot, 7);
        assert_eq!(preset.category, 2);
        assert_eq!(&preset.name[..6], b"BASS 1");
        let frame = name_request(&preset, 4);
        assert_eq!(&frame[4..8], &[SYSTEM, 4, SYS_NAME, 7]);
        assert_eq!(&frame[9..15], b"BASS 1");
    }
}
