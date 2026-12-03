//! Push the host emulator's LCD to Bridge (`F0 7D 'F' 'S'` row spans).

use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicU8, Ordering};
use std::sync::{Arc, Condvar, Mutex, OnceLock};
use std::thread;
use std::time::{Duration, Instant};

use midir::{Ignore, MidiInput, MidiInputConnection, MidiOutput, MidiOutputConnection};

use crate::bigscreen::{FrameBuffer, HEIGHT, WIDTH};
use crate::upgrade::{self, Timing};

/// Selected emulator firmware state for panel arbitration.
pub const GUEST_NONE: u8 = 0;
pub const GUEST_OTHER: u8 = 1;
pub const GUEST_SHRUB: u8 = 2;

struct Shared {
    port: String,
    /// The bound port is FM-1CeptionBridge (`FM-1_902`), not a SHRUB unit borrowed as a panel.
    is_bridge: bool,
    paused: bool,
    /// Host is done with a non-bridge panel: send ABORT, then drop the port.
    abort: bool,
    /// Bumped by the pump thread whenever an ABORT completes and `conn` is closed.
    abort_seq: u64,
    frame: Vec<u16>,
    generation: u64,
    /// Bit i set: sim matrix LED i is lit (0 OCT− … 13 REC, 14..40 keys).
    leds: u64,
}

struct Hub {
    shared: Mutex<Shared>,
    cv: Condvar,
}

static HUB: OnceLock<Arc<Hub>> = OnceLock::new();
static STARTED: AtomicBool = AtomicBool::new(false);
static PROBING: AtomicBool = AtomicBool::new(false);
/// `GUEST_NONE` (no firmware), `GUEST_OTHER` (non-SHRUB firmware), or `GUEST_SHRUB` (SHRUB firmware).
/// A Bridge (`FM-1_902`) receives any loaded firmware. A SHRUB unit is only borrowed for `GUEST_OTHER`.
static GUEST_MODE: AtomicU8 = AtomicU8::new(GUEST_NONE);
/// Set when a SHRUB unit explicitly exits Remote mode (HOME+GLO -> ABORT), so `maintain()` does not
/// immediately hijack it back 2 seconds later. Cleared on explicit `bind_kind` or guest mode change.
static USER_DETACHED: AtomicBool = AtomicBool::new(false);
static PANEL: OnceLock<Mutex<VecDeque<PanelEvent>>> = OnceLock::new();

#[derive(Clone, Copy, Debug)]
pub struct PanelEvent {
    pub kind: u8,
    pub id: u8,
    pub value: i16,
}

fn panel_q() -> &'static Mutex<VecDeque<PanelEvent>> {
    PANEL.get_or_init(|| Mutex::new(VecDeque::with_capacity(64)))
}

fn push_panel(ev: PanelEvent) {
    let mut q = panel_q().lock().unwrap();
    if q.len() >= 256 {
        q.pop_front();
    }
    q.push_back(ev);
}

fn note_sysex(msg: &[u8]) {
    if msg.len() == 7
        && msg[0] == 0xf0
        && msg[6] == 0xf7
        && msg[1..6] == [0x7d, b'C', b'B', 1, 0x12]
    {
        USER_DETACHED.store(true, Ordering::Release);
        release();
        return;
    }
    if msg.len() != 9 || msg[0] != 0xf0 || msg[8] != 0xf7 || msg[1] != 0x7d || msg[2] != b'P' || msg[3] != b'N' {
        return;
    }
    let kind = msg[4];
    let id = msg[5];
    let value = if kind == 3 {
        msg[6] as i16 - 64
    } else if kind == 4 {
        (msg[6] as i16) | ((msg[7] as i16) << 7)
    } else {
        msg[6] as i16
    };
    push_panel(PanelEvent { kind, id, value });
}

pub fn poll_panel() -> Option<PanelEvent> {
    panel_q().lock().unwrap().pop_front()
}

fn hub() -> Arc<Hub> {
    HUB.get_or_init(|| {
        Arc::new(Hub {
            shared: Mutex::new(Shared {
                port: String::new(),
                is_bridge: false,
                paused: false,
                abort: false,
                abort_seq: 0,
                frame: vec![0; WIDTH * HEIGHT],
                generation: 0,
                leds: 0,
            }),
            cv: Condvar::new(),
        })
    })
    .clone()
}

