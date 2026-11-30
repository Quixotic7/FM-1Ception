//! USB-MIDI mirror session: Big Screen hellos + screen reader, on one port pair.

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use midir::{MidiInput, MidiOutput, MidiOutputConnection};

use crate::bigscreen::{FrameBuffer, PresetName};
use crate::screen_reader::{self, DeviceToHost};

fn is_row_fragment(msg: &[u8]) -> bool {
    msg.len() >= 10 && msg[0] == 0xf0 && msg[1..5] == [0x7d, b'F', b'S', 1]
}

static MIRROR_ON: AtomicBool = AtomicBool::new(false);

pub struct MirrorCallbacks {
    pub on_pixels: Option<Box<dyn Fn(&[u16]) + Send>>,
    pub on_caption: Option<Box<dyn Fn(&str) + Send>>,
    pub on_preset: Option<Box<dyn Fn(&str) + Send>>,
}

struct Session {
    out: MidiOutputConnection,
    fb: FrameBuffer,
    cb: MirrorCallbacks,
    last_big: Instant,
    last_sr: Instant,
    restart_next: bool,
}

impl Session {
    fn tick_hello(&mut self, now: Instant) {
        if now.duration_since(self.last_big) >= Duration::from_millis(900) {
            let frame = if self.restart_next {
                self.restart_next = false;
                crate::bigscreen::FrameBuffer::hello_frame(true)
            } else {
                crate::bigscreen::FrameBuffer::hello_frame(false)
            };
            let _ = self.out.send(&frame);
            self.last_big = now;
        }
        if now.duration_since(self.last_sr) >= Duration::from_millis(1900) {
            let _ = self.out.send(&screen_reader::hello_frame());
            self.last_sr = now;
        }
    }

    fn on_sysex(&mut self, msg: &[u8]) {
        let row = is_row_fragment(msg);
        match self.fb.apply_sysex(msg) {
            Some(PresetName(t)) => {
                if let Some(ref f) = self.cb.on_preset {
                    f(&t);
                }
            }
            None if row => {
                if let Some(ref f) = self.cb.on_pixels {
                    f(&self.fb.pixels);
                }
            }
            None => {}
        }
        if let Some(ev) = screen_reader::parse_device(msg) {
            match ev {
                DeviceToHost::Say { text, .. } => {
                    if let Some(ref f) = self.cb.on_caption {
                        f(&text);
                    }
                }
                DeviceToHost::HelloAnswer { name, .. } => {
                    if let Some(ref f) = self.cb.on_caption {
                        f(&name);
                    }
                }
            }
        }
    }
}

pub fn mirror_running() -> bool {
    MIRROR_ON.load(Ordering::Acquire)
}

pub fn mirror_start(
    out_name: &str,
    in_name: &str,
    cb: MirrorCallbacks,
) -> Result<(), String> {
    if MIRROR_ON.swap(true, Ordering::AcqRel) {
        return Err("mirror already running".into());
    }
    let clear_on_err = || MIRROR_ON.store(false, Ordering::Release);
    let mut midi_in = MidiInput::new("fm1-mirror-in").map_err(|e| {
        clear_on_err();
        e.to_string()
    })?;
    let midi_out = MidiOutput::new("fm1-mirror-out").map_err(|e| {
        clear_on_err();
        e.to_string()
    })?;
    let in_port = midi_in
        .ports()
        .into_iter()
        .find(|p| midi_in.port_name(p).ok().as_deref() == Some(in_name))
        .ok_or_else(|| {
            clear_on_err();
            format!("input not found: {in_name}")
        })?;
    let out_port = midi_out
        .ports()
        .into_iter()
        .find(|p| midi_out.port_name(p).ok().as_deref() == Some(out_name))
        .ok_or_else(|| {
            clear_on_err();
            format!("output not found: {out_name}")
        })?;
    let out = midi_out.connect(&out_port, "fm1-mirror").map_err(|e| {
        clear_on_err();
        e.to_string()
    })?;
    let state: Arc<Mutex<Option<Session>>> = Arc::new(Mutex::new(Some(Session {
        out,
        fb: FrameBuffer::new(),
        cb,
        last_big: Instant::now() - Duration::from_secs(1),
        last_sr: Instant::now() - Duration::from_secs(1),
        restart_next: true,
    })));
    let state_cb = state.clone();
    let conn = midi_in
        .connect(
            &in_port,
            "fm1-mirror",
            move |_stamp, msg, _| {
                if !msg.is_empty() && msg[0] == 0xf0 {
                    if let Ok(mut g) = state_cb.lock() {
                        if let Some(s) = g.as_mut() {
                            s.on_sysex(msg);
                        }
                    }
                }
            },
            (),
        )
        .map_err(|e| {
            clear_on_err();
            e.to_string()
        })?;
    let state_loop = state.clone();
    thread::spawn(move || {
        while MIRROR_ON.load(Ordering::Relaxed) {
            if let Ok(mut g) = state_loop.lock() {
                if let Some(s) = g.as_mut() {
                    s.tick_hello(Instant::now());
                }
            }
            thread::sleep(Duration::from_millis(50));
        }
        drop(conn);
        if let Ok(mut g) = state_loop.lock() {
            if let Some(mut s) = g.take() {
                let _ = s.out.send(&screen_reader::bye_frame());
            }
        }
    });
    Ok(())
}

pub fn mirror_stop() {
    MIRROR_ON.store(false, Ordering::Release);
}