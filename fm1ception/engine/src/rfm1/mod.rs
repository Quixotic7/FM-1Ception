//! .rfm1 native firmwares: an FM-1 firmware's host build compiled to WebAssembly, run here on
//! wasm3 (MIT, third_party/wasm3) as one of the engine thread's carts.
//!
//! Written from the RemoteFM1 format's documentation (MPL-2.0: RFM1-FORMAT.md, HOST-ABI.md,
//! CAPABILITIES.md): the file is a WebAssembly module with a JSON manifest in its `rfm1` custom
//! section; the host instantiates it, boots it through its `rfm1_*` exports, and drives it one
//! device millisecond at a time (`tick`, then `frame` every 15 ms or `idle`, then `audio` for each
//! 128-frame block due at 44.1 kHz), reading and writing its panel (`fm1panel_t`) in its memory.

pub mod folder;
pub mod manifest;
pub mod wasm;

pub use manifest::Manifest;
pub use wasm::is_wasm;

use crate::engine::{Cart, Sectors};
use fm1_soc::Action;
use std::collections::VecDeque;
use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::Arc;

// ------------------------------------------------------------------------------------- wasm3

type M3Result = *const c_char;
type Ptr = *mut c_void;

#[repr(C)]
struct M3ImportContext {
    userdata: *mut c_void,
    function: *mut c_void,
}

type RawCall = unsafe extern "C" fn(rt: Ptr, ctx: *mut M3ImportContext, sp: *mut u64, mem: *mut c_void) -> *const c_void;

extern "C" {
    // src/rfm1/globals.c
    fn fm1c_rfm1_globals(rt: Ptr, out: *mut u64, cap: u32) -> u32;
    fn fm1c_rfm1_set_globals(rt: Ptr, values: *const u64, n: u32) -> i32;
    fn m3_NewEnvironment() -> Ptr;
    fn m3_FreeEnvironment(env: Ptr);
    fn m3_NewRuntime(env: Ptr, stack: u32, userdata: Ptr) -> Ptr;
    fn m3_FreeRuntime(rt: Ptr);
    fn m3_GetMemory(rt: Ptr, size: *mut u32, index: u32) -> *mut u8;
    fn m3_ParseModule(env: Ptr, module: *mut Ptr, bytes: *const u8, n: u32) -> M3Result;
    fn m3_FreeModule(module: Ptr);
    fn m3_LoadModule(rt: Ptr, module: Ptr) -> M3Result;
    fn m3_CompileModule(module: Ptr) -> M3Result;
    fn m3_LinkRawFunctionEx(module: Ptr, module_name: *const c_char, name: *const c_char, sig: *const c_char,
                            f: RawCall, userdata: *const c_void) -> M3Result;
    fn m3_FindFunction(f: *mut Ptr, rt: Ptr, name: *const c_char) -> M3Result;
    fn m3_GetRetCount(f: Ptr) -> u32;
    fn m3_Call(f: Ptr, argc: u32, args: *const *const c_void) -> M3Result;
    fn m3_GetResults(f: Ptr, retc: u32, rets: *const *const c_void) -> M3Result;
    static m3Err_trapExit: M3Result;
    static m3Err_functionLookupFailed: M3Result;
}

fn text(r: M3Result) -> String {
    if r.is_null() {
        return String::new();
    }
    // SAFETY: wasm3's results are static NUL-terminated strings.
    unsafe { CStr::from_ptr(r) }.to_string_lossy().into_owned()
}

// ------------------------------------------------------------------------------- the panel

/// `fm1panel_t`'s size and field offsets for ABI 5 and 6 (`rfm1_layout` 0..16), which the
/// module's own layout must match: keys, buttons, keys_tap, buttons_tap (u32), enc[7], master
/// (i32), key_vel[27], key_lean[27], led[11][4], led_play_green (u8), lcd[240*240] (u16, big
/// endian), lcd_writes (u32), btn_id[14], enc_id[7], enc_dir[7], ready (u8).
const PANEL: [i32; 17] =
    [115384, 0, 4, 8, 12, 16, 44, 48, 75, 102, 146, 148, 115348, 115352, 115366, 115373, 115380];
const P_KEYS: usize = 1;
const P_BUTTONS: usize = 2;
const P_KEYS_TAP: usize = 3;
const P_BUTTONS_TAP: usize = 4;
const P_ENC: usize = 5;
const P_MASTER: usize = 6;
const P_KEY_VEL: usize = 7;
const P_KEY_LEAN: usize = 8;
const P_LED: usize = 9;
const P_LCD: usize = 11;
const P_READY: usize = 16;
/// `fm1core_t` fields the host reads (`rfm1_layout` index): flash_size, button_names, panel.
const D_FLASH_SIZE: i32 = 26;
const D_BUTTON_NAMES: i32 = 27;
const D_PANEL: i32 = 30;

const W: usize = 240;
const NKEYS: usize = 27;
const BLOCK: u32 = 128;
const RATE: u64 = 44_100;
/// A fully lit LED's lit fraction in the machine's view (EngineView's scale).
const LED_FULL: f32 = 0.08;
/// The FM-1's key matrix (hal/fm1_input.h FM1_KEYMAP, as fm1-soc's periph.rs has it): the LED at
/// (line 0..3 = row 1..4, column) is matrix id KEYMAP[line + 1][column].
const KEYMAP: [[i8; 11]; 6] = [
    [-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1],
    [5, 11, 4, 10, 3, 9, 2, 8, -1, -1, -1],
    [34, 35, 36, 37, 38, 40, 39, 13, 7, 6, 12],
    [23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33],
    [0, 1, 15, 14, 17, 16, 19, 18, 20, 21, 22],
    [-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1],
];
/// Matrix ids 0..13 are the buttons (bit `id` of `buttons`), 14..40 the note keys F3..G5.
const KEY0: u8 = 14;
/// The panel's label slots.
pub const LABELS: usize = 49;
const LABEL_BUTTONS: usize = 8;

