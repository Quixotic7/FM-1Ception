//! The emulated FM-1 on a thread of its own, running a little ahead of the host.
//!
//! The firmware makes its audio in DMA halves, and how long a half takes to emulate varies, so the
//! machine does not run inside the host's audio callback: this thread keeps a ring of its codec-rate
//! frames `lead` frames ahead of what the host has taken, and the host's MIDI reaches it stamped
//! with the frame it belongs to (`lead` frames after the frame the host was playing). The machine
//! takes each event once it has made that many frames, so notes keep their spacing and the delay
//! is a constant the plugin reports to the host as its latency.
//!
//! The ring's rate is the codec's: stock 44.1 kHz by default, or ORBIT-family 48,076.9 Hz
//! (`FRAME_NS_48`, 160 MHz / 13 / 256) when the host selects a 48 kHz firmware. Playing a 48 kHz
//! firmware's samples as 44.1 kHz leaves pitch flat by about 1.5 semitones.

use fm1_core::{Bus, Cpu};
use fm1_soc::{machine, Action, Board, Soc};
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::time::{Duration, Instant};

/// Set while a USB firmware update owns the machine. Every engine thread sleeps instead of
/// running, so the update has the cores and the USB-MIDI port.
static HOLD: AtomicBool = AtomicBool::new(false);

pub(crate) fn hold(on: bool) {
    HOLD.store(on, Ordering::Release);
}

const RAM_BASE: u32 = 0x01c0_0000;
const RAM_SIZE: usize = 1 << 20;
/// Stock firmware output rate (and the ring's default).
pub const RATE: f64 = 44_100.0;
/// One I2S frame at the ORBIT-family 48 kHz clock (160 MHz / 13 / 256), nanoseconds: `fm1-live`'s
/// `FM1_AUDIO_FRAME_NS=20800`.
pub const FRAME_NS_48: u64 = 20_800;
/// Exact ORBIT-family 48 kHz rate: 1e9 / [`FRAME_NS_48`].
pub const RATE_48: f64 = 1_000_000_000.0 / FRAME_NS_48 as f64;

/// Playback rate of the machine's audio ring for a given I2S frame time.
pub fn sample_hz(frame_ns: Option<u64>) -> f64 {
    match frame_ns {
        Some(ns) if ns > 0 => 1_000_000_000.0 / ns as f64,
        _ => RATE,
    }
}
/// Flash sectors, for saving what the firmware wrote (its patches) with the host's project.
const SECTOR: usize = 4096;
/// The host's MIDI reaches the jack's UART 16 times as fast as the jack's 31250 baud: a chord
/// lands in one audio block (128 frames) rather than one note a ms, and a stream of
/// controllers does not hold the notes back. Faster still could overrun the firmware's
/// 256-byte receive ring between the blocks it reads it in.
const MIDI_SPEED: u64 = 16;

/// A MIDI message for the machine, with the frame (of its codec-rate output) it is due at.
#[derive(Clone, Copy, Default)]
pub struct Midi {
    pub frame: u64,
    pub bytes: [u8; 3],
    pub len: u8,
}

/// What the editor and the plugin ask of the machine.
pub enum Cmd {
    /// Boot a package (.fwsc), with flash sectors saved from an earlier run written over it.
    Boot { pkg: Arc<Vec<u8>>, sectors: Vec<(u32, Vec<u8>)> },
    /// Validate and replace a shared setup, including a different save of the same package.
    Load { firmware: crate::Firmware, sectors: Vec<crate::Sector>, reply: mpsc::Sender<Result<(), String>> },
    /// Capture live flash, rather than the host-state copy refreshed every two seconds.
    Snapshot { pkg: Arc<Vec<u8>>, reply: mpsc::Sender<Result<Vec<crate::Sector>, String>> },
    /// The whole machine as it is now (fm1_soc::state), with the flash it was saved against.
    SaveState { reply: mpsc::Sender<Result<(Vec<crate::Sector>, Vec<u8>), String>> },
    /// Boot a package with a saved machine in place of the fresh one: its flash as `Boot`'s, and
    /// a plain boot of them if the state does not fit (the reply says which).
    Restore { pkg: Arc<Vec<u8>>, sectors: Vec<(u32, Vec<u8>)>, state: Arc<Vec<u8>>, reply: mpsc::Sender<Result<(), String>> },
    Key { id: u8, down: bool },
    Enc { enc: u8, clicks: i32 },
    /// FM-1: the velocity (1..127) the next key presses land with
    KeyVel(u8),
    /// FM-1: a held key pressed to the force of velocity `vel` (aftertouch, 1..127)
    Pressure { id: u8, vel: u8 },
    /// SMK-37: an analog input (fm1_soc::smk's ANALOG_*), the next keys' velocity (µs)
    Analog { idx: u8, value: u16 },
    Vel(u32),
    /// The host's block in the machine's frames: the ring's lead is that plus the Lead parameter.
    Block(usize),
    /// Start a WAV of the output, or finish the one being written.
    Record,
    /// A USB-MIDI message for the firmware, on the virtual cable (Shrub's editor protocol).
    EditorMidi(Vec<u8>),
}

/// What the editor shows: the screen, the LEDs and how the machine is doing.
pub struct View {
    pub lcd: Vec<u16>,
    pub leds: [f32; 41],
    /// SMK-37: the pads' colours
    pub pads: [u32; 16],
    pub board: Board,
    pub booted: bool,
    pub halted: bool,
    /// emulated time over the time spent emulating it, over the last second: how much faster
    /// than real time the machine could run (it runs at the host's pace)
    pub speed: f32,
    /// frames the host found missing (the machine fell behind): all, and in the last second
    pub starved: u64,
    pub late: u64,
    /// A cart's own names for the panel's controls (empty: none; see [`Cart::labels`]).
    pub labels: Arc<Vec<Option<String>>>,
}