fn ensure_thread() {
    if STARTED.swap(true, Ordering::AcqRel) {
        return;
    }
    let hub = hub();
    thread::spawn(move || pump(hub));
}

struct Link {
    port: String,
    out: MidiOutputConnection,
    _in: MidiInputConnection<()>,
}

/// USB MIDI accepts a SysEx immediately into a large host buffer, then the panel drains it while it blits.
/// Stay at about one span ahead of that drain, or the buffer plays back a minute of old screens.
const WIRE_BYTES_PER_SEC: u64 = 64_000;
const SPAN_OVERHEAD: Duration = Duration::from_micros(2_000);

fn pipe_charge(free_at: &mut Instant, n: usize) {
    let us = (n as u64).saturating_mul(1_000_000) / WIRE_BYTES_PER_SEC;
    let add = Duration::from_micros(us) + SPAN_OVERHEAD;
    let base = Instant::now().max(*free_at);
    *free_at = base + add;
}

/// Wait until the previous span should have reached the panel. False: a newer frame arrived; send that instead.
fn pipe_ready(hub: &Hub, gen: u64, free_at: &Instant) -> bool {
    loop {
        let now = Instant::now();
        if now >= *free_at {
            return hub.shared.lock().unwrap().generation == gen;
        }
        let slice = (*free_at - now).min(Duration::from_millis(4));
        thread::sleep(slice);
        if hub.shared.lock().unwrap().generation != gen {
            return false;
        }
    }
}

fn pump(hub: Arc<Hub>) {
    let mut conn: Option<Link> = None;
    let mut sent = vec![0u16; WIDTH * HEIGHT];
    let mut sent_gen = 0u64;
    let mut sent_leds = 0u64;
    let mut cursor = 0usize;
    let mut free_at = Instant::now();
    loop {
        let (port, is_bridge, paused, abort, frame, gen, leds) = {
            let mut g = hub.shared.lock().unwrap();
            if g.generation == sent_gen && g.leds == sent_leds && !g.abort {
                let (guard, _) = hub.cv.wait_timeout(g, Duration::from_millis(200)).unwrap();
                g = guard;
            }
            (g.port.clone(), g.is_bridge, g.paused, g.abort, g.frame.clone(), g.generation, g.leds)
        };
        if abort {
            if !port.is_empty() && conn.as_ref().map(|l| l.port != port).unwrap_or(true) {
                conn = open_link(&port);
            }
            if let Some(link) = conn.as_mut() {
                let bye = [0xf0u8, 0x7d, b'C', b'B', 1, 0x12, 0xf7];
                let _ = link.out.send(&bye);
            }
            conn = None;
            let mut g = hub.shared.lock().unwrap();
            // Only clear if another thread has not rebound to a different port while we were unlocked.
            if g.abort && g.port == port {
                g.abort = false;
                g.port.clear();
                g.is_bridge = false;
                g.generation = g.generation.wrapping_add(1);
                sent_gen = g.generation;
            }
            g.abort_seq = g.abort_seq.wrapping_add(1);
            drop(g);
            hub.cv.notify_all();
            continue;
        }
        if paused || port.is_empty() {
            conn = None;
            sent_gen = gen;
            sent_leds = leds;
            free_at = Instant::now();
            continue;
        }
        let reopen = conn.as_ref().map(|l| l.port != port).unwrap_or(true);
        if reopen {
            conn = open_link(&port);
            if conn.is_none() {
                thread::sleep(Duration::from_millis(400));
                continue;
            }
            sent.fill(0xffff);
            sent_leds = !leds;
            cursor = 0;
            if !is_bridge {
                if let Some(link) = conn.as_mut() {
                    let hello = [0xf0u8, 0x7d, b'C', b'B', 1, 1, 0xf7];
                    let _ = link.out.send(&hello);
                }
                // Let SHRUB enter Remote mode and finish its "WAITING FOR HOST" splash before row 0 lands.
                free_at = Instant::now() + Duration::from_millis(80);
            } else {
                free_at = Instant::now();
            }
        }
        let Some(link) = conn.as_mut() else { continue };
        if leds != sent_leds {
            if !pipe_ready(&hub, gen, &free_at) {
                continue;
            }
            if link.out.send(&led_sysex(leds)).is_err() {
                conn = None;
                continue;
            }
            sent_leds = leds;
            pipe_charge(&mut free_at, 11);
        }
        let mut failed = false;
        let mut restarted = false;
        for _ in 0..HEIGHT {
            if hub.shared.lock().unwrap().generation != gen {
                restarted = true;
                break;
            }
            let y = cursor;
            let row = &frame[y * WIDTH..(y + 1) * WIDTH];
            let prev = &sent[y * WIDTH..(y + 1) * WIDTH];
            if row == prev {
                cursor = (cursor + 1) % HEIGHT;
                continue;
            }
            let mut row_ok = true;
            for (_x, msg) in FrameBuffer::encode_row(y, row) {
                if !pipe_ready(&hub, gen, &free_at) {
                    row_ok = false;
                    restarted = true;
                    break;
                }
                if link.out.send(&msg).is_err() {
                    failed = true;
                    row_ok = false;
                    break;
                }
                pipe_charge(&mut free_at, msg.len());
            }
            if !row_ok {
                break;
            }
            sent[y * WIDTH..(y + 1) * WIDTH].copy_from_slice(row);
            cursor = (cursor + 1) % HEIGHT;
        }
        if failed {
            conn = None;
        } else if !restarted && hub.shared.lock().unwrap().generation == gen {
            sent_gen = gen;
        }
    }
}