const EXPORTS: [&str; 22] = [
    "rfm1_version", "rfm1_get", "rfm1_layout", "rfm1_alloc", "rfm1_options", "rfm1_boot_options", "rfm1_init",
    "rfm1_tick", "rfm1_frame", "rfm1_idle", "rfm1_audio", "rfm1_midi_in", "rfm1_midi_out_take", "rfm1_halted",
    "rfm1_shutdown", "rfm1_flash_stage", "rfm1_flash", "rfm1_flash_dirty", "rfm1_flash_sync", "_initialize",
    "rfm1_labels_epoch", "rfm1_label",
];
const F_VERSION: usize = 0;
const F_GET: usize = 1;
const F_LAYOUT: usize = 2;
const F_ALLOC: usize = 3;
const F_OPTIONS: usize = 4;
const F_BOOT_OPTIONS: usize = 5;
const F_INIT: usize = 6;
const F_TICK: usize = 7;
const F_FRAME: usize = 8;
const F_IDLE: usize = 9;
const F_AUDIO: usize = 10;
const F_MIDI_IN: usize = 11;
const F_MIDI_OUT: usize = 12;
const F_HALTED: usize = 13;
const F_SHUTDOWN: usize = 14;
const F_FLASH_STAGE: usize = 15;
const F_FLASH: usize = 16;
const F_FLASH_SYNC: usize = 18;
const F_INITIALIZE: usize = 19;
const F_LABELS_EPOCH: usize = 20;
const F_LABEL: usize = 21;
/// The optional ones (the rest an .rfm1 must have: manifest::REQUIRED).
const OPTIONAL: [usize; 3] = [F_INITIALIZE, F_LABELS_EPOCH, F_LABEL];

// ------------------------------------------------------------------------------- the host

/// What the module's imports reach: its shared folder, and how it exited.
struct Host {
    folder: Option<folder::Folder>,
    exit: Option<i32>,
    log: Vec<u8>,
}

/// One instantiation of the module: a runtime with its memory.
struct Instance {
    env: Ptr,
    rt: Ptr,
    f: [Ptr; EXPORTS.len()],
    host: Box<Host>,
    panel: u32,
    flash_size: u32,
    /// the module's buffer for an audio block and a MIDI packet
    scratch: u32,
    button_names: Vec<Option<String>>,
    /// a call trapped or the firmware exited: it powers on again
    stopped: bool,
}

// SAFETY: an instance is only touched from the engine thread that owns its cart.
unsafe impl Send for Instance {}

impl Drop for Instance {
    fn drop(&mut self) {
        // SAFETY: the runtime owns the loaded module; both were made by this instance.
        unsafe {
            if !self.rt.is_null() {
                m3_FreeRuntime(self.rt);
            }
            if !self.env.is_null() {
                m3_FreeEnvironment(self.env);
            }
        }
    }
}

impl Instance {
    fn mem(&self) -> &mut [u8] {
        let mut size = 0u32;
        // SAFETY: the module's one memory, of a fixed size (checked before instantiating), lives
        // as long as the runtime; nothing else holds a slice of it across a call.
        unsafe {
            let p = m3_GetMemory(self.rt, &mut size, 0);
            if p.is_null() {
                return &mut [];
            }
            std::slice::from_raw_parts_mut(p, size as usize)
        }
    }

    fn call(&mut self, f: usize, args: &[i32]) -> Result<i32, String> {
        let func = self.f[f];
        if func.is_null() {
            return Err(format!("the firmware has no {}", EXPORTS[f]));
        }
        if self.stopped {
            return Ok(0);
        }
        let ptrs: Vec<*const c_void> = args.iter().map(|a| a as *const i32 as *const c_void).collect();
        // SAFETY: a function of this runtime, with as many i32 arguments as its type has
        // (the checked exports' signatures).
        unsafe {
            let r = m3_Call(func, args.len() as u32, ptrs.as_ptr());
            if !r.is_null() {
                self.stopped = true;
                if r == m3Err_trapExit {
                    return Err(format!("the firmware exited ({})", self.host.exit.unwrap_or(0)));
                }
                return Err(format!("the firmware stopped: {}", text(r)));
            }
            if m3_GetRetCount(func) == 0 {
                return Ok(0);
            }
            let mut out = 0i32;
            let rets = [&mut out as *mut i32 as *const c_void];
            let r = m3_GetResults(func, 1, rets.as_ptr());
            if !r.is_null() {
                return Err(text(r));
            }
            Ok(out)
        }
    }