/// The flash sectors that differ from the package's.
pub(crate) type Sectors = Vec<(u32, Vec<u8>)>;

pub struct Shared {
    pub view: Mutex<View>,
    pub quit: AtomicBool,
    /// USB-MIDI the firmware sent the virtual host (Shrub's editor replies and notifications).
    pub editor_out: Mutex<VecDeque<Vec<u8>>>,
}

pub(crate) struct Machine {
    cpu: Cpu,
    cpu1: Option<Cpu>,
    pub(crate) soc: Soc,
    pending_tick: bool,
    pub(crate) halted: bool,
    /// the flash as booted, to find the sectors the firmware has written since
    flash0: Vec<u8>,
}

impl Machine {
    /// `lcd_timed`: the LCD's transfers take their time, as on an FM-1 (fm1_soc's `Soc::lcd_timed`).
    /// `frame_ns`: `Some(FRAME_NS_48)` for an ORBIT-family 48 kHz firmware; `None` for stock 44.1 kHz.
    pub(crate) fn boot(pkg: &[u8], sectors: &[(u32, Vec<u8>)], mhz: u64, lcd_timed: bool, frame_ns: Option<u64>) -> Result<Self, String> {
        crate::savefile::validate_sectors(&sectors.iter().map(|(at, data)| crate::Sector {
            at: *at, data: Arc::new(data.clone()),
        }).collect::<Vec<_>>())?;
        let st = std::panic::catch_unwind(|| fm1_soc::stock_from_package(pkg, None))
            .map_err(|_| "malformed firmware package".to_owned())??;
        let mut soc = Soc::new(RAM_SIZE, st.xip);
        soc.periph.hz = mhz * 1_000_000;
        soc.periph.skip_idle = true;
        soc.periph.midi_speed = MIDI_SPEED;
        soc.periph.frame_ns = frame_ns;
        soc.lcd_timed = lcd_timed;
        let mut cpu = Cpu::new(st.entry);
        cpu.jit_on = true;
        cpu.user = true; // the SPL hands cpu0 over in user mode (fm1-core's Cpu::user)
        let params = RAM_BASE + 0x7fc00;
        soc.write32(params, params + 0x40);
        cpu.regs[0] = fm1_soc::stock_boot(&mut soc, &st.flash, params, st.board);
        let flash0 = soc.flash.mem.clone();
        restore_flash(&mut soc, sectors);
        Ok(Machine { cpu, cpu1: None, soc, pending_tick: false, halted: false, flash0 })
    }

    /// fm1-live's loop: cpu0's blocks, cpu1 beside once the firmware releases it.
    pub(crate) fn run(&mut self, n: u32) {
        let jit = self.cpu.jit_on;
        let Machine { cpu, cpu1, soc, pending_tick, .. } = self;
        if machine::run_dual(cpu1, soc, n, RAM_SIZE, jit, |soc, k| machine::run_blocks(cpu, soc, k, pending_tick)).is_err() {
            self.halted = true;
        }
    }

    /// The machine as a save-state against a fresh boot of the package with the flash written so
    /// far (which goes with it).
    pub(crate) fn save_state(&self, pkg: &[u8]) -> Result<(Sectors, Vec<u8>), String> {
        if self.halted {
            return Err("the firmware has stopped".into());
        }
        let sectors = self.changed_sectors();
        let fresh = Machine::boot(pkg, &sectors, self.soc.periph.hz / 1_000_000, self.soc.lcd_timed, self.soc.periph.frame_ns)?;
        let state = fm1_soc::state::save(&self.cpu, self.cpu1.as_ref(), &self.soc, self.pending_tick, &fresh.soc)?;
        Ok((sectors, state))
    }

    /// The machine a save-state was taken of, from the package and flash it was saved with.
    pub(crate) fn restore(pkg: &[u8], sectors: &[(u32, Vec<u8>)], state: &[u8], frame_ns: Option<u64>) -> Result<Self, String> {
        let hz = fm1_soc::state::clock_hz(state).ok_or("not a machine state")?;
        let fresh = Machine::boot(pkg, sectors, hz / 1_000_000, fm1_soc::lcd_timed_from_env(), frame_ns)?;
        let mut m = fm1_soc::state::restore(state, fresh.soc)?;
        m.soc.periph.midi_speed = MIDI_SPEED;
        m.soc.periph.frame_ns = frame_ns; // (a save-state does not carry the codec rate)
        Ok(Machine { cpu: m.cpu, cpu1: m.cpu1, soc: m.soc, pending_tick: m.pending_tick, halted: false, flash0: fresh.flash0 })
    }

    fn changed_sectors(&self) -> Sectors {
        let (now, then) = (&self.soc.flash.mem, &self.flash0);
        (0..now.len().min(then.len()) / SECTOR)
            .filter(|s| now[s * SECTOR..(s + 1) * SECTOR] != then[s * SECTOR..(s + 1) * SECTOR])
            .map(|s| ((s * SECTOR) as u32, now[s * SECTOR..(s + 1) * SECTOR].to_vec()))
            .collect()
    }
}

fn restore_flash(soc: &mut Soc, sectors: &[(u32, Vec<u8>)]) {
    for (at, data) in sectors {
        let at = *at as usize;
        soc.flash.mem[at..at + data.len()].copy_from_slice(data);
        let from = at.max(fm1_soc::XIP_FLASH_OFFSET);
        let end = (at + data.len()).min(fm1_soc::XIP_FLASH_OFFSET + soc.xip.len());
        if from < end {
            soc.xip[from - fm1_soc::XIP_FLASH_OFFSET..end - fm1_soc::XIP_FLASH_OFFSET]
                .copy_from_slice(&data[from - at..end - at]);
        }
    }
}

