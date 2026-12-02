//! Capture WT: one note of the running firmware, as a wavetable.
//!
//! Three notes an octave apart are played and each sustain is read with YIN. The note whose
//! detected cycle is the fundamental (not the octave above or below it) is held, and the left
//! channel is sliced into cycles. Each cycle is resampled to 2048 samples, and 256 of those
//! frames, spread over the note, are the table. The engine itself is not touched: the render is
//! a copy of its machine, as AutoSample's is.

use crate::autosample::Sectors;
use crate::engine::Machine;
use fm1_soc::Action;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::sync::Arc;

pub const CYCLE: usize = 2048;
pub const FRAMES: usize = 256;
const YIN_W: usize = 4096;
/// MIDI notes an octave apart (C1, C2, C3; C3 = 60).
const PROBE_NOTES: [u8; 3] = [36, 48, 60];
const VELOCITY: u8 = 100;

/// What one probe heard.
#[derive(Clone, Copy, Debug)]
pub struct Hearing {
    pub note: u8,
    /// YIN's period, in samples.
    pub period: f64,
    /// 1 − d′ at that period.
    pub confidence: f32,
    /// The note's period at this rate: rate / its frequency.
    pub expected: f64,
    /// d′ near twice the period (1: not measured). Low means that longer cycle is real.
    pub dprime_double: f32,
    /// d′ near half the period (1: not measured).
    pub dprime_half: f32,
}

/// The note to capture, and the cycle to slice it with.
#[derive(Clone, Copy, Debug)]
pub struct Choice {
    pub note: u8,
    pub anchor: f64,
    pub confidence: f32,
    /// 0: YIN's period was the fundamental. +1: it had locked an octave high and the anchor is
    /// twice that. −1: an octave low, and the anchor is half.
    pub octave: i8,
}

pub fn midi_hz(note: u8) -> f64 {
    440.0 * 2.0f64.powf((note as f64 - 69.0) / 12.0)
}

/// YIN (de Cheveigné & Kawahara): the period in samples, its confidence, and d′ at about twice
/// and half that period. `tau_lo`/`tau_hi` bound the search. None when the window is too short
/// to say.
pub fn yin(samples: &[f32], tau_lo: usize, tau_hi: usize) -> Option<(f64, f32, f32, f32)> {
    let w = samples.len().min(YIN_W);
    let half = w / 2;
    if half < 8 {
        return None;
    }
    let lo = tau_lo.max(2).min(half - 2);
    let hi = tau_hi.max(lo + 1).min(half - 1);

    // The cumulative mean needs every lag up to the highest one we read, including the octave
    // check past the search.
    let top = (hi * 2).min(half - 1);
    let mut d = vec![0.0f64; top + 1];
    for tau in 1..=top {
        let mut sum = 0.0f64;
        let n = half;
        for i in 0..n {
            let diff = samples[i] as f64 - samples[i + tau] as f64;
            sum += diff * diff;
        }
        d[tau] = sum;
    }
    let mut dprime = vec![1.0f64; top + 1];
    let mut running = 0.0f64;
    for tau in 1..=top {
        running += d[tau];
        if running > 0.0 {
            dprime[tau] = d[tau] * tau as f64 / running;
        }
    }

    const THRESHOLD: f64 = 0.15;
    let mut tau = lo;
    while tau < hi && dprime[tau] > THRESHOLD {
        tau += 1;
    }
    if tau >= hi {
        let mut best = lo;
        for t in lo..hi {
            if dprime[t] < dprime[best] {
                best = t;
            }
        }
        tau = best;
    } else {
        while tau + 1 < hi && dprime[tau + 1] < dprime[tau] {
            tau += 1;
        }
    }

    let period = if tau > lo && tau + 1 < hi {
        let (s0, s1, s2) = (dprime[tau - 1], dprime[tau], dprime[tau + 1]);
        let denom = 2.0 * (2.0 * s1 - s2 - s0);
        let delta = if denom.abs() < 1e-12 { 0.0 } else { (s0 - s2) / denom };
        tau as f64 + delta.clamp(-1.0, 1.0)
    } else {
        tau as f64
    };
    let at = |x: f64| -> f32 {
        let i = x.round() as usize;
        if i >= 2 && i <= top { dprime[i] as f32 } else { 1.0 }
    };
    let confidence = (1.0 - dprime[tau]).clamp(0.0, 1.0) as f32;
    Some((period, confidence, at(period * 2.0), at(period * 0.5)))
}