    fn u32_at(&self, at: u32) -> u32 {
        let m = self.mem();
        let at = at as usize;
        m.get(at..at + 4).map_or(0, |b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }

    fn cstr_at(&self, at: u32, max: usize) -> Option<String> {
        if at == 0 {
            return None;
        }
        let m = self.mem();
        let s = m.get(at as usize..)?;
        let n = s.iter().take(max + 1).position(|&b| b == 0)?;
        Some(s[..n].iter().filter(|b| b.is_ascii_graphic() || **b == b' ').map(|&b| b as char).collect())
    }

    /// A copy of these bytes in the module's memory (rfm1_alloc).
    fn place(&mut self, bytes: &[u8]) -> Result<u32, String> {
        let p = self.call(F_ALLOC, &[bytes.len().max(1) as i32])? as u32;
        let m = self.mem();
        let dst = m.get_mut(p as usize..p as usize + bytes.len()).filter(|_| p != 0).ok_or("the firmware is out of memory")?;
        dst.copy_from_slice(bytes);
        Ok(p)
    }

    fn panel_at(&self, field: usize) -> usize {
        self.panel as usize + PANEL[field] as usize
    }

    /// Instantiates the module and boots it: from an erased flash, or from `flash` (its image).
    fn boot(bytes: &Arc<Vec<u8>>, checked: &manifest::Checked, flash: Option<&[u8]>) -> Result<Instance, String> {
        // SAFETY: the wasm3 calls below follow its embedding API (wasm3.h); the module's bytes
        // outlive the runtime (the cart keeps them).
        unsafe {
            let env = m3_NewEnvironment();
            if env.is_null() {
                return Err("out of memory".into());
            }
            let host = Box::new(Host {
                folder: checked.uses_folder.then(|| folder::Folder::new(&checked.manifest)),
                exit: None,
                log: Vec::new(),
            });
            let mut inst = Instance {
                env,
                rt: std::ptr::null_mut(),
                f: [std::ptr::null_mut(); EXPORTS.len()],
                host,
                panel: 0,
                flash_size: 0,
                scratch: 0,
                button_names: Vec::new(),
                stopped: false,
            };
            inst.rt = m3_NewRuntime(env, 1 << 20, std::ptr::null_mut());
            if inst.rt.is_null() {
                return Err("out of memory".into());
            }
            let mut module: Ptr = std::ptr::null_mut();
            let r = m3_ParseModule(env, &mut module, bytes.as_ptr(), bytes.len() as u32);
            if !r.is_null() {
                return Err(format!("the .rfm1 cannot be read: {}", text(r)));
            }
            let r = m3_LoadModule(inst.rt, module);
            if !r.is_null() {
                m3_FreeModule(module);
                return Err(format!("the .rfm1 cannot be loaded: {}", text(r)));
            }
            let user = &mut *inst.host as *mut Host as *const c_void;
            let wasi = CString::new("wasi_snapshot_preview1").unwrap();
            let fs = CString::new("rfm1_host_1").unwrap();
            let raw: [(RawCall, &str, &str, &CString); 10] = [
                (fd_write, manifest::WASI[0].0, manifest::WASI[0].1, &wasi),
                (fd_badf4, manifest::WASI[1].0, manifest::WASI[1].1, &wasi),
                (fd_badf1, manifest::WASI[2].0, manifest::WASI[2].1, &wasi),
                (fd_seek, manifest::WASI[3].0, manifest::WASI[3].1, &wasi),
                (clock_time_get, manifest::WASI[4].0, manifest::WASI[4].1, &wasi),
                (proc_exit, manifest::WASI[5].0, manifest::WASI[5].1, &wasi),
                (fs_request, manifest::HOST_FS[0].0, manifest::HOST_FS[0].1, &fs),
                (fs_poll, manifest::HOST_FS[1].0, manifest::HOST_FS[1].1, &fs),
                (fs_cancel, manifest::HOST_FS[2].0, manifest::HOST_FS[2].1, &fs),
                (fs_changed, manifest::HOST_FS[3].0, manifest::HOST_FS[3].1, &fs),
            ];
            for (f, name, sig, module_name) in raw {
                if module_name == &fs && !checked.uses_folder {
                    continue;
                }
                let (n, s) = (CString::new(name).unwrap(), CString::new(sig).unwrap());
                let r = m3_LinkRawFunctionEx(module, module_name.as_ptr(), n.as_ptr(), s.as_ptr(), f, user);
                if !r.is_null() && r != m3Err_functionLookupFailed {
                    return Err(format!("the .rfm1's import {name} does not fit: {}", text(r)));
                }
            }
            let r = m3_CompileModule(module);
            if !r.is_null() {
                return Err(format!("the .rfm1 cannot be compiled: {}", text(r)));
            }
            for (i, name) in EXPORTS.iter().enumerate() {
                let c = CString::new(*name).unwrap();
                let mut f: Ptr = std::ptr::null_mut();
                if m3_FindFunction(&mut f, inst.rt, c.as_ptr()).is_null() {
                    inst.f[i] = f;
                } else if !OPTIONAL.contains(&i) {
                    return Err(format!("the .rfm1 has no {name}"));
                }
            }
            if !inst.f[F_INITIALIZE].is_null() {
                inst.call(F_INITIALIZE, &[])?;
            }
            if inst.call(F_VERSION, &[])? != 1 {
                return Err("the .rfm1's format version is not 1".into());
            }
            let mut desc = inst.call(F_GET, &[6])? as u32;
            if desc == 0 {
                desc = inst.call(F_GET, &[5])? as u32;
            }
            if desc == 0 {
                return Err("the firmware is built for another host ABI".into());
            }
            for (i, want) in PANEL.iter().enumerate() {
                let got = inst.call(F_LAYOUT, &[i as i32])?;
                if got != *want {
                    return Err(format!("the firmware's panel is laid out differently (field {i}: {got}, not {want})"));
                }
            }
            let field = |inst: &mut Instance, i: i32| -> Result<u32, String> {
                let off = inst.call(F_LAYOUT, &[i])?;
                if off < 0 {
                    return Err("the firmware's descriptor is missing a field".into());
                }
                Ok(desc + off as u32)
            };
            let fs_at = field(&mut inst, D_FLASH_SIZE)?;
            let names_at = field(&mut inst, D_BUTTON_NAMES)?;
            let panel_at = field(&mut inst, D_PANEL)?;
            inst.flash_size = inst.u32_at(fs_at);
            inst.panel = inst.u32_at(panel_at);
            if inst.panel == 0 || inst.panel_at(0) + PANEL[0] as usize > inst.mem().len() {
                return Err("the firmware has no panel".into());
            }
            let names: Vec<Option<String>> = (0..14).map(|b| inst.cstr_at(inst.u32_at(names_at + 4 * b), 10)).collect();
            inst.button_names = names;
            inst.scratch = inst.call(F_ALLOC, &[(BLOCK * 4 + 16) as i32])? as u32;
            if inst.scratch == 0 {
                return Err("the firmware is out of memory".into());
            }
            // the flash, then the options, then init (RFM1-FORMAT.md section 8)
            match flash {
                Some(image) if inst.flash_size > 0 => {
                    let mut staged = vec![0xff; inst.flash_size as usize];
                    let n = image.len().min(staged.len());
                    staged[..n].copy_from_slice(&image[..n]);
                    let p = inst.place(&staged)?;
                    inst.call(F_FLASH_STAGE, &[p as i32, staged.len() as i32])?;
                }
                _ => {
                    inst.call(F_FLASH_STAGE, &[0, 0])?;
                }
            }
            let path = inst.place(b"fm1core:staged\0")?;
            inst.call(F_OPTIONS, &[path as i32, 0, 0, 1])?;
            inst.call(F_BOOT_OPTIONS, &[-1, 0, -1])?;
            let ready = inst.panel_at(P_READY);
            inst.mem()[ready] = 2;
            inst.call(F_INIT, &[0])?;
            if inst.stopped {
                return Err("the firmware stopped while starting".into());
            }
            Ok(inst)
        }
    }

    /// The values of the module's globals, in its order.
    fn globals(&self) -> Vec<u64> {
        // SAFETY: the runtime is this instance's; the helper copies at most `cap` values.
        unsafe {
            let n = fm1c_rfm1_globals(self.rt, std::ptr::null_mut(), 0);
            let mut v = vec![0u64; n as usize];
            fm1c_rfm1_globals(self.rt, v.as_mut_ptr(), n);
            v
        }
    }

    fn set_globals(&mut self, values: &[u64]) -> Result<(), String> {
        // SAFETY: as above; the helper refuses a count other than the module's.
        if unsafe { fm1c_rfm1_set_globals(self.rt, values.as_ptr(), values.len() as u32) } != 0 {
            return Err("the state is of another build of this firmware (its globals differ)".into());
        }
        Ok(())
    }

    /// The flash image (after the firmware's pending writes).
    fn flash(&mut self) -> Vec<u8> {
        if self.flash_size == 0 || self.stopped {
            return Vec::new();
        }
        let _ = self.call(F_FLASH_SYNC, &[]);
        let Ok(p) = self.call(F_FLASH, &[]) else { return Vec::new() };
        let (p, n) = (p as usize, self.flash_size as usize);
        self.mem().get(p..p + n).map(<[u8]>::to_vec).unwrap_or_default()
    }

    /// The folder's requests, answered between calls.
    fn serve_folder(&mut self) {
        let mem = self.mem() as *mut [u8];
        if let Some(f) = self.host.folder.as_mut() {
            // SAFETY: no call into the module is running; the folder writes only into its buffers.
            f.serve(unsafe { &mut *mem });
        }
    }
}

// ------------------------------------------------------------------------------- imports

unsafe fn host<'a>(ctx: *mut M3ImportContext) -> &'a mut Host {
    &mut *((*ctx).userdata as *mut Host)
}

unsafe fn arg_i32(sp: *mut u64, i: usize) -> i32 {
    *(sp.add(i) as *const i32)
}

unsafe fn arg_i64(sp: *mut u64, i: usize) -> i64 {
    *(sp.add(i) as *const i64)
}

unsafe fn ret_i32(sp: *mut u64, v: i32) {
    *(sp as *mut i32) = v;
}

unsafe fn mem_slice<'a>(rt: Ptr, mem: *mut c_void) -> &'a mut [u8] {
    let mut size = 0u32;
    m3_GetMemory(rt, &mut size, 0);
    std::slice::from_raw_parts_mut(mem as *mut u8, size as usize)
}

const EBADF: i32 = 8;
const EFAULT: i32 = 21;

/// stdout and stderr: the log (FM1C_RFM1_LOG=1 prints it); other fds: EBADF.
unsafe extern "C" fn fd_write(rt: Ptr, ctx: *mut M3ImportContext, sp: *mut u64, mem: *mut c_void) -> *const c_void {
    let (fd, iovs, n, written) = (arg_i32(sp, 1), arg_i32(sp, 2) as usize, arg_i32(sp, 3) as usize, arg_i32(sp, 4) as usize);
    let m = mem_slice(rt, mem);
    if fd != 1 && fd != 2 {
        ret_i32(sp, EBADF);
        return std::ptr::null();
    }
    let h = host(ctx);
    let mut total = 0u32;
    for i in 0..n.min(64) {
        let Some(v) = m.get(iovs + 8 * i..iovs + 8 * i + 8) else { break };
        let (p, l) = (u32::from_le_bytes([v[0], v[1], v[2], v[3]]) as usize, u32::from_le_bytes([v[4], v[5], v[6], v[7]]) as usize);
        if let Some(b) = m.get(p..p + l) {
            if h.log.len() < 64 * 1024 {
                h.log.extend_from_slice(b);
            }
            total += l as u32;
        }
    }
    if std::env::var_os("FM1C_RFM1_LOG").is_some() {
        eprint!("{}", String::from_utf8_lossy(&h.log));
    }
    h.log.clear();
    match m.get_mut(written..written + 4) {
        Some(w) => {
            w.copy_from_slice(&total.to_le_bytes());
            ret_i32(sp, 0)
        }
        None => ret_i32(sp, EFAULT),
    }
    std::ptr::null()
}

unsafe extern "C" fn fd_badf4(_: Ptr, _: *mut M3ImportContext, sp: *mut u64, _: *mut c_void) -> *const c_void {
    ret_i32(sp, EBADF);
    std::ptr::null()
}

unsafe extern "C" fn fd_badf1(_: Ptr, _: *mut M3ImportContext, sp: *mut u64, _: *mut c_void) -> *const c_void {
    ret_i32(sp, EBADF);
    std::ptr::null()
}

unsafe extern "C" fn fd_seek(_: Ptr, _: *mut M3ImportContext, sp: *mut u64, _: *mut c_void) -> *const c_void {
    ret_i32(sp, EBADF);
    std::ptr::null()
}

/// The host's monotonic clock, in nanoseconds (a firmware's own time is `tick`'s).
unsafe extern "C" fn clock_time_get(rt: Ptr, _: *mut M3ImportContext, sp: *mut u64, mem: *mut c_void) -> *const c_void {
    static T0: std::sync::OnceLock<std::time::Instant> = std::sync::OnceLock::new();
    let at = arg_i32(sp, 3) as usize;
    let ns = T0.get_or_init(std::time::Instant::now).elapsed().as_nanos() as u64;
    match mem_slice(rt, mem).get_mut(at..at + 8) {
        Some(w) => {
            w.copy_from_slice(&ns.to_le_bytes());
            ret_i32(sp, 0)
        }
        None => ret_i32(sp, EFAULT),
    }
    std::ptr::null()
}

/// The firmware exits: the call traps, and the cart powers it on again.
unsafe extern "C" fn proc_exit(_: Ptr, ctx: *mut M3ImportContext, sp: *mut u64, _: *mut c_void) -> *const c_void {
    host(ctx).exit = Some(arg_i32(sp, 0));
    m3Err_trapExit as *const c_void
}

/// fs_request(op, path, path_len, offset: i64, buf, len) -> id or error
unsafe extern "C" fn fs_request(rt: Ptr, ctx: *mut M3ImportContext, sp: *mut u64, mem: *mut c_void) -> *const c_void {
    let (op, path, len) = (arg_i32(sp, 1), arg_i32(sp, 2) as usize, arg_i32(sp, 3) as usize);
    let (offset, buf, n) = (arg_i64(sp, 4), arg_i32(sp, 5) as u32, arg_i32(sp, 6));
    let m = mem_slice(rt, mem);
    let r = match (m.get(path..path + len).and_then(|p| std::str::from_utf8(p).ok()), host(ctx).folder.as_mut()) {
        (Some(p), Some(f)) => f.request(op, p.to_owned(), offset, buf, n),
        (None, _) => folder::EIO,
        (_, None) => folder::ENOFOLDER,
    };
    ret_i32(sp, r);
    std::ptr::null()
}

unsafe extern "C" fn fs_poll(_: Ptr, ctx: *mut M3ImportContext, sp: *mut u64, _: *mut c_void) -> *const c_void {
    let id = arg_i32(sp, 1);
    ret_i32(sp, host(ctx).folder.as_mut().map_or(folder::ENOFOLDER, |f| f.poll(id)));
    std::ptr::null()
}

unsafe extern "C" fn fs_cancel(_: Ptr, ctx: *mut M3ImportContext, sp: *mut u64, _: *mut c_void) -> *const c_void {
    if let Some(f) = host(ctx).folder.as_mut() {
        f.cancel(arg_i32(sp, 0));
    }
    std::ptr::null()
}

unsafe extern "C" fn fs_changed(_: Ptr, ctx: *mut M3ImportContext, sp: *mut u64, _: *mut c_void) -> *const c_void {
    ret_i32(sp, host(ctx).folder.as_ref().map_or(0, |f| f.changed()));
    std::ptr::null()
}

// ------------------------------------------------------------------------------- MIDI

/// MIDI bytes into USB-MIDI event packets (cable 0; packed CIN | b0 << 8 | b1 << 16 | b2 << 24).
#[derive(Default)]
struct ToPackets {
    status: u8,
    data: Vec<u8>,
    sysex: Vec<u8>,
    in_sysex: bool,
}

impl ToPackets {
    fn pack(cin: u8, b: &[u8]) -> u32 {
        cin as u32 | (b.first().copied().unwrap_or(0) as u32) << 8 | (b.get(1).copied().unwrap_or(0) as u32) << 16
            | (b.get(2).copied().unwrap_or(0) as u32) << 24
    }