fn led_sysex(bits: u64) -> [u8; 11] {
    let mut m = [0u8; 11];
    m[0] = 0xf0;
    m[1] = 0x7d;
    m[2] = b'L';
    m[3] = b'D';
    for i in 0..6 {
        m[4 + i] = ((bits >> (7 * i)) & 0x7f) as u8;
    }
    m[10] = 0xf7;
    m
}

fn open_link(port: &str) -> Option<Link> {
    let mut input = MidiInput::new("fm1-panel").ok()?;
    input.ignore(Ignore::None);
    let in_port = input.ports().into_iter().find(|p| input.port_name(p).ok().as_deref() == Some(port))?;
    let in_conn = input
        .connect(
            &in_port,
            "fm1-panel",
            move |_stamp, msg, _| note_sysex(msg),
            (),
        )
        .ok()?;
    let output = MidiOutput::new("fm1-screen").ok()?;
    let out_port = output.ports().into_iter().find(|p| output.port_name(p).ok().as_deref() == Some(port))?;
    let out = output.connect(&out_port, "fm1-screen").ok()?;
    Some(Link { port: port.to_string(), out, _in: in_conn })
}

pub fn bound() -> bool {
    let h = hub();
    let g = h.shared.lock().unwrap();
    !g.port.is_empty()
}

pub fn bind(port: &str) {
    bind_kind(port, true);
}

pub fn bind_kind(port: &str, is_bridge: bool) {
    ensure_thread();
    USER_DETACHED.store(false, Ordering::Release);
    let h = hub();
    let mut g = h.shared.lock().unwrap();
    if g.port != port || g.is_bridge != is_bridge {
        g.port = port.to_string();
        g.is_bridge = is_bridge;
        g.generation = g.generation.wrapping_add(1);
    }
    g.paused = false;
    g.abort = false;
    drop(g);
    h.cv.notify_all();
}

/// Tell `port` to leave the panel (Ception ABORT) and wait until the port is closed so another link
/// (such as Shrub's editor link) can open it cleanly without racing.
pub fn abort_unit(port: &str) {
    if port.is_empty() {
        return;
    }
    ensure_thread();
    let h = hub();
    let mut g = h.shared.lock().unwrap();
    let prev_seq = g.abort_seq;
    g.port = port.to_string();
    g.is_bridge = false;
    g.paused = false;
    g.abort = true;
    g.generation = g.generation.wrapping_add(1);
    h.cv.notify_all();
    let deadline = Instant::now() + Duration::from_millis(400);
    while g.abort_seq == prev_seq {
        let rem = deadline.saturating_duration_since(Instant::now());
        if rem.is_zero() {
            break;
        }
        let (guard, _) = h.cv.wait_timeout(g, rem).unwrap();
        g = guard;
    }
    drop(g);
    // Give the unit a brief moment to process ABORT and leave Remote mode before editor HELLO.
    thread::sleep(Duration::from_millis(60));
}