/// A firmware this thread runs that is not an FM-1 package: a native build in a host runtime
/// (FM-1Ception's .rfm1 firmwares, on wasm3). The thread drives it as it drives the machine: the
/// same MIDI timing, ring and view, a device millisecond at a time instead of a slice of cycles.
pub trait Cart: Send {
    /// One device millisecond; the stereo frames that fall due in it go onto `audio`.
    fn step(&mut self, audio: &mut Vec<i16>);
    /// Device milliseconds run since boot.
    fn ms(&self) -> u64;
    /// A panel action or a MIDI byte, as the machine's peripherals take them (Key, Enc, KeyVel,
    /// Pressure, the MASTER pot's Adc channel 4, Midi).
    fn apply(&mut self, a: &Action);
    /// The screen (240 x 240 RGB565, host order) and the LEDs (lit fractions by matrix id, as
    /// the machine's: a fully lit LED about 0.08).
    fn view(&mut self, lcd: &mut [u16], leds: &mut [f32; 41]);
    /// Stopped for good (it stops again straight after being powered on again).
    fn halted(&self) -> bool;
    /// The flash's 4 KB sectors that hold anything (they boot it again, over an erased flash).
    fn sectors(&mut self) -> Sectors;
    /// USB-MIDI from the plug-in's editor cable, and what the firmware sent back.
    fn usb_in(&mut self, msg: &[u8]);
    fn usb_out(&mut self) -> Vec<Vec<u8>>;
    /// The firmware's own names for the panel: 49 slots (0..7 the knobs SELECT ALGO PRESETS
    /// K1..K4 MASTER, 8..21 the buttons FX .. OCT+, 22..37 the white keys, 38..48 the black keys);
    /// `None` the printed name, `Some("")` a control with no job. Empty: it names nothing.
    fn labels(&self) -> Arc<Vec<Option<String>>>;
    /// The rate the thread's ring plays at (the codec rate a slot is set to; `None`: 44.1 kHz).
    fn set_frame_ns(&mut self, _frame_ns: Option<u64>) {}
    /// The cart as it runs, for a save-state (with the sectors `sectors` gave just before); empty
    /// when it keeps none, and a state of it is its flash.
    fn save_state(&mut self) -> Vec<u8> {
        Vec::new()
    }
    /// Back to a save-state `save_state` made, on a cart just booted from the flash saved with it.
    fn restore_state(&mut self, _state: &[u8]) -> Result<(), String> {
        Ok(())
    }
}

/// A cart makes 44.1 kHz audio whatever the codec rate the slot is set to: at another rate its
/// frames are resampled (linearly) to it, so its pitch holds.
struct Paced {
    cart: Box<dyn Cart>,
    /// cart frames per ring frame (1: as made)
    step: f64,
    phase: f64,
    prev: [i16; 2],
    made: Vec<i16>,
}

impl Paced {
    fn new(cart: Box<dyn Cart>, frame_ns: Option<u64>) -> Self {
        let mut p = Paced { cart, step: 1.0, phase: 0.0, prev: [0; 2], made: Vec::new() };
        p.set_frame_ns(frame_ns);
        p
    }
}

impl Cart for Paced {
    fn step(&mut self, audio: &mut Vec<i16>) {
        if self.step == 1.0 {
            return self.cart.step(audio);
        }
        self.made.clear();
        self.cart.step(&mut self.made);
        for f in self.made.chunks_exact(2) {
            while self.phase < 1.0 {
                for ch in 0..2 {
                    let (a, b) = (self.prev[ch] as f64, f[ch] as f64);
                    audio.push((a + (b - a) * self.phase).round() as i16);
                }
                self.phase += self.step;
            }
            self.phase -= 1.0;
            self.prev = [f[0], f[1]];
        }
    }
    fn ms(&self) -> u64 {
        self.cart.ms()
    }
    fn apply(&mut self, a: &Action) {
        self.cart.apply(a)
    }
    fn view(&mut self, lcd: &mut [u16], leds: &mut [f32; 41]) {
        self.cart.view(lcd, leds)
    }
    fn halted(&self) -> bool {
        self.cart.halted()
    }
    fn sectors(&mut self) -> Sectors {
        self.cart.sectors()
    }
    fn usb_in(&mut self, msg: &[u8]) {
        self.cart.usb_in(msg)
    }
    fn usb_out(&mut self) -> Vec<Vec<u8>> {
        self.cart.usb_out()
    }
    fn labels(&self) -> Arc<Vec<Option<String>>> {
        self.cart.labels()
    }
    fn save_state(&mut self) -> Vec<u8> {
        self.cart.save_state()
    }
    fn restore_state(&mut self, state: &[u8]) -> Result<(), String> {
        self.cart.restore_state(state)
    }
    fn set_frame_ns(&mut self, frame_ns: Option<u64>) {
        let step = RATE / sample_hz(frame_ns);
        if step != self.step {
            (self.step, self.phase) = (step, 0.0);
        }
    }
}

/// Makes a cart of a firmware that is not an FM-1 package: `None` if these bytes are not one.
pub type CartLoader = fn(pkg: &[u8], sectors: &[(u32, Vec<u8>)]) -> Option<Result<Box<dyn Cart>, String>>;

static CARTS: std::sync::OnceLock<CartLoader> = std::sync::OnceLock::new();

/// Lets this process's engines run carts (FM-1Ception sets its .rfm1 host once).
pub fn set_cart_loader(loader: CartLoader) {
    let _ = CARTS.set(loader);
}

/// The save-state of a cart that keeps none: it is its flash. (Never empty: an empty state is a
/// firmware that stopped.)
const CART_FLASH_STATE: &[u8] = b"cart: flash only";
/// A cart restored from its flash alone boots: what it does in its first second is run before it
/// is played, as the engine it was saved from had.
const CART_BOOT_MS: u32 = 1000;