    fn byte(&mut self, b: u8, out: &mut VecDeque<u32>) {
        if b >= 0xf8 {
            out.push_back(Self::pack(0xf, &[b]));
            return;
        }
        if b == 0xf0 {
            self.in_sysex = true;
            self.sysex.clear();
            self.sysex.push(b);
            return;
        }
        if self.in_sysex {
            if b < 0x80 {
                self.sysex.push(b);
                if self.sysex.len() == 3 {
                    out.push_back(Self::pack(0x4, &self.sysex));
                    self.sysex.clear();
                }
                return;
            }
            self.in_sysex = false;
            if b == 0xf7 {
                self.sysex.push(b);
                let cin = [0, 0x5, 0x6, 0x7][self.sysex.len()];
                out.push_back(Self::pack(cin, &self.sysex));
                self.sysex.clear();
                return;
            }
        }
        if b >= 0x80 {
            self.status = b;
            self.data.clear();
            match b {
                0xf6 => {
                    out.push_back(Self::pack(0x5, &[b]));
                    self.status = 0;
                }
                0xf1..=0xf3 => {}
                _ if b >= 0xf0 => self.status = 0,
                _ => {}
            }
            return;
        }
        if self.status == 0 {
            return;
        }
        self.data.push(b);
        let need = match self.status {
            0xc0..=0xdf | 0xf1 | 0xf3 => 1,
            _ => 2,
        };
        if self.data.len() == need {
            let mut msg = vec![self.status];
            msg.extend_from_slice(&self.data);
            let cin = match self.status {
                0xf1 | 0xf3 => 0x2,
                0xf2 => 0x3,
                s => s >> 4,
            };
            out.push_back(Self::pack(cin, &msg));
            self.data.clear();
            if self.status >= 0xf0 {
                self.status = 0;
            }
        }
    }
}

/// USB-MIDI packets back into MIDI messages (SysEx whole).
#[derive(Default)]
struct FromPackets {
    sysex: Vec<u8>,
}

impl FromPackets {
    fn packet(&mut self, p: u32, out: &mut Vec<Vec<u8>>) {
        let cin = (p & 0xf) as usize;
        let b = [(p >> 8) as u8, (p >> 16) as u8, (p >> 24) as u8];
        let n = [0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1][cin];
        match cin {
            0x4 => self.sysex.extend_from_slice(&b),
            // the end of a SysEx (or a one-byte system message: CIN 5 outside one)
            0x5..=0x7 if !self.sysex.is_empty() || b[0] == 0xf0 => {
                self.sysex.extend_from_slice(&b[..n]);
                out.push(std::mem::take(&mut self.sysex));
            }
            _ if n > 0 => out.push(b[..n].to_vec()),
            _ => {}
        }
    }
}

// ------------------------------------------------------------------------------- the cart

impl Drop for Rfm1 {
    fn drop(&mut self) {
        if !self.dead && !self.inst.stopped {
            let _ = self.inst.call(F_SHUTDOWN, &[]);
        }
    }
}

/// An .rfm1 firmware on the engine thread.
pub struct Rfm1 {
    bytes: Arc<Vec<u8>>,
    checked: manifest::Checked,
    inst: Instance,
    /// device ms since the cart was made (across power-ons), and since this power-on
    ms: u64,
    local: u64,
    made: u64,
    /// the cart stopped again straight after being powered on: it stays off
    dead: bool,
    power_ons: VecDeque<u64>,
    vel: u8,
    /// keys and buttons that went down since the last tick (a press and release in one ms is a tap)
    down_keys: u32,
    down_buttons: u32,
    to_firmware: ToPackets,
    usb_to_firmware: ToPackets,
    packets: VecDeque<u32>,
    from_firmware: FromPackets,
    usb_out: Vec<Vec<u8>>,
    label_epoch: i32,
    labels: Arc<Vec<Option<String>>>,
}

impl Rfm1 {
    /// The cart of an .rfm1, booted from its saved flash sectors (none: an erased flash).
    pub fn new(bytes: Arc<Vec<u8>>, sectors: &[(u32, Vec<u8>)]) -> Result<Rfm1, String> {
        let checked = manifest::check(&bytes)?;
        let image = (!sectors.is_empty()).then(|| image_of(sectors));
        let inst = Instance::boot(&bytes, &checked, image.as_deref())?;
        let mut cart = Rfm1 {
            bytes,
            checked,
            inst,
            ms: 0,
            local: 0,
            made: 0,
            dead: false,
            power_ons: VecDeque::new(),
            vel: 0,
            down_keys: 0,
            down_buttons: 0,
            to_firmware: ToPackets::default(),
            usb_to_firmware: ToPackets::default(),
            packets: VecDeque::new(),
            from_firmware: FromPackets::default(),
            usb_out: Vec::new(),
            label_epoch: -1,
            labels: Arc::default(),
        };
        cart.read_labels();
        Ok(cart)
    }

