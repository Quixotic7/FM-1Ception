/*
    One emulated FM-1 per handle (engine/src/lib.rs), each on a thread of its own that runs a
    little ahead of the host: it keeps a ring of codec-rate stereo frames `lead` frames ahead of
    what has been popped, and takes each MIDI message when it reaches the frame it is stamped with.
    The ring is stock 44.1 kHz by default (`FM1E_RATE`); ORBIT-family 48 kHz firmwares need
    `fm1e_set_audio_hz(..., 48000)` so pitch is not flat by ~1.5 semitones.

    Threads:
      - fm1e_push_midi and fm1e_pop belong to the audio thread: one thread at a time per handle.
      - fm1e_load_file, fm1e_export_file and fm1e_capture_flash block until the engine answers: call them from a
        background thread, never the message or audio thread. fm1e_save_state blocks too, for a few ms (it is
        what a host's state save waits for).
      - everything else may be called from any thread.
*/
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Fm1e Fm1e;

typedef struct Fm1eStatus
{
    uint8_t booted;   /* a firmware runs */
    uint8_t halted;   /* it hit an instruction the emulator does not know */
    uint8_t smk37;    /* the package is for the SMK-37's board */
    uint8_t jit;      /* firmware code is compiled to native code (else interpreted) */
    float speed;      /* how much faster than real time the engine could run, over the last second */
    uint64_t late;    /* frames the host found missing in the last second */
} Fm1eStatus;

enum { FM1E_LCD_W = 240, FM1E_LCD_H = 240, FM1E_LEDS = 41, FM1E_RATE = 44100 };

Fm1e* fm1e_create (void);
void fm1e_destroy (Fm1e*);

bool fm1e_jit_available (void);
/* 240 MHz: the chip's clock, and the least host CPU an engine can cost */
uint32_t fm1e_default_mhz (void);

void fm1e_set_lead (const Fm1e*, uint32_t frames);
/* the emulated CPU clock; a change reboots the firmware, keeping its flash */
void fm1e_set_clock (const Fm1e*, uint32_t mhz);
/* the codec rate the ring is at: 44100 (stock, default) or 48000 (ORBIT-family 48,076.9 Hz).
   The host must resample from fm1e_sample_rate(). */
void fm1e_set_audio_hz (const Fm1e*, uint32_t hz);
uint32_t fm1e_audio_hz (const Fm1e*);
/* exact Hz of frames from fm1e_pop (44100.0 or 1000000000/20800) */
double fm1e_sample_rate (const Fm1e*);
/* the MASTER pot, 0..1 */
void fm1e_set_master (const Fm1e*, float value);

/* flash blobs: per written sector its offset (uint32 little-endian) then its 4096 bytes */
int fm1e_boot (const Fm1e*, const char* name, const uint8_t* pkg, size_t pkgLen, const uint8_t* flash, size_t flashLen);
void fm1e_unload (const Fm1e*);
int fm1e_load_file (const Fm1e*, const char* utf8Path, char* msg, size_t msgCap);
int fm1e_export_file (const Fm1e*, const char* utf8Path, char* msg, size_t msgCap);
/* bring fm1e_flash's copy (refreshed every two seconds) up to the live flash now; blocks */
int fm1e_capture_flash (const Fm1e*, char* msg, size_t msgCap);

/* machine states: the whole emulated machine (cores, RAM, peripherals, screen) as it is now, a
   diff against the firmware booted afresh with its flash (tens of KB). fm1e_save_state takes one
   for fm1e_state and brings fm1e_flash's copy to the flash it goes with; fm1e_boot_state boots
   a firmware and flash with it in place of the fresh machine (a plain boot if it does not fit),
   and fm1e_restore_result says how that went, once: 0 restored, -1 booted afresh (msg: why),
   1 nothing to report */
int fm1e_save_state (const Fm1e*, char* msg, size_t msgCap);
size_t fm1e_state (const Fm1e*, uint8_t* out, size_t cap);
int fm1e_boot_state (const Fm1e*, const char* name, const uint8_t* pkg, size_t pkgLen,
                     const uint8_t* flash, size_t flashLen, const uint8_t* state, size_t stateLen);
int fm1e_restore_result (const Fm1e*, char* msg, size_t msgCap);

/* copy out what fits, return the full length */
size_t fm1e_name (const Fm1e*, uint8_t* out, size_t cap);
size_t fm1e_package (const Fm1e*, uint8_t* out, size_t cap);
size_t fm1e_flash (const Fm1e*, uint8_t* out, size_t cap);