fn cart(pkg: &[u8], sectors: &[(u32, Vec<u8>)]) -> Option<Result<Box<dyn Cart>, String>> {
    CARTS.get().and_then(|load| load(pkg, sectors))
}

/// What the thread runs: the emulated FM-1, or a cart.
pub(crate) enum Core {
    Arm(Machine),
    Cart(Box<dyn Cart>),
}

impl Core {
    pub(crate) fn boot(pkg: &[u8], sectors: &[(u32, Vec<u8>)], mhz: u64, lcd_timed: bool, frame_ns: Option<u64>) -> Result<Self, String> {
        match cart(pkg, sectors) {
            Some(c) => c.map(|c| Core::Cart(Box::new(Paced::new(c, frame_ns)))),
            None => Machine::boot(pkg, sectors, mhz, lcd_timed, frame_ns).map(Core::Arm),
        }
    }

    /// A cart boots again from its flash, then goes back to its own save-state if it keeps one.
    /// One whose state is its flash (or a state saved before carts kept any: empty) runs its boot.
    pub(crate) fn restore(pkg: &[u8], sectors: &[(u32, Vec<u8>)], state: &[u8], frame_ns: Option<u64>) -> Result<Self, String> {
        match cart(pkg, sectors) {
            Some(c) => {
                let mut c = Paced::new(c?, frame_ns);
                if state == CART_FLASH_STATE {
                    let mut audio = Vec::new();
                    for _ in 0..CART_BOOT_MS {
                        audio.clear();
                        c.step(&mut audio);
                    }
                } else if !state.is_empty() {
                    c.restore_state(state)?;
                }
                Ok(Core::Cart(Box::new(c)))
            }
            None => Machine::restore(pkg, sectors, state, frame_ns).map(Core::Arm),
        }
    }

    fn arm(&self) -> Option<&Machine> {
        match self {
            Core::Arm(m) => Some(m),
            Core::Cart(_) => None,
        }
    }

    fn board(&self) -> Board {
        match self {
            Core::Arm(m) => m.soc.board,
            Core::Cart(_) => Board::Fm1,
        }
    }

    pub(crate) fn halted(&self) -> bool {
        match self {
            Core::Arm(m) => m.halted,
            Core::Cart(c) => c.halted(),
        }
    }

    pub(crate) fn ms(&self) -> u64 {
        match self {
            Core::Arm(m) => m.soc.periph.ms(),
            Core::Cart(c) => c.ms(),
        }
    }

    pub(crate) fn apply(&mut self, a: &Action) {
        match self {
            Core::Arm(m) => m.soc.periph.apply(a),
            Core::Cart(c) => c.apply(a),
        }
    }

    /// A slice of the firmware's time, and the frames it made.
    pub(crate) fn run(&mut self) -> Vec<i16> {
        match self {
            Core::Arm(m) => {
                m.run(20_000);
                std::mem::take(&mut m.soc.periph.audio)
            }
            Core::Cart(c) => {
                let mut a = Vec::with_capacity(256);
                c.step(&mut a);
                a
            }
        }
    }

    fn changed_sectors(&mut self) -> Sectors {
        match self {
            Core::Arm(m) => m.changed_sectors(),
            Core::Cart(c) => c.sectors(),
        }
    }

    pub(crate) fn save_state(&mut self, pkg: &[u8]) -> Result<(Sectors, Vec<u8>), String> {
        match self {
            Core::Arm(m) => m.save_state(pkg),
            Core::Cart(c) if c.halted() => Err("the firmware has stopped".into()),
            Core::Cart(c) => {
                let sectors = c.sectors();
                let state = c.save_state();
                Ok((sectors, if state.is_empty() { CART_FLASH_STATE.to_vec() } else { state }))
            }
        }
    }

    /// The USB cable plugged in (a cart's is always in).
    pub(crate) fn usb_plug(&mut self) {
        if let Core::Arm(m) = self {
            m.soc.usb_plug();
        }
    }

    /// USB-MIDI to the firmware, and what it sent back since.
    pub(crate) fn usb_send(&mut self, msg: &[u8]) {
        match self {
            Core::Arm(m) => m.soc.usb.midi_send(msg),
            Core::Cart(c) => c.usb_in(msg),
        }
    }

    pub(crate) fn usb_take(&mut self) -> Vec<Vec<u8>> {
        match self {
            Core::Arm(m) => m.soc.usb.midi_take(),
            Core::Cart(c) => c.usb_out(),
        }
    }

    /// A hash of the screen as it is, to tell whether it changed.
    pub(crate) fn screen_hash(&mut self) -> u64 {
        use std::hash::{Hash, Hasher};
        let mut h = std::collections::hash_map::DefaultHasher::new();
        match self {
            Core::Arm(m) => m.soc.lcd.fb.hash(&mut h),
            Core::Cart(c) => {
                let mut lcd = vec![0u16; 240 * 240];
                let mut leds = [0.0; 41];
                c.view(&mut lcd, &mut leds);
                lcd.hash(&mut h);
            }
        }
        h.finish()
    }

    fn view(&mut self, v: &mut View) {
        match self {
            Core::Arm(mm) => {
                v.lcd.copy_from_slice(&mm.soc.lcd.fb);
                v.leds = if mm.soc.board == Board::Smk37 {
                    let mut l = [0.0; 41];
                    l[..fm1_soc::smk::NLED].copy_from_slice(&mm.soc.periph.smk.led_take());
                    l
                } else {
                    mm.soc.periph.led_take()
                };
                v.pads = mm.soc.periph.smk.pads;
                v.halted = mm.halted;
                if !v.labels.is_empty() {
                    v.labels = Arc::default();
                }
            }
            Core::Cart(c) => {
                c.view(&mut v.lcd, &mut v.leds);
                v.pads = [0; 16];
                v.halted = c.halted();
                v.labels = c.labels();
            }
        }
    }
}