    pub fn manifest(&self) -> &manifest::Manifest {
        &self.checked.manifest
    }

    /// The firmware stopped (it exited, rebooted or trapped): power it on again with its flash,
    /// as the device would; if it keeps stopping, it stays off.
    fn power_on_again(&mut self) {
        let flash = {
            self.inst.stopped = false;
            let f = self.inst.flash();
            self.inst.stopped = true;
            f
        };
        while self.power_ons.front().is_some_and(|&t| self.ms - t > 5000) {
            self.power_ons.pop_front();
        }
        self.power_ons.push_back(self.ms);
        if self.power_ons.len() > 3 {
            self.dead = true;
            return;
        }
        match Instance::boot(&self.bytes, &self.checked, (!flash.is_empty()).then_some(&flash[..])) {
            Ok(inst) => {
                self.inst = inst;
                self.local = 0;
                self.made = 0;
                self.label_epoch = -1;
                self.read_labels();
            }
            Err(_) => self.dead = true,
        }
    }

    fn panel_u32(&self, field: usize) -> u32 {
        self.inst.u32_at(self.inst.panel_at(field) as u32)
    }

    fn set_panel_u32(&mut self, field: usize, v: u32) {
        let at = self.inst.panel_at(field);
        if let Some(w) = self.inst.mem().get_mut(at..at + 4) {
            w.copy_from_slice(&v.to_le_bytes());
        }
    }