/// Which probe to capture, and at what period.
///
/// A hearing agrees with its note when YIN's period is within a few semitones of the note's own.
/// An octave off is believed when the other octave is also a real cycle (its d′ is low): YIN
/// often locks to a strong harmonic, and the longer cycle is the fundamental. The lowest agreeing
/// note wins, since a longer cycle keeps more of the sound in the 2048 samples.
pub fn choose_octave(hearings: &[Hearing]) -> Option<Choice> {
    #[derive(Clone, Copy)]
    struct Rated<'a> {
        h: &'a Hearing,
        class: i8,
    }
    let rated: Vec<Rated> = hearings
        .iter()
        .filter(|h| h.confidence >= 0.45 && h.period > 16.0 && h.expected > 16.0)
        .map(|h| {
            let semi = 12.0 * (h.expected / h.period).log2();
            let class = if semi.abs() < 3.5 {
                0
            } else if (semi - 12.0).abs() < 3.5 && h.dprime_double < 0.35 {
                1
            } else if (semi + 12.0).abs() < 3.5 && h.dprime_half < 0.35 {
                -1
            } else {
                2
            };
            Rated { h, class }
        })
        .collect();
    if rated.is_empty() {
        return None;
    }
    let class = [0i8, 1, -1, 2].into_iter().find(|&c| rated.iter().any(|r| r.class == c)).unwrap();
    let group: Vec<&Hearing> = rated.iter().filter(|r| r.class == class).map(|r| r.h).collect();
    let best = group.iter().map(|h| h.confidence).fold(0.0f32, f32::max);
    let pick = group.iter().copied().filter(|h| h.confidence >= best - 0.08).min_by_key(|h| h.note)?;
    // Class 2 is "no clean octave": keep YIN's period. The others move it by that many octaves.
    let octave = if class == 2 { 0 } else { class };
    Some(Choice { note: pick.note, anchor: pick.period * 2.0f64.powi(octave as i32), confidence: pick.confidence, octave })
}

fn hermite(src: &[f32], pos: f64) -> f32 {
    let n = src.len();
    if n < 2 {
        return 0.0;
    }
    let pos = pos.clamp(0.0, (n - 2) as f64);
    let i = pos as usize;
    let t = (pos - i as f64) as f32;
    let at = |k: usize| src[k.min(n - 1)];
    let (y0, y1, y2, y3) = (at(i.saturating_sub(1)), at(i), at(i + 1), at(i + 2));
    let c0 = y1;
    let c1 = 0.5 * (y2 - y0);
    let c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
    let c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
    ((c3 * t + c2) * t + c1) * t + c0
}

/// One cycle, starting near `start`, resampled to [`CYCLE`] samples, its ends joined and its
/// average removed.
fn one_cycle(src: &[f32], start: f64, period: f64) -> [f32; CYCLE] {
    let mut frame = [0.0f32; CYCLE];
    let step = period / CYCLE as f64;
    for i in 0..CYCLE {
        frame[i] = hermite(src, start + i as f64 * step);
    }
    let delta = frame[0] - frame[CYCLE - 1];
    if delta.abs() > 1e-8 {
        let inv = 1.0 / (CYCLE - 1) as f32;
        for i in 0..CYCLE {
            frame[i] -= delta * (CYCLE - 1 - i) as f32 * inv;
        }
    }
    let mean = frame.iter().sum::<f32>() / CYCLE as f32;
    if mean.abs() > 1e-8 {
        for s in &mut frame {
            *s -= mean;
        }
    }
    frame
}