struct Snapshot {
    pkg: Arc<Vec<u8>>,
    reply: mpsc::Sender<Result<Vec<crate::Sector>, String>>,
    flash: Vec<u8>,
    started: Instant,
    quiet_since: Instant,
    polled: Instant,
}

fn project_sectors(sectors: &Sectors) -> Vec<crate::Sector> {
    sectors.iter().map(|(at, data)| crate::Sector { at: *at, data: Arc::new(data.clone()) }).collect()
}

fn cancel_snapshots(pending: &mut Vec<Snapshot>) {
    for request in pending.drain(..) {
        let _ = request.reply.send(Err("firmware changed during export; try again".into()));
    }
}

fn snapshots(pending: &mut Vec<Snapshot>, machine: Option<&Machine>, params: &crate::Fm1Params, now: Instant) {
    pending.retain_mut(|request| {
        if now.duration_since(request.started) >= Duration::from_secs(5) {
            let _ = request.reply.send(Err("flash did not finish saving; try exporting again".into()));
            return false;
        }
        let Some(m) = machine else {
            let _ = request.reply.send(Err("no firmware is running".into()));
            return false;
        };
        if now.duration_since(request.polled) < Duration::from_millis(20) { return true; }
        request.polled = now;
        if request.flash != m.soc.flash.mem {
            request.flash.copy_from_slice(&m.soc.flash.mem);
            request.quiet_since = now;
        }
        // A firmware save may span several SPI commands and render batches.
        if m.soc.flash.busy() || now.duration_since(request.quiet_since) < Duration::from_millis(250) { return true; }
        let sectors = project_sectors(&m.changed_sectors());
        let fw = params.firmware.lock().unwrap();
        if *fw.pkg == *request.pkg { *params.flash.lock().unwrap() = sectors.clone(); }
        let _ = request.reply.send(Ok(sectors));
        false
    });
}

fn drain_editor_usb(shared: &Shared, core: &mut Core) {
    let taken = match core {
        Core::Arm(m) => m.soc.usb.midi_take(),
        Core::Cart(c) => c.usb_out(),
    };
    if taken.is_empty() {
        return;
    }
    if let Ok(mut q) = shared.editor_out.lock() {
        for msg in taken {
            if q.len() == 64 {
                q.pop_front();
            }
            q.push_back(msg);
        }
    }
}