/* matrix ids: 0 OCT-, 1 OCT+, 2..13 FX SCL ENV LFO EDIT GLO HOME SAVE ARP SEQ PLAY REC, 14..40 keys F3..G5 */
void fm1e_key (const Fm1e*, uint8_t id, bool down);
/* FM-1: the velocity (1..127) the next key presses land with; a held key (14..40) pressed on to
   the force of velocity vel (aftertouch, 1..127) */
void fm1e_key_vel (const Fm1e*, uint8_t vel);
void fm1e_pressure (const Fm1e*, uint8_t id, uint8_t vel);
/* matrix encoders: 0 SELECT, 1 ALGORITHM, 2..5 KNOB1..4, 6 PRESETS */
void fm1e_enc (const Fm1e*, uint8_t enc, int32_t clicks);

/* lcd: 240 x 240 RGB565; leds: 41 lit fractions (either may be null) */
void fm1e_view (const Fm1e*, uint16_t* lcd, float* leds, Fm1eStatus* status);

/* the firmware library's look at a .fwsc's bytes, without booting it (any thread): its identity
   ("FM-1_901"), the name it gives itself ("SHRUB V0.4" from its code, "FM-1 Stock V15" for a stock
   release; empty if neither) and a digest of the bytes (32 hex digits) that knows the file after a
   move or rename. Each NUL-terminated, cut to fit. 0: an FM-1 package; -1: not one (name: why, digest
   still set). An .rfm1 (a native firmware, run on wasm3) is a package too: its identity is
   "rfm1:<id>", or "rfm1-fantasy:<id>" for a Fantasy CFW, and its name its manifest's ("Felucca 1.8.4");
   one this engine cannot run is -1 (name: why, as "this firmware needs audio input ...") */
int fm1e_probe_package (const uint8_t* pkg, size_t len, char* identity, size_t identityCap,
                        char* name, size_t nameCap, char* digest, size_t digestCap);

/* A package booted fresh (its factory flash) with no engine, run flat out: its screen (FM1E_LCD_W x
   FM1E_LCD_H RGB565) when its own clock reaches each of the n times in atMs (ascending), into lcd one
   after another (n * 57600 values). Blocks for a second or so, at most about 30 s: call it from a
   background thread. Returns the screens taken (fewer than n if the firmware stopped after the
   first), or -1 (msg: why none; NUL-terminated, cut to fit) */
int fm1e_screenshots (const uint8_t* pkg, size_t len, const uint32_t* atMs, size_t n, uint16_t* lcd,
                      char* msg, size_t msgCap);

/* An .rfm1's manifest as JSON: its rfm1 section's fields ("id", "name", "version", "license",
   "source_url", "authors", "virtual" for a Fantasy CFW, "needs", "folders", ...), with "credits" (its
   rfm1.credits section's text) and "memory_bytes". Returns the JSON's whole length (it may be more
   than cap: call again with room), or -1 if it is no .rfm1 this engine runs (out: why, cut to fit).
   Not NUL-terminated. Any thread */
int64_t fm1e_rfm1_manifest (const uint8_t* pkg, size_t len, uint8_t* out, size_t cap);

/* The shared folder Fantasy CFWs use (RemoteFM1/: audio, code/<id>, data/<id>), for every engine in
   the process. Null or "": the default, ~/Music/RemoteFM1 (Documents\RemoteFM1 on Windows) */
void fm1e_set_rfm1_folder (const char* path);
/* the folder as it is now (UTF-8, not terminated); returns its length */
size_t fm1e_rfm1_folder (uint8_t* out, size_t cap);

/* The running firmware's own names for the panel's controls: a JSON array of 49 (0..7 the knobs
   SELECT ALGO PRESETS K1..K4 MASTER; 8..21 the buttons FX SEL ENV LFO EDIT GLO HOME SAVE ARP SEQ PLAY
   REC OCT- OCT+; 22..37 the white keys and 38..48 the black keys, low to high), null for the printed
   name and "" for a control with no job; "[]" when it names none (every .fwsc). Returns the JSON's
   whole length (it may be more than cap). Not NUL-terminated */
size_t fm1e_labels (const Fm1e*, uint8_t* out, size_t cap);

bool fm1e_push_midi (const Fm1e*, uint64_t frame, uint8_t b0, uint8_t b1, uint8_t b2, uint8_t len);
bool fm1e_pop (const Fm1e*, float* lr);
void fm1e_starved (const Fm1e*, uint64_t frames);

/* AutoSample (engine/src/autosample.rs): an engine's sound as samples, rendered from a copy of its
   machine on the caller's threads, flat out and silent; the engine plays on untouched. Every call
   but fm1e_sampler_rate/_quiet/_scouted/_programs/_said blocks: call them off the message and audio
   threads. msg: why a call failed (NUL-terminated, cut to fit; may be null). A cancel flag is a
   std::atomic<bool> (null: none). */