fn rising_cross(src: &[f32], pos: f64, radius: usize) -> f64 {
    let i = pos.round() as isize;
    let lo = (i - radius as isize).max(0) as usize;
    let hi = ((i + radius as isize) as usize).min(src.len().saturating_sub(2));
    let mut best = pos;
    let mut best_d = f64::MAX;
    for k in lo..=hi {
        if src[k] <= 0.0 && src[k + 1] > 0.0 {
            let span = src[k + 1] - src[k];
            let frac = if span != 0.0 { (-src[k] / span) as f64 } else { 0.0 };
            let cross = k as f64 + frac;
            let d = (cross - pos).abs();
            if d < best_d {
                best_d = d;
                best = cross;
            }
        }
    }
    best
}

/// 256 frames spread over the cycles of `samples`, each one `anchor` samples long. None when
/// there is no pitch to follow.
pub fn slice(samples: &[f32], anchor: f64) -> Option<Vec<f32>> {
    if !(anchor > 16.0) || samples.len() < YIN_W {
        return None;
    }
    let step = anchor.round().max(1.0) as usize;
    let mut cursor = 0usize;
    let mut prev = 0.0f64;
    let mut found = false;
    let chunks = samples.len() / step;
    for c in 0..chunks.saturating_sub(1) {
        let rms = |k: usize| {
            let s = &samples[k * step..(k + 1) * step];
            (s.iter().map(|x| (x * x) as f64).sum::<f64>() / step as f64).sqrt()
        };
        let r = rms(c);
        if c > 0 && prev > 1e-4 {
            let ratio = r / prev;
            if (0.85..1.15).contains(&ratio) {
                cursor = c * step;
                found = true;
                break;
            }
        }
        prev = r;
    }
    if !found {
        cursor = samples.iter().position(|s| s.abs() > 1e-3).unwrap_or(0);
    }

    let mut cycles: Vec<[f32; CYCLE]> = Vec::new();
    let mut pos = cursor as f64;
    let mut carried = anchor;
    while cycles.len() < 480 && pos + anchor + 4.0 < samples.len() as f64 {
        // YIN every fourth cycle: the period barely moves, and a full search each cycle dominates.
        let period = if cycles.len() % 4 == 0 && (pos as usize) + YIN_W <= samples.len() {
            let lo = (anchor * 0.75) as usize;
            let hi = (anchor * 1.25) as usize + 2;
            match yin(&samples[pos as usize..], lo, hi) {
                Some((p, conf, _, _)) if conf > 0.5 && (p / anchor - 1.0).abs() < 0.2 => p,
                _ => carried,
            }
        } else {
            carried
        };
        carried = period;
        let start = rising_cross(samples, pos, (period * 0.08).round().max(4.0) as usize);
        if start + period + 2.0 >= samples.len() as f64 {
            break;
        }
        cycles.push(one_cycle(samples, start, period));
        pos = start + period;
    }
    if cycles.len() < 4 {
        return None;
    }

    let mut out = vec![0.0f32; FRAMES * CYCLE];
    let n = cycles.len();
    for f in 0..FRAMES {
        let x = if FRAMES == 1 { 0.0 } else { f as f64 * (n - 1) as f64 / (FRAMES - 1) as f64 };
        let i = (x.floor() as usize).min(n - 1);
        let t = (x - i as f64) as f32;
        let a = &cycles[i];
        let b = &cycles[(i + 1).min(n - 1)];
        for k in 0..CYCLE {
            out[f * CYCLE + k] = a[k] * (1.0 - t) + b[k] * t;
        }
    }
    let peak = out.iter().map(|s| s.abs()).fold(0.0f32, f32::max);
    if peak < 1e-4 {
        return None;
    }
    let gain = 0.99 / peak;
    for s in &mut out {
        *s *= gain;
    }
    Some(out)
}

fn set_permille(p: Option<&AtomicU32>, v: u32) {
    if let Some(p) = p {
        p.store(v.min(1000), Ordering::Relaxed);
    }
}

fn set_note(n: Option<&AtomicU32>, note: u8) {
    if let Some(n) = n {
        n.store(note as u32, Ordering::Relaxed);
    }
}

fn cancelled(c: &AtomicBool) -> Result<(), String> {
    if c.load(Ordering::Relaxed) { Err("cancelled".into()) } else { Ok(()) }
}