/// The thread: commands in, MIDI in (stamped), frames out.
pub fn run(
    shared: Arc<Shared>,
    params: Arc<crate::Fm1Params>,
    cmds: mpsc::Receiver<Cmd>,
    mut midi_in: rtrb::Consumer<Midi>,
    mut out: rtrb::Producer<[f32; 2]>,
) {
    let mut m: Option<Core> = None;
    // the instant LCD unless the host's environment asks for the timed one (FM1_LCD_TIMED)
    let lcd_timed = fm1_soc::lcd_timed_from_env();
    let mut block = 1024usize;
    let mut made: u64 = 0; // frames pushed since boot
    let mut due: VecDeque<Midi> = VecDeque::new();
    let mut pot = u16::MAX;
    // the sectors last put in the project's state
    let mut saved: Sectors = Vec::new();
    let mut last_view = Instant::now();
    // when the host last took frames, and the free run's start (wall time, emulated ms)
    let mut last_take = Instant::now();
    let mut free: Option<(Instant, u64)> = None;
    let mut last_flash = Instant::now();
    let mut active_pkg: Option<Arc<Vec<u8>>> = None;
    let mut pending = Vec::new();
    let (mut speed_t, mut speed_ms, mut busy, mut starved0) = (Instant::now(), 0u64, Duration::ZERO, 0u64);
    let mut rec: Option<crate::wav::Wav> = None;
    // Shrub's editor protocol rides a virtual USB host. Plugged only after an EditorMidi, cleared
    // on boot (the new machine has no cable until the next message).
    let mut editor_plugged = false;
    while !shared.quit.load(Ordering::Relaxed) {
        if editor_plugged {
            if let Some(mm) = m.as_mut() {
                drain_editor_usb(&shared, mm);
            }
        }
        while let Ok(c) = cmds.try_recv() {
            let (c, prepared, loaded) = match c {
                Cmd::Load { firmware, sectors, reply } => {
                    let sectors: Sectors = sectors.iter().map(|s| (s.at, s.data.to_vec())).collect();
                    match Core::boot(&firmware.pkg, &sectors, params.clock.value().mhz(), lcd_timed, params.audio.value().frame_ns()) {
                        Ok(next) => (Cmd::Boot { pkg: firmware.pkg.clone(), sectors }, Some(next), Some((firmware, reply))),
                        Err(error) => { let _ = reply.send(Err(error)); continue; }
                    }
                }
                Cmd::Restore { pkg, sectors, state, reply } => {
                    let restored = Core::restore(&pkg, &sectors, &state, params.audio.value().frame_ns());
                    let _ = reply.send(restored.as_ref().map(|_| ()).map_err(Clone::clone));
                    (Cmd::Boot { pkg, sectors }, restored.ok(), None)
                }
                other => (other, None, None),
            };
            match c {
                Cmd::Boot { pkg, sectors } => {
                    cancel_snapshots(&mut pending);
                    m = prepared.or_else(|| Core::boot(&pkg, &sectors, params.clock.value().mhz(), lcd_timed, params.audio.value().frame_ns()).ok());
                    active_pkg = m.as_ref().map(|_| pkg);
                    pot = u16::MAX;
                    let mut v = shared.view.lock().unwrap();
                    v.booted = m.is_some();
                    v.halted = false;
                    v.speed = 0.0;
                    // (frames missed before a machine runs do not count)
                    starved0 = v.starved;
                    speed_t = Instant::now();
                    speed_ms = 0;
                    busy = Duration::ZERO;
                    v.board = m.as_ref().map_or(Board::Fm1, Core::board);
                    saved = sectors;
                    due.clear();
                    editor_plugged = false;
                    if let Ok(mut q) = shared.editor_out.lock() {
                        q.clear();
                    }
                    if let Some((firmware, reply)) = loaded {
                        *params.firmware.lock().unwrap() = firmware;
                        *params.flash.lock().unwrap() = project_sectors(&saved);
                        let _ = reply.send(Ok(()));
                    }
                    // (the frame count goes on: the host's stamps are against it)
                }
                Cmd::Snapshot { pkg, reply } => {
                    if active_pkg.as_ref().is_some_and(|active| **active == *pkg) {
                        match &mut m {
                            Some(Core::Arm(machine)) => {
                                let now = Instant::now();
                                pending.push(Snapshot { pkg, reply, flash: machine.soc.flash.mem.clone(),
                                    started: now, quiet_since: now, polled: now });
                            }
                            // (a cart's flash is a plain image, settled between its calls)
                            Some(Core::Cart(c)) => {
                                let sectors = project_sectors(&c.sectors());
                                *params.flash.lock().unwrap() = sectors.clone();
                                let _ = reply.send(Ok(sectors));
                            }
                            None => {}
                        }
                    } else { let _ = reply.send(Err("firmware changed before export; try again".into())); }
                }
                Cmd::SaveState { reply } => {
                    let saved_now = match (&mut m, &active_pkg) {
                        (Some(machine), Some(pkg)) => machine.save_state(pkg),
                        _ => Err("no firmware is running".into()),
                    };
                    if let Ok((sectors, _)) = &saved_now {
                        // (the project's flash goes with the state: they belong to one moment)
                        *params.flash.lock().unwrap() = project_sectors(sectors);
                        saved = sectors.clone();
                    }
                    let _ = reply.send(saved_now.map(|(sectors, state)| (project_sectors(&sectors), state)));
                }
                Cmd::Load { .. } | Cmd::Restore { .. } => unreachable!(), // normalized above
                Cmd::Key { id, down } => apply(&mut m, Action::Key { id, down }),
                Cmd::Enc { enc, clicks } => apply(&mut m, Action::Enc { enc, clicks }),
                Cmd::KeyVel(vel) => apply(&mut m, Action::KeyVel { vel }),
                Cmd::Pressure { id, vel } => apply(&mut m, Action::Pressure { id, vel }),
                Cmd::Analog { idx, value } => apply(&mut m, Action::Adc { ch: idx, value: value.min(1023) }),
                Cmd::Vel(us) => {
                    if let Some(Core::Arm(m)) = m.as_mut() {
                        m.soc.periph.smk_vel_us = us;
                    }
                }
                Cmd::Block(b) => block = b,
                Cmd::Record => record(&mut rec, &params),
                Cmd::EditorMidi(msg) => match m.as_mut() {
                    Some(Core::Arm(mm)) => {
                        if !editor_plugged {
                            mm.soc.usb_plug();
                            editor_plugged = true;
                        }
                        if !msg.is_empty() {
                            mm.soc.usb.midi_send(&msg);
                        }
                    }
                    Some(Core::Cart(c)) => {
                        editor_plugged = true;
                        c.usb_in(&msg);
                    }
                    None => {}
                },
            }
        }
        if HOLD.load(Ordering::Acquire) {
            // stay caught up with the host: a long pause must not look like "nobody is listening"
            // and drop into the free-running path, which would keep emulating anyway
            last_take = Instant::now();
            free = None;
            std::thread::sleep(Duration::from_millis(20));
            continue;
        }
        // the ring's lead: the host's block and the Lead parameter, as the window sets it
        let lead = block + params.lead.value().frames();
        let frame_ns = params.audio.value().frame_ns();
        // a new clock: the machine's timers count its cycles, so boot it again on the new one,
        // with what the firmware wrote to its flash. A new codec rate only moves frame_ns: the
        // samples stay the same kind of frames, and the host's resample ratio follows.
        let mhz = params.clock.value().mhz();
        if let (Some(Core::Arm(mm)), Some(pkg)) = (m.as_ref(), active_pkg.as_ref()) {
            if mm.soc.periph.hz != mhz * 1_000_000 && pending.is_empty() {
                let sectors = mm.changed_sectors();
                if let Ok(next) = Machine::boot(pkg, &sectors, mhz, lcd_timed, frame_ns) {
                    m = Some(Core::Arm(next));
                    pot = u16::MAX;
                    due.clear();
                    let mut v = shared.view.lock().unwrap();
                    (v.halted, v.speed) = (false, 0.0);
                    starved0 = v.starved;
                    (speed_t, speed_ms, busy) = (Instant::now(), 0, Duration::ZERO);
                }
            }
        }
        match m.as_mut() {
            Some(Core::Arm(mm)) if mm.soc.periph.frame_ns != frame_ns => mm.soc.periph.frame_ns = frame_ns,
            Some(Core::Cart(c)) => c.set_frame_ns(frame_ns),
            _ => {}
        }
        snapshots(&mut pending, m.as_ref().and_then(Core::arm), &params, Instant::now());
        // the MASTER pot, a host parameter
        let p = (params.master.value() * 1023.0).round().clamp(0.0, 1023.0) as u16;
        if p != pot && m.as_ref().is_some_and(|m| m.board() == Board::Fm1) {
            pot = p;
            apply(&mut m, Action::Adc { ch: 4, value: p });
        }
        while let Ok(e) = midi_in.pop() {
            due.push_back(e);
        }
        let Some(mm) = m.as_mut().filter(|m| !m.halted()) else {
            // nothing to run: silence, so the host's clock and ours stay together
            while out.slots() > 0 && rtrb_fill(&out) < lead {
                let _ = out.push([0.0, 0.0]);
                made += 1;
            }
            due.retain(|e| e.frame > made);
            std::thread::sleep(Duration::from_millis(2));
            continue;
        };
        let fill = rtrb_fill(&out);
        if fill < lead {
            last_take = Instant::now();
            free = None;
        }
        if fill >= lead && last_take.elapsed() >= Duration::from_millis(50) {
            // The host takes no audio (a host that only shows the window, a track not playing):
            // the machine runs on in real time, as the device would, its audio dropped and not
            // counted, so the host's stamps still line up when it takes frames again.
            let (t0, ms0) = *free.get_or_insert((Instant::now(), mm.ms()));
            if mm.ms() - ms0 < t0.elapsed().as_millis() as u64 {
                let t1 = Instant::now();
                mm.run();
                busy += t1.elapsed();
            } else {
                std::thread::sleep(Duration::from_millis(1));
            }
        } else if fill >= lead {
            std::thread::sleep(Duration::from_micros(500));
        } else {
            while due.front().is_some_and(|e| e.frame <= made) {
                let e = due.pop_front().unwrap();
                for &b in &e.bytes[..e.len as usize] {
                    mm.apply(&Action::Midi { b });
                }
            }
            let t0 = Instant::now();
            let a = mm.run();
            busy += t0.elapsed();
            if let Some(w) = rec.as_mut() {
                w.write(&a);
                // a failed write or the size limit: the take ends here, and the window says why
                if w.error.is_some() {
                    record(&mut rec, &params);
                }
            }
            for f in a.chunks_exact(2) {
                // (a full ring drops the frame: the host has stopped taking them)
                if out.push([f[0] as f32 / 32768.0, f[1] as f32 / 32768.0]).is_ok() {
                    made += 1;
                }
            }
        }
        if last_view.elapsed() >= Duration::from_millis(30) {
            last_view = Instant::now();
            params.rec.lock().unwrap().file = rec.as_ref().map(|w| (w.path.clone(), w.frames));
            let mut v = shared.view.lock().unwrap();
            mm.view(&mut v);
            if speed_t.elapsed() >= Duration::from_secs(1) {
                let ms = mm.ms();
                // (the first second is the boot's: it runs flat out to fill the ring)
                if speed_ms > 0 && busy > Duration::ZERO {
                    v.speed = ms.saturating_sub(speed_ms) as f32 / busy.as_secs_f32() / 1000.0;
                    v.late = v.starved - starved0;
                }
                starved0 = v.starved;
                (speed_t, speed_ms, busy) = (Instant::now(), ms.max(1), Duration::ZERO);
            }
        }
        if last_flash.elapsed() >= Duration::from_secs(2) {
            last_flash = Instant::now();
            let now = mm.changed_sectors();
            if now != saved {
                *params.flash.lock().unwrap() =
                    now.iter().map(|(at, d)| crate::Sector { at: *at, data: Arc::new(d.clone()) }).collect();
                saved = now;
            }
        }
    }
    // the plugin closed while recording: the file keeps what was played, with its length
    if let Some(w) = rec.take() {
        let _ = w.finish();
    }
}