typedef struct Fm1eSampler Fm1eSampler;
typedef struct Fm1eSample Fm1eSample;

typedef struct Fm1eSampleSpec
{
    uint8_t note, velocity;
    uint8_t loopPoints;     /* look for a loop in the sustain */
    uint32_t holdMs;        /* 0: until the level settles (2 s steady) or dies away, at most maxHoldMs */
    uint32_t maxHoldMs;
    uint32_t maxTailMs;     /* the release recorded after the note-off, at most */
} Fm1eSampleSpec;

typedef struct Fm1eSampleInfo
{
    uint64_t frames;        /* from the note's onset to its end */
    uint32_t channels;      /* 1 if left and right were the same throughout */
    uint8_t silent;         /* the note made no sound: no frames */
    uint8_t settled;        /* its level settled (or it died away) before the hold ran out */
    uint8_t decayed;        /* it died away while held */
    uint8_t hasLoop;
    uint64_t loopStart, loopEnd;   /* loopEnd: the frame after the loop's last */
    uint64_t crossfade;            /* frames */
    uint64_t noteOff;
    float peak;
} Fm1eSampleInfo;

/* from the engine's machine as it is now (All Notes Off, then quiet); notes on MIDI channel 1..16 */
Fm1eSampler* fm1e_sampler_create (const Fm1e*, uint8_t channel, char* msg, size_t msgCap);
void fm1e_sampler_destroy (Fm1eSampler*);
/* the samples' rate: the firmware's codec (44100, or 48076.9 for an ORBIT-family 48 kHz one) */
double fm1e_sampler_rate (const Fm1eSampler*);
/* whether the copy fell quiet with no note held (else something plays by itself: a sequencer?) */
bool fm1e_sampler_quiet (const Fm1eSampler*);
/* programs first..last (1: the engine's own; each next one a click of PRESETS), named by what the
   firmware's screen reader says, if it has one. Stops early where a click changes nothing or comes
   round to program 1. Returns how many (then 0-based below), or -1 */
int fm1e_sampler_scout (const Fm1eSampler*, uint32_t first, uint32_t last, const void* cancel,
                        char* msg, size_t msgCap);
uint32_t fm1e_sampler_scouted (const Fm1eSampler*);
/* what the newest program fm1e_sampler_scout reached said, while it runs (as fm1e_sampler_said) */
size_t fm1e_sampler_scouting_said (const Fm1eSampler*, uint8_t* out, size_t cap);
uint32_t fm1e_sampler_programs (const Fm1eSampler*);
/* what the reader said at program i (ASCII, not terminated; empty: nothing); returns its length */
size_t fm1e_sampler_said (const Fm1eSampler*, uint32_t i, uint8_t* out, size_t cap);
/* a name from what the reader said; strip: a preset number before it goes ("P02 Warm Pad" -> "Warm Pad") */
size_t fm1e_preset_name (const char* said, bool strip, uint8_t* out, size_t cap);
/* one note of program `program`; several may run at once. Null on failure or cancel */
Fm1eSample* fm1e_sampler_note (const Fm1eSampler*, uint32_t program, const Fm1eSampleSpec*, const void* cancel,
                               Fm1eSampleInfo* info, char* msg, size_t msgCap);
/* info.frames * info.channels floats, interleaved */
const float* fm1e_sample_data (const Fm1eSample*);
void fm1e_sample_free (Fm1eSample*);

/* Capture WT (engine/src/wavetable.rs): C2, C3 and C4 are each played on a copy of the machine and
   read with YIN, and the note whose cycle is the fundamental is held. The left channel is sliced
   into cycles and resampled to FM1E_WT_CYCLE samples, FM1E_WT_FRAMES of them spread over the note.
   Blocks (several seconds): call it off the message and audio threads. 0, with out filled; -1 on
   failure (msg: why). cancel, permille (0..1000) and shown_note are std::atomic (null: none). */
enum { FM1E_WT_CYCLE = 2048, FM1E_WT_FRAMES = 256 };

typedef struct Fm1eWtInfo
{
    uint8_t note;       /* the MIDI note that was captured */
    int8_t octave;      /* 0: YIN's period was the fundamental; +1 it had locked an octave high
                           and the period is twice that; -1 an octave low, and half */
    uint8_t _pad[2];
    float confidence;
    double period;      /* samples, at `rate`, of one cycle */
    double rate;
} Fm1eWtInfo;

int fm1e_wt_capture (const Fm1e*, uint8_t channel, const void* cancel, const void* permille, const void* shownNote,
                     float* out, Fm1eWtInfo* info, char* msg, size_t msgCap);

#ifdef __cplusplus
}
#endif