/// Selected emulator firmware state (`GUEST_NONE`, `GUEST_OTHER`, or `GUEST_SHRUB`).
/// A Bridge (`FM-1_902`) keeps receiving any loaded firmware. A SHRUB unit is only borrowed for
/// `GUEST_OTHER` and is released (ABORT) otherwise.
pub fn set_guest_mode(mode: u8) {
    let prev = GUEST_MODE.swap(mode, Ordering::AcqRel);
    if prev != mode {
        USER_DETACHED.store(false, Ordering::Release);
    }
    if mode == GUEST_OTHER {
        return;
    }
    let h = hub();
    let mut g = h.shared.lock().unwrap();
    if !g.port.is_empty() && !g.is_bridge && !g.abort {
        g.abort = true;
        g.generation = g.generation.wrapping_add(1);
        drop(g);
        h.cv.notify_all();
    }
}

pub fn set_guest_shrub(on: bool) {
    set_guest_mode(if on { GUEST_SHRUB } else { GUEST_OTHER });
}

/// Drop the MIDI port for an install. Call `release` when the install finishes.
pub fn suspend() {
    let h = hub();
    let mut g = h.shared.lock().unwrap();
    g.paused = true;
    g.generation = g.generation.wrapping_add(1);
    drop(g);
    h.cv.notify_one();
    thread::sleep(Duration::from_millis(50));
}

pub fn release() {
    let h = hub();
    let mut g = h.shared.lock().unwrap();
    g.paused = false;
    g.port.clear();
    g.is_bridge = false;
    g.abort = false;
    g.generation = g.generation.wrapping_add(1);
    drop(g);
    h.cv.notify_one();
}

pub fn push_frame(px: &[u16]) {
    if px.len() != WIDTH * HEIGHT {
        return;
    }
    ensure_thread();
    let h = hub();
    let mut g = h.shared.lock().unwrap();
    if g.paused
        || g.port.is_empty()
        || g.abort
        || (!g.is_bridge && GUEST_MODE.load(Ordering::Acquire) != GUEST_OTHER)
        || g.frame == px
    {
        return;
    }
    g.frame.copy_from_slice(px);
    g.generation = g.generation.wrapping_add(1);
    drop(g);
    h.cv.notify_one();
}

/// Sim LED fractions (41). A LED the firmware is driving (fraction > 0.01) is sent on.
pub fn push_leds(fractions: &[f32]) {
    ensure_thread();
    let mut bits = 0u64;
    for (i, f) in fractions.iter().take(41).enumerate() {
        if *f > 0.01 {
            bits |= 1u64 << i;
        }
    }
    let h = hub();
    let mut g = h.shared.lock().unwrap();
    if g.paused
        || g.port.is_empty()
        || g.abort
        || (!g.is_bridge && GUEST_MODE.load(Ordering::Acquire) != GUEST_OTHER)
        || g.leds == bits
    {
        return;
    }
    g.leds = bits;
    drop(g);
    h.cv.notify_one();
}

/// If nothing is bound, look once for a panel and bind it. A Bridge (`FM-1_902`) is always bound.
/// A non-bridge unit (SHRUB) is only probed via Ception HELLO when a non-SHRUB firmware is active
/// and the user has not explicitly exited Remote mode with HOME+GLO.
pub fn maintain() {
    if bound() || PROBING.swap(true, Ordering::AcqRel) {
        return;
    }
    let allow_hello = GUEST_MODE.load(Ordering::Acquire) == GUEST_OTHER && !USER_DETACHED.load(Ordering::Acquire);
    let h = hub();
    if h.shared.lock().unwrap().paused {
        PROBING.store(false, Ordering::Release);
        return;
    }
    thread::spawn(move || {
        let t = Timing::default();
        if let Ok(Some((port, is_bridge))) = upgrade::find_remote(&t, allow_hello) {
            if !is_bridge && (GUEST_MODE.load(Ordering::Acquire) != GUEST_OTHER || USER_DETACHED.load(Ordering::Acquire)) {
                // Mode changed while `find_remote` was in flight after sending HELLO: release the unit.
                abort_unit(&port);
            } else {
                bind_kind(&port, is_bridge);
            }
        }
        PROBING.store(false, Ordering::Release);
    });
}