/// Start a WAV of the output (in the Music folder's fm1-emu, named after the firmware), or
/// finish the one being written; what happened goes to the window.
fn record(rec: &mut Option<crate::wav::Wav>, params: &crate::Fm1Params) {
    let msg = match rec.take() {
        Some(w) => match w.finish() {
            Ok(p) => format!("Recorded {}", p.display()),
            Err(e) => format!("Recording: {e}"),
        },
        None => {
            let name = params.firmware.lock().unwrap().name.clone();
            let rate = params.audio.value().sample_hz().round() as u32;
            match crate::wav::Wav::create_at(if name.is_empty() { "fm1" } else { &name }, rate) {
                Ok(w) => {
                    let m = format!("Recording to {}", w.path.display());
                    *rec = Some(w);
                    m
                }
                Err(e) => format!("Recording: {e}"),
            }
        }
    };
    let mut r = params.rec.lock().unwrap();
    r.file = rec.as_ref().map(|w| (w.path.clone(), w.frames));
    r.msg = Some(msg);
}

fn apply(m: &mut Option<Core>, a: Action) {
    if let Some(m) = m.as_mut() {
        m.apply(&a);
    }
}

/// Frames waiting in the ring.
fn rtrb_fill(p: &rtrb::Producer<[f32; 2]>) -> usize {
    p.buffer().capacity() - p.slots()
}

#[cfg(test)]
mod portable_tests {
    use super::*;

    #[test]
    fn felucca_48k_is_about_one_and_a_half_semitones_above_stock() {
        // Playing 48,076.9 Hz samples as 44.1 kHz leaves pitch flat by this many semitones.
        let cents = 1200.0 * (RATE_48 / RATE).log2();
        assert!((cents - 149.4).abs() < 0.2, "got {cents} cents");
        assert_eq!(sample_hz(Some(FRAME_NS_48)), RATE_48);
        assert_eq!(sample_hz(None), RATE);
    }