/// Left-channel frames, `n` of them, from a note-on at the head of `m`.
fn play(m: &mut Machine, ch: u8, note: u8, n: usize, cancel: &AtomicBool) -> Result<Vec<f32>, String> {
    for b in [0xE0 | ch, 0, 64, 0x90 | ch, note, VELOCITY] {
        m.soc.periph.apply(&Action::Midi { b });
    }
    let mut out = Vec::with_capacity(n);
    let mut raw: Vec<i16> = Vec::new();
    while out.len() < n {
        cancelled(cancel)?;
        m.run(20_000);
        if m.halted {
            return Err("the firmware stopped".into());
        }
        raw.append(&mut std::mem::take(&mut m.soc.periph.audio));
        let have = raw.len() / 2;
        let take = have.min(n - out.len());
        out.extend(raw[..take * 2].chunks_exact(2).map(|s| s[0] as f32 / 32768.0));
        raw.drain(..take * 2);
    }
    Ok(out)
}

struct Moment {
    sectors: Sectors,
    state: Vec<u8>,
}

fn quiet_moment(pkg: &Arc<Vec<u8>>, sectors: Sectors, state: Vec<u8>, frame_ns: Option<u64>, ch: u8) -> Result<(Moment, f64), String> {
    let rate = crate::engine::sample_hz(frame_ns);
    let mut m = Machine::restore(pkg, &sectors, &state, frame_ns)?;
    for b in [0xB0 | ch, 123, 0, 0xB0 | ch, 120, 0, 0xB0 | ch, 64, 0] {
        m.soc.periph.apply(&Action::Midi { b });
    }
    let block = (rate / 100.0).round().max(1.0) as usize;
    let mut raw: Vec<i16> = Vec::new();
    let mut quiet_blocks = 0usize;
    let t0 = m.soc.periph.ms();
    while m.soc.periph.ms() - t0 < 2000 && !m.halted {
        m.run(20_000);
        raw.append(&mut std::mem::take(&mut m.soc.periph.audio));
        while raw.len() >= block * 2 {
            let ms = raw[..block * 2].iter().map(|&s| (s as f32 / 32768.0).powi(2)).sum::<f32>() / (block * 2) as f32;
            raw.drain(..block * 2);
            quiet_blocks = if ms < 1e-7 { quiet_blocks + 1 } else { 0 };
        }
        if quiet_blocks >= 3 && m.soc.periph.ms() - t0 >= 200 {
            break;
        }
    }
    if m.halted {
        return Err("the firmware stopped".into());
    }
    let (sectors, state) = m.save_state(pkg)?;
    Ok((Moment { sectors, state }, rate))
}

fn hear(samples: &[f32], note: u8, rate: f64) -> Option<Hearing> {
    // The attack may be late: take the first window that is actually sounding.
    let mut at = 0usize;
    while at + YIN_W <= samples.len() {
        let window = &samples[at..at + YIN_W];
        if window.iter().map(|s| s.abs()).fold(0.0f32, f32::max) >= 1e-3 {
            let (period, confidence, dprime_double, dprime_half) = yin(window, 2, YIN_W / 2 - 1)?;
            return Some(Hearing { note, period, confidence, expected: rate / midi_hz(note), dprime_double, dprime_half });
        }
        at += YIN_W / 4;
    }
    None
}

pub struct Captured {
    pub samples: Vec<f32>,
    pub choice: Choice,
    pub rate: f64,
}