    fn set_panel_u8(&mut self, field: usize, i: usize, v: u8) {
        let at = self.inst.panel_at(field) + i;
        if let Some(w) = self.inst.mem().get_mut(at) {
            *w = v;
        }
    }

    fn key(&mut self, id: u8, down: bool) {
        if id >= KEY0 {
            let k = (id - KEY0) as usize;
            if k >= NKEYS {
                return;
            }
            let keys = self.panel_u32(P_KEYS);
            if down {
                if self.vel > 0 {
                    self.set_panel_u8(P_KEY_VEL, k, self.vel); // (before the key's bit)
                }
                self.set_panel_u32(P_KEYS, keys | 1 << k);
                self.down_keys |= 1 << k;
            } else {
                self.set_panel_u32(P_KEYS, keys & !(1 << k));
                self.set_panel_u8(P_KEY_LEAN, k, 0);
                if self.down_keys & 1 << k != 0 {
                    let tap = self.panel_u32(P_KEYS_TAP);
                    self.set_panel_u32(P_KEYS_TAP, tap | 1 << k);
                }
            }
        } else {
            let b = id as u32;
            let buttons = self.panel_u32(P_BUTTONS);
            if down {
                self.set_panel_u32(P_BUTTONS, buttons | 1 << b);
                self.down_buttons |= 1 << b;
            } else {
                self.set_panel_u32(P_BUTTONS, buttons & !(1 << b));
                if self.down_buttons & 1 << b != 0 {
                    let tap = self.panel_u32(P_BUTTONS_TAP);
                    self.set_panel_u32(P_BUTTONS_TAP, tap | 1 << b);
                }
            }
        }
    }

    fn flush_midi(&mut self) {
        while let Some(&p) = self.packets.front() {
            match self.inst.call(F_MIDI_IN, &[p as i32]) {
                Ok(0) | Err(_) => break, // (no room: the next ms)
                Ok(_) => {
                    self.packets.pop_front();
                }
            }
        }
        if self.packets.len() > 4096 {
            self.packets.clear(); // (a firmware that takes no MIDI)
        }
    }

    fn take_midi_out(&mut self) {
        for _ in 0..256 {
            let at = self.inst.scratch + BLOCK * 4;
            match self.inst.call(F_MIDI_OUT, &[at as i32]) {
                Ok(0) | Err(_) => break,
                Ok(_) => {
                    let p = self.inst.u32_at(at);
                    self.from_firmware.packet(p, &mut self.usb_out);
                }
            }
        }
        if self.usb_out.len() > 256 {
            self.usb_out.drain(..self.usb_out.len() - 256);
        }
    }

    /// Live labels when the firmware has them (its epoch moved), else its fixed button names.
    fn read_labels(&mut self) {
        let epoch = if self.inst.f[F_LABELS_EPOCH].is_null() { 0 } else { self.inst.call(F_LABELS_EPOCH, &[]).unwrap_or(0) };
        if epoch == self.label_epoch {
            return;
        }
        self.label_epoch = epoch;
        let mut l = vec![None; LABELS];
        for (b, name) in self.inst.button_names.iter().enumerate() {
            l[LABEL_BUTTONS + b] = name.clone();
        }
        if epoch != 0 && !self.inst.f[F_LABEL].is_null() {
            for (i, slot) in l.iter_mut().enumerate() {
                if let Ok(p) = self.inst.call(F_LABEL, &[i as i32]) {
                    if let Some(s) = self.inst.cstr_at(p as u32, 10) {
                        *slot = Some(s);
                    }
                }
            }
        }
        let any = l.iter().any(Option::is_some);
        self.labels = Arc::new(if any { l } else { Vec::new() });
    }
}

// ------------------------------------------------------------------------------- save-states

/// A cart's save-state: "RFM1SNAP", then little-endian u32 version, u64 ms, local and made (its
/// clocks), u32 scratch (its audio buffer), u32 the memory's size, u32 n and n u64 globals, u32 n
/// and n pages (u32 index, 4 KiB) of the memory that are not all zeros.
const SNAP_MAGIC: &[u8; 8] = b"RFM1SNAP";
const SNAP_VERSION: u32 = 1;
const PAGE: usize = 4096;

struct Reader<'a>(&'a [u8]);

impl Reader<'_> {
    fn take(&mut self, n: usize) -> Result<&[u8], String> {
        if self.0.len() < n {
            return Err("the state is cut short".into());
        }
        let (a, b) = self.0.split_at(n);
        self.0 = b;
        Ok(a)
    }
    fn u32(&mut self) -> Result<u32, String> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into().unwrap()))
    }
    fn u64(&mut self) -> Result<u64, String> {
        Ok(u64::from_le_bytes(self.take(8)?.try_into().unwrap()))
    }
}