    fn machine() -> Machine {
        let soc = Soc::new(RAM_SIZE, vec![0x55; 0x80000]);
        let flash0 = soc.flash.mem.clone();
        Machine { cpu: Cpu::new(0x02000120), cpu1: None, soc, pending_tick: false, halted: false, flash0 }
    }
    #[test]
    fn restored_sectors_update_the_entire_xip_sector() {
        let mut m = machine();
        let mut sector = vec![0xff; 4096]; sector[0] = 0x12;
        restore_flash(&mut m.soc, &[(0x74000, sector)]);
        assert_eq!(m.soc.read32(0x02070000), 0xffffff12);
        assert_eq!(m.soc.read32(0x02070010), 0xffffffff);
        assert_eq!(m.changed_sectors()[0].0, 0x74000);
    }
    #[test]
    fn snapshot_captures_live_spi_writes_and_waits_for_idle() {
        let mut m = machine();
        let pkg = Arc::new(vec![42; 960]);
        let params = crate::Fm1Params::default();
        *params.firmware.lock().unwrap() = crate::Firmware { name: "live".into(), pkg: pkg.clone() };
        let (tx, rx) = mpsc::channel();
        let start = Instant::now();
        let mut pending = vec![Snapshot { pkg, reply: tx, flash: m.soc.flash.mem.clone(),
            started: start, quiet_since: start, polled: start }];
        for cmd in [&[0x06][..], &[0x02, 0x0f, 0x90, 0x00, 0x12]] {
            m.soc.write32(0x500c0, 0);
            for &byte in cmd { m.soc.write32(0x11c08, byte as u32); }
            m.soc.write32(0x500c0, 1);
        }
        assert!(params.flash.lock().unwrap().is_empty(), "the periodic project-state copy is still old");
        snapshots(&mut pending, Some(&m), &params, start + Duration::from_millis(300));
        assert!(rx.try_recv().is_err());
        m.soc.write32(0x500c0, 0); // a subsequent SPI command is still selected
        snapshots(&mut pending, Some(&m), &params, start + Duration::from_millis(600));
        assert!(rx.try_recv().is_err());
        m.soc.write32(0x500c0, 1);
        snapshots(&mut pending, Some(&m), &params, start + Duration::from_millis(650));
        let sectors = rx.try_recv().unwrap().unwrap();
        assert_eq!(sectors[0].at, 0xf9000);
        assert_eq!(sectors[0].data[0], 0x12);
        assert_eq!(params.flash.lock().unwrap()[0].data[0], 0x12);
        assert!(pending.is_empty());
    }
    /// A machine saved mid-session and restored runs on as the one it was saved from: the same
    /// audio, sample for sample, and the same state, for as long as they run. (Emulation is
    /// deterministic, compiled or not: a part of the machine a state left out would show here.)
    /// FM1C_TEST_FIRMWARE=path/to.fwsc cargo test --release restored -- --nocapture
    #[test]
    fn a_restored_machine_runs_on_as_the_one_saved() {
        let Some(path) = std::env::var_os("FM1C_TEST_FIRMWARE") else { return eprintln!("(set FM1C_TEST_FIRMWARE)") };
        let pkg = std::fs::read(path).unwrap();
        fn play(m: &mut Machine, to_ms: u64, audio: &mut Vec<i16>) {
            while m.soc.periph.ms() < to_ms {
                m.run(20_000);
                audio.append(&mut m.soc.periph.audio);
            }
        }
        let midi = |m: &mut Machine, bytes: &[u8]| bytes.iter().for_each(|&b| m.soc.periph.apply(&Action::Midi { b }));

        // a session: another preset, knobs turned, a chord still sounding when it is saved
        let (mut a, mut heard) = (Machine::boot(&pkg, &[], 240, fm1_soc::lcd_timed_from_env(), None).unwrap(), Vec::new());
        play(&mut a, 3000, &mut heard);
        a.soc.periph.apply(&Action::Enc { enc: 6, clicks: 2 });
        a.soc.periph.apply(&Action::Enc { enc: 2, clicks: -9 });
        play(&mut a, 3500, &mut heard);
        midi(&mut a, &[0x90, 60, 110, 0x90, 64, 100]);
        play(&mut a, 4200, &mut heard);
        let t = std::time::Instant::now();
        let (sectors, state) = a.save_state(&pkg).unwrap();
        let saved_in = t.elapsed();
        let t = std::time::Instant::now();
        let mut b = Machine::restore(&pkg, &sectors, &state, None).unwrap();
        eprintln!("state {} bytes, saved in {saved_in:?}, restored in {:?}", state.len(), t.elapsed());
        assert_eq!(b.save_state(&pkg).unwrap().1, state, "it saves as the same state again");

        let (mut ha, mut hb) = (Vec::new(), Vec::new());
        play(&mut a, 5000, &mut ha);
        play(&mut b, 5000, &mut hb);
        midi(&mut a, &[0x80, 60, 0, 0x80, 64, 0]);
        midi(&mut b, &[0x80, 60, 0, 0x80, 64, 0]);
        play(&mut a, 7000, &mut ha);
        play(&mut b, 7000, &mut hb);
        assert!(ha.iter().any(|&s| s != 0), "the chord sounds on");
        assert!(ha == hb, "the same audio ({} samples, first difference at {:?})", ha.len(),
                ha.iter().zip(&hb).position(|(x, y)| x != y));
        assert!(a.save_state(&pkg).unwrap().1 == b.save_state(&pkg).unwrap().1, "the same machine");
        assert!(Machine::restore(&pkg, &[(0xff000, vec![0; 4096])], &state, None).is_err(), "not against other flash");
    }

    #[test]
    fn an_unfinished_flash_command_times_out_without_exporting() {
        let m = machine();
        let params = crate::Fm1Params::default();
        let (tx, rx) = mpsc::channel();
        let start = Instant::now();
        let mut pending = vec![Snapshot { pkg: Arc::new(vec![]), reply: tx,
            flash: m.soc.flash.mem.clone(), started: start, quiet_since: start, polled: start }];
        snapshots(&mut pending, Some(&m), &params, start + Duration::from_secs(6));
        assert!(rx.try_recv().unwrap().is_err());
        assert!(pending.is_empty());
    }
}