/// The wavetable, from a machine snapshot. `permille` (0..1000) and `shown_note` are for a
/// progress bar; either may be absent.
pub fn capture(
    pkg: Arc<Vec<u8>>, sectors: Sectors, state: Vec<u8>, frame_ns: Option<u64>, channel: u8, cancel: &AtomicBool,
    permille: Option<&AtomicU32>, shown_note: Option<&AtomicU32>,
) -> Result<Captured, String> {
    let ch = channel & 15;
    let (moment, rate) = quiet_moment(&pkg, sectors, state, frame_ns, ch)?;
    let mut hearings = Vec::new();
    for (i, &note) in PROBE_NOTES.iter().enumerate() {
        cancelled(cancel)?;
        set_note(shown_note, note);
        set_permille(permille, (i as u32) * 50);
        let mut m = Machine::restore(&pkg, &moment.sectors, &moment.state, frame_ns)?;
        let n = (rate * 0.45) as usize + YIN_W;
        let audio = play(&mut m, ch, note, n, cancel)?;
        if let Some(h) = hear(&audio, note, rate) {
            hearings.push(h);
        }
        set_permille(permille, (i as u32 + 1) * 50);
    }
    let choice = choose_octave(&hearings).ok_or("no pitch in those notes")?;
    set_note(shown_note, choice.note);
    set_permille(permille, 180);

    let mut m = Machine::restore(&pkg, &moment.sectors, &moment.state, frame_ns)?;
    let tail = (choice.anchor * (FRAMES as f64 + 48.0)) as usize;
    let n = ((rate * 0.4) as usize + tail).min((rate * 14.0) as usize).max(YIN_W * 2);
    let mut audio = Vec::with_capacity(n);
    for b in [0xE0 | ch, 0, 64, 0x90 | ch, choice.note, VELOCITY] {
        m.soc.periph.apply(&Action::Midi { b });
    }
    let mut raw: Vec<i16> = Vec::new();
    while audio.len() < n {
        cancelled(cancel)?;
        m.run(20_000);
        if m.halted {
            return Err("the firmware stopped".into());
        }
        raw.append(&mut std::mem::take(&mut m.soc.periph.audio));
        let have = raw.len() / 2;
        let take = have.min(n - audio.len());
        audio.extend(raw[..take * 2].chunks_exact(2).map(|s| s[0] as f32 / 32768.0));
        raw.drain(..take * 2);
        let done = 180 + (audio.len() as u64 * 740 / n as u64) as u32;
        set_permille(permille, done);
    }
    set_permille(permille, 940);
    let samples = slice(&audio, choice.anchor).ok_or("the note had no cycle to follow")?;
    set_permille(permille, 1000);
    Ok(Captured { samples, choice, rate })
}

#[repr(C)]
pub struct Fm1eWtInfo {
    pub note: u8,
    /// [`Choice::octave`]
    pub octave: i8,
    pub _pad: [u8; 2],
    pub confidence: f32,
    pub period: f64,
    pub rate: f64,
}