impl Rfm1 {
    /// The firmware as it runs: its whole memory and globals, and the host's clocks. A Fantasy
    /// CFW keeps none, as on the Move host: its memory is large, its folder's files open, so a
    /// state of it is its flash.
    fn snapshot(&mut self) -> Vec<u8> {
        if self.checked.manifest.fantasy || self.dead || self.inst.stopped {
            return Vec::new();
        }
        let globals = self.inst.globals();
        let mem = self.inst.mem();
        let pages: Vec<usize> = (0..mem.len() / PAGE).filter(|&p| mem[p * PAGE..(p + 1) * PAGE].iter().any(|&b| b != 0)).collect();
        let mut out = Vec::with_capacity(48 + 8 * globals.len() + pages.len() * (PAGE + 4));
        out.extend_from_slice(SNAP_MAGIC);
        out.extend_from_slice(&SNAP_VERSION.to_le_bytes());
        for v in [self.ms, self.local, self.made] {
            out.extend_from_slice(&v.to_le_bytes());
        }
        out.extend_from_slice(&self.inst.scratch.to_le_bytes());
        out.extend_from_slice(&(mem.len() as u32).to_le_bytes());
        out.extend_from_slice(&(globals.len() as u32).to_le_bytes());
        for g in &globals {
            out.extend_from_slice(&g.to_le_bytes());
        }
        out.extend_from_slice(&(pages.len() as u32).to_le_bytes());
        for p in pages {
            out.extend_from_slice(&(p as u32).to_le_bytes());
            out.extend_from_slice(&mem[p * PAGE..(p + 1) * PAGE]);
        }
        out
    }

    /// Back to a snapshot, on this cart just booted (from the flash saved with it).
    fn restore_snapshot(&mut self, state: &[u8]) -> Result<(), String> {
        let mut r = Reader(state);
        if r.take(8)? != SNAP_MAGIC {
            return Err("not a state of an .rfm1".into());
        }
        if r.u32()? != SNAP_VERSION {
            return Err("a state from another version of FM-1Ception".into());
        }
        let (ms, local, made) = (r.u64()?, r.u64()?, r.u64()?);
        let scratch = r.u32()?;
        let size = r.u32()? as usize;
        if size != self.inst.mem().len() {
            return Err("the state is of another build of this firmware (its memory differs)".into());
        }
        let n = r.u32()? as usize;
        let globals = (0..n).map(|_| r.u64()).collect::<Result<Vec<_>, _>>()?;
        let pages = r.u32()? as usize;
        let mut mem = vec![0u8; size];
        for _ in 0..pages {
            let p = r.u32()? as usize;
            let data = r.take(PAGE)?;
            mem.get_mut(p * PAGE..(p + 1) * PAGE).ok_or("the state is damaged")?.copy_from_slice(data);
        }
        self.inst.set_globals(&globals)?;
        self.inst.mem().copy_from_slice(&mem);
        self.inst.scratch = scratch;
        (self.ms, self.local, self.made) = (ms, local, made);
        self.power_ons.clear();
        self.packets.clear();
        self.to_firmware = ToPackets::default();
        self.usb_to_firmware = ToPackets::default();
        self.from_firmware = FromPackets::default();
        self.usb_out.clear();
        self.label_epoch = -1;
        self.read_labels();
        Ok(())
    }
}

/// A flash image from the sectors saved (erased elsewhere).
fn image_of(sectors: &[(u32, Vec<u8>)]) -> Vec<u8> {
    let end = sectors.iter().map(|(at, d)| *at as usize + d.len()).max().unwrap_or(0);
    let mut img = vec![0xff; end];
    for (at, d) in sectors {
        img[*at as usize..*at as usize + d.len()].copy_from_slice(d);
    }
    img
}

const SECTOR: usize = 4096;

impl Cart for Rfm1 {
    fn step(&mut self, audio: &mut Vec<i16>) {
        if self.dead {
            return;
        }
        if self.inst.stopped {
            self.power_on_again();
            if self.dead {
                return;
            }
        }
        self.inst.serve_folder();
        self.flush_midi();
        let ms = self.local as i32;
        let _ = self.inst.call(F_TICK, &[ms]);
        self.down_keys = 0;
        self.down_buttons = 0;
        if self.local % 15 == 0 {
            let _ = self.inst.call(F_FRAME, &[]);
            self.read_labels();
            if self.inst.call(F_HALTED, &[]).unwrap_or(0) != 0 {
                self.inst.stopped = true;
            }
        } else {
            let _ = self.inst.call(F_IDLE, &[]);
        }
        let due = (self.local + 1) * RATE / 1000;
        while self.made + BLOCK as u64 <= due {
            let at = self.inst.scratch;
            if self.inst.call(F_AUDIO, &[at as i32, BLOCK as i32]).is_err() {
                audio.extend(std::iter::repeat(0).take(2 * BLOCK as usize));
            } else {
                let m = self.inst.mem();
                let s = &m[at as usize..at as usize + 4 * BLOCK as usize];
                audio.extend(s.chunks_exact(2).map(|b| i16::from_le_bytes([b[0], b[1]])));
            }
            self.made += BLOCK as u64;
        }
        self.take_midi_out();
        self.local += 1;
        self.ms += 1;
    }

    fn ms(&self) -> u64 {
        self.ms
    }

    fn apply(&mut self, a: &Action) {
        if self.inst.stopped {
            return;
        }
        match *a {
            Action::Key { id, down } => self.key(id, down),
            Action::Enc { enc, clicks } if (enc as usize) < 7 => {
                let at = self.inst.panel_at(P_ENC) + 4 * enc as usize;
                if let Some(w) = self.inst.mem().get_mut(at..at + 4) {
                    let v = i32::from_le_bytes([w[0], w[1], w[2], w[3]]).saturating_add(clicks);
                    w.copy_from_slice(&v.to_le_bytes());
                }
            }
            Action::KeyVel { vel } => self.vel = vel.min(127),
            Action::Pressure { id, vel } if id >= KEY0 && ((id - KEY0) as usize) < NKEYS => {
                self.set_panel_u8(P_KEY_LEAN, (id - KEY0) as usize, (vel.min(127) as u32 * 100 / 127) as u8);
            }
            Action::Adc { ch: 4, value } => self.set_panel_u32(P_MASTER, value.min(1023) as u32),
            Action::Midi { b } => self.to_firmware.byte(b, &mut self.packets),
            _ => {}
        }
    }

    fn view(&mut self, lcd: &mut [u16], leds: &mut [f32; 41]) {
        let (screen, led) = (self.inst.panel_at(P_LCD), self.inst.panel_at(P_LED));
        let m = self.inst.mem();
        if let Some(px) = m.get(screen..screen + 2 * W * W) {
            for (o, p) in lcd.iter_mut().zip(px.chunks_exact(2)) {
                *o = u16::from_be_bytes([p[0], p[1]]);
            }
        }
        *leds = [0.0; 41];
        if let Some(l) = m.get(led..led + 44) {
            for col in 0..11 {
                for line in 0..4 {
                    let id = KEYMAP[line + 1][col];
                    if id >= 0 {
                        leds[id as usize] = l[col * 4 + line] as f32 / 255.0 * LED_FULL;
                    }
                }
            }
        }
    }

    fn halted(&self) -> bool {
        self.dead
    }

    fn sectors(&mut self) -> Sectors {
        let flash = self.inst.flash();
        // (the project keeps an FM-1's 1 MB of flash; a Fantasy CFW's larger flash keeps its first MB)
        let n = flash.len().min(fm1_soc::FLASH_SIZE) / SECTOR * SECTOR;
        (0..n / SECTOR)
            .filter(|s| flash[s * SECTOR..(s + 1) * SECTOR].iter().any(|&b| b != 0xff))
            .map(|s| ((s * SECTOR) as u32, flash[s * SECTOR..(s + 1) * SECTOR].to_vec()))
            .collect()
    }

    fn usb_in(&mut self, msg: &[u8]) {
        for &b in msg {
            self.usb_to_firmware.byte(b, &mut self.packets);
        }
    }

    fn usb_out(&mut self) -> Vec<Vec<u8>> {
        std::mem::take(&mut self.usb_out)
    }

    fn labels(&self) -> Arc<Vec<Option<String>>> {
        self.labels.clone()
    }

    fn save_state(&mut self) -> Vec<u8> {
        self.snapshot()
    }

    fn restore_state(&mut self, state: &[u8]) -> Result<(), String> {
        self.restore_snapshot(state)
    }
}

/// The engine thread's cart loader: an .rfm1 runs here; anything else is not a cart.
pub fn load(pkg: &[u8], sectors: &[(u32, Vec<u8>)]) -> Option<Result<Box<dyn Cart>, String>> {
    if !wasm::is_wasm(pkg) {
        return None;
    }
    Some(Rfm1::new(Arc::new(pkg.to_vec()), sectors).map(|c| Box::new(c) as Box<dyn Cart>))
}

/// What the library shows of an .rfm1 without running it: its manifest, or why it cannot run.
pub fn probe(pkg: &[u8]) -> Result<manifest::Checked, String> {
    manifest::check(pkg)
}

/// A fresh boot of an .rfm1 (an erased flash), run flat out with no audio taken: its screen when
/// its clock reaches each of `at_ms` (ascending). Fewer if it stops (or `limit` runs out) after the
/// first.
pub fn screenshots(pkg: &[u8], at_ms: &[u32], limit: std::time::Duration) -> Result<Vec<Vec<u16>>, String> {
    let mut cart = Rfm1::new(Arc::new(pkg.to_vec()), &[])?;
    let t0 = std::time::Instant::now();
    let (mut shots, mut audio, mut leds) = (Vec::with_capacity(at_ms.len()), Vec::new(), [0.0; 41]);
    for &at in at_ms {
        while cart.ms() < at as u64 {
            cart.step(&mut audio);
            audio.clear();
            let stopped = if cart.halted() {
                Some("the firmware stopped")
            } else if t0.elapsed() > limit {
                Some("the firmware ran too slowly to capture")
            } else {
                None
            };
            if let Some(why) = stopped {
                return if shots.is_empty() { Err(why.into()) } else { Ok(shots) };
            }
        }
        let mut lcd = vec![0u16; 240 * 240];
        cart.view(&mut lcd, &mut leds);
        shots.push(lcd);
    }
    Ok(shots)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn midi_bytes_become_usb_midi_packets_and_back() {
        let mut to = ToPackets::default();
        let mut q = VecDeque::new();
        for b in [0x90, 60, 100, 62, 90, 0xc0, 5, 0xf8, 0xf0, 1, 2, 3, 4, 0xf7] {
            to.byte(b, &mut q);
        }
        let p: Vec<u32> = q.into_iter().collect();
        assert_eq!(p[0], 0x9 | 0x90 << 8 | 60 << 16 | 100 << 24);
        assert_eq!(p[1], 0x9 | 0x90 << 8 | 62 << 16 | 90 << 24, "running status");
        assert_eq!(p[2], 0xc | 0xc0 << 8 | 5 << 16);
        assert_eq!(p[3], 0xf | 0xf8 << 8);
        assert_eq!(p[4], 0x4 | 0xf0 << 8 | 1 << 16 | 2 << 24);
        assert_eq!(p[5], 0x7 | 3 << 8 | 4 << 16 | 0xf7 << 24, "three bytes end it: CIN 7");
        let mut back = FromPackets::default();
        let mut out = Vec::new();
        for x in &p {
            back.packet(*x, &mut out);
        }
        assert_eq!(out[0], vec![0x90, 60, 100]);
        assert_eq!(out[2], vec![0xc0, 5]);
        assert_eq!(out[4], vec![0xf0, 1, 2, 3, 4, 0xf7]);
    }

    /// FM1C_TEST_RFM1=path/to.rfm1 cargo test --release rfm1 -- --nocapture
    #[test]
    fn an_rfm1_boots_draws_and_plays() {
        let Some(path) = std::env::var_os("FM1C_TEST_RFM1") else { return eprintln!("(set FM1C_TEST_RFM1)") };
        let bytes = std::fs::read(&path).unwrap();
        let t = std::time::Instant::now();
        let mut cart = Rfm1::new(Arc::new(bytes), &[]).unwrap();
        eprintln!("{} {} booted in {:?}", cart.manifest().name, cart.manifest().version, t.elapsed());
        let mut audio = Vec::new();
        let t = std::time::Instant::now();
        for _ in 0..3000 {
            cart.step(&mut audio);
        }
        let took = t.elapsed();
        cart.apply(&Action::Midi { b: 0x90 });
        cart.apply(&Action::Midi { b: 60 });
        cart.apply(&Action::Midi { b: 110 });
        let quiet = audio.len();
        for _ in 0..1000 {
            cart.step(&mut audio);
        }
        let (mut lcd, mut leds) = (vec![0u16; W * W], [0.0f32; 41]);
        cart.view(&mut lcd, &mut leds);
        let lit = lcd.iter().filter(|&&p| p != 0).count();
        let loud = audio[quiet..].iter().map(|s| s.unsigned_abs()).max().unwrap_or(0);
        eprintln!("3 s in {took:?} ({:.1}x real time); screen {lit} px lit; a note's peak {loud}; labels {:?}",
                  3.0 / took.as_secs_f64(), cart.labels());
        assert_eq!(audio.len(), 2 * (176_400 / 128 * 128), "4 s of 44.1 kHz in whole blocks");
        assert!(lit > 100, "the screen shows something");
        assert!(!cart.halted());
    }
}