/// The engine's current machine, captured. Blocks (several seconds). 0, and `out` filled with
/// [`FRAMES`] × [`CYCLE`] floats; −1 on failure (msg: why).
///
/// # Safety
/// `e` a live handle; `cancel`, `permille` and `shown_note` are `std::atomic` (or null); `out`
/// writable for [`FRAMES`] * [`CYCLE`] floats; `info` writable (or null); `msg` as elsewhere.
#[no_mangle]
pub unsafe extern "C" fn fm1e_wt_capture(
    e: *const crate::Fm1e, channel: u8, cancel: *const AtomicBool, permille: *const AtomicU32, shown_note: *const AtomicU32,
    out: *mut f32, info: *mut Fm1eWtInfo, msg: *mut std::ffi::c_char, cap: usize,
) -> i32 {
    let never = AtomicBool::new(false);
    let cancel = if cancel.is_null() { &never } else { &*cancel };
    let permille = if permille.is_null() { None } else { Some(&*permille) };
    let shown_note = if shown_note.is_null() { None } else { Some(&*shown_note) };
    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        let (pkg, sectors, state, frame_ns) = (&*e).moment()?;
        capture(pkg, sectors, state, frame_ns, channel.clamp(1, 16) - 1, cancel, permille, shown_note)
    }))
    .unwrap_or_else(|_| Err("the firmware could not be run".into()));
    match r {
        Ok(got) => {
            std::ptr::copy_nonoverlapping(got.samples.as_ptr(), out, FRAMES * CYCLE);
            if !info.is_null() {
                *info = Fm1eWtInfo {
                    note: got.choice.note,
                    octave: got.choice.octave,
                    _pad: [0; 2],
                    confidence: got.choice.confidence,
                    period: got.choice.anchor,
                    rate: got.rate,
                };
            }
            0
        }
        Err(why) => {
            crate::message(&why, msg, cap);
            -1
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sine(period: f64, n: usize, harmonic: f64) -> Vec<f32> {
        (0..n)
            .map(|i| {
                let t = i as f64;
                ((2.0 * std::f64::consts::PI * t / period).sin() + harmonic * (4.0 * std::f64::consts::PI * t / period).sin()) as f32
            })
            .collect()
    }

    #[test]
    fn yin_finds_a_sine_between_samples() {
        let period = 337.4;
        let (got, conf, _, _) = yin(&sine(period, YIN_W, 0.0), 2, YIN_W / 2 - 1).unwrap();
        assert!(conf > 0.9, "{conf}");
        assert!((got - period).abs() < 1.5, "{got}");
    }

    #[test]
    fn a_strong_harmonic_is_an_octave_the_longer_cycle_corrects() {
        // The second harmonic is much louder, so the first dip is half the fundamental.
        let fundamental = 674.0;
        let audio = sine(fundamental, YIN_W, 4.0);
        let (period, conf, dbl, _) = yin(&audio, 2, YIN_W / 2 - 1).unwrap();
        assert!(conf > 0.5, "{conf}");
        let note = 36u8;
        let expected = 44100.0 / midi_hz(note);
        // Whichever octave YIN locked, the choice must come back to the fundamental.
        let h = Hearing { note, period, confidence: conf, expected, dprime_double: dbl, dprime_half: 1.0 };
        let c = choose_octave(&[h]).unwrap();
        assert!((c.anchor - fundamental).abs() / fundamental < 0.03, "period {period} anchor {}", c.anchor);
    }

    #[test]
    fn the_lowest_note_that_agrees_is_kept() {
        let h = |note, period, expected| Hearing {
            note, period, confidence: 0.9, expected, dprime_double: 1.0, dprime_half: 1.0,
        };
        // C1 agrees, C2 is an octave high with no longer cycle, C3 is silent-confidence.
        let hearings = [
            h(36, 674.0, 674.0),
            h(48, 168.0, 337.0),
            Hearing { note: 60, period: 168.0, confidence: 0.2, expected: 168.0, dprime_double: 1.0, dprime_half: 1.0 },
        ];
        let c = choose_octave(&hearings).unwrap();
        assert_eq!(c.note, 36);
        assert_eq!(c.octave, 0);
        assert!((c.anchor - 674.0).abs() < 1.0);
    }

    #[test]
    fn an_octave_low_lock_with_a_real_half_cycle_is_halved() {
        let hearings = [
            Hearing { note: 48, period: 674.0, confidence: 0.8, expected: 337.0, dprime_double: 1.0, dprime_half: 0.05 },
            Hearing { note: 60, period: 337.0, confidence: 0.8, expected: 168.5, dprime_double: 1.0, dprime_half: 0.05 },
        ];
        let c = choose_octave(&hearings).unwrap();
        assert_eq!(c.octave, -1);
        assert_eq!(c.note, 48);
        assert!((c.anchor - 337.0).abs() < 1.0);
    }

    #[test]
    fn a_real_lower_octave_is_not_halved_when_the_half_cycle_is_not_there() {
        let hearings = [Hearing {
            note: 48, period: 674.0, confidence: 0.9, expected: 337.0, dprime_double: 1.0, dprime_half: 0.9,
        }];
        let c = choose_octave(&hearings).unwrap();
        assert_eq!(c.octave, 0, "no clean octave: trust YIN");
        assert!((c.anchor - 674.0).abs() < 1.0);
    }

    #[test]
    fn a_steady_sine_becomes_256_frames_of_one_cycle() {
        let period = 400.0;
        let audio = sine(period, (period * 40.0) as usize, 0.0);
        let table = slice(&audio, period).unwrap();
        assert_eq!(table.len(), FRAMES * CYCLE);
        let peak = table.iter().map(|s| s.abs()).fold(0.0f32, f32::max);
        assert!((peak - 0.99).abs() < 0.02, "{peak}");
        // The first frame is one cycle of a sine: it crosses zero twice and its ends meet.
        let frame = &table[..CYCLE];
        assert!(frame[0].abs() < 0.02, "{}", frame[0]);
        let crossings = frame.windows(2).filter(|w| w[0] <= 0.0 && w[1] > 0.0).count();
        assert_eq!(crossings, 1, "one rising zero in a single cycle");
    }
}
