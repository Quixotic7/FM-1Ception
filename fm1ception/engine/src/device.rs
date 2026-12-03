//! USB-MIDI flash to a physical FM-1 (FM-1CeptionBridge). Runs installs on a worker thread.

use std::ffi::{c_char, CStr, CString};
use std::sync::atomic::{AtomicBool, AtomicPtr, Ordering};
use std::thread;

use fm1_bridge::{
    self, editor_link, find_device, install_pkg, load_pkg, mirror_host, screen_out, bigscreen, Timing, BRIDGE_IDENTITY,
};

static SHRUB_ENGINE: AtomicPtr<crate::Fm1e> = AtomicPtr::new(std::ptr::null_mut());

static BUSY: AtomicBool = AtomicBool::new(false);

#[repr(C)]
pub struct Fm1dProbe {
    pub found: u8,
    pub bridge: u8,
    pub loader: u8,
    pub identity: [u8; 64],
    pub port: [u8; 128],
    pub error: [u8; 256],
}

fn write_str(dst: &mut [u8], s: &str) {
    let b = s.as_bytes();
    let n = b.len().min(dst.len().saturating_sub(1));
    dst[..n].copy_from_slice(&b[..n]);
    if n < dst.len() {
        dst[n] = 0;
    }
}

#[no_mangle]
pub extern "C" fn fm1d_busy() -> bool {
    BUSY.load(Ordering::Acquire)
}

/// Build id for Attached FM-1 (changes when engine Rust is rebuilt).
#[no_mangle]
pub extern "C" fn fm1d_engine_build_id() -> *const c_char {
    static ID: &[u8] = b"fm1d-20251130-fast-ota+bridge-loader\0";
    ID.as_ptr() as *const c_char
}

#[no_mangle]
pub extern "C" fn fm1d_probe(out: *mut Fm1dProbe) -> bool {
    editor_link::stop();
    mirror_host::mirror_stop();
    screen_out::suspend();
    std::thread::sleep(std::time::Duration::from_millis(120));
    let out = unsafe { &mut *out };
    *out = Fm1dProbe {
        found: 0,
        bridge: 0,
        loader: 0,
        identity: [0; 64],
        port: [0; 128],
        error: [0; 256],
    };
    let t = Timing::default();
    let found = match find_device(&t, |_| true) {
        Ok(Some((port, _, kind))) => {
            out.found = 1;
            out.bridge = kind.bridge as u8;
            out.loader = kind.loader as u8;
            write_str(&mut out.identity, &kind.identity);
            write_str(&mut out.port, &port);
            true
        }
        Ok(None) => {
            write_str(&mut out.error, "No FM-1 on USB-MIDI. Plug in USB, power on, close other MIDI apps.");
            false
        }
        Err(e) => {
            write_str(&mut out.error, &e.0);
            false
        }
    };
    screen_out::release();
    found
}

pub type Fm1dProgressCb = extern "C" fn(*mut std::ffi::c_void, f32);
pub type Fm1dStatusCb = extern "C" fn(*mut std::ffi::c_void, *const c_char);
pub type Fm1dDoneCb = extern "C" fn(*mut std::ffi::c_void, i32, *const c_char);

pub type Fm1dMirrorPixelsCb = extern "C" fn(*mut std::ffi::c_void, *const u16, u32, u32);
pub type Fm1dMirrorTextCb = extern "C" fn(*mut std::ffi::c_void, *const c_char);

#[no_mangle]
pub extern "C" fn fm1d_mirror_active() -> bool {
    mirror_host::mirror_running()
}

#[no_mangle]
pub extern "C" fn fm1d_mirror_stop() {
    mirror_host::mirror_stop();
}

#[no_mangle]
pub extern "C" fn fm1d_mirror_start(
    port: *const c_char,
    user: *mut std::ffi::c_void,
    on_pixels: Fm1dMirrorPixelsCb,
    on_caption: Fm1dMirrorTextCb,
    on_preset: Fm1dMirrorTextCb,
) -> bool {
    if port.is_null() || BUSY.load(Ordering::Acquire) || mirror_host::mirror_running() {
        return false;
    }
    let Ok(port) = unsafe { CStr::from_ptr(port) }.to_str() else {
        return false;
    };
    let user_addr = user as usize;
    let pixels = move |px: &[u16]| {
        on_pixels(
            user_addr as *mut std::ffi::c_void,
            px.as_ptr(),
            bigscreen::WIDTH as u32,
            bigscreen::HEIGHT as u32,
        );
    };
    let caption = move |s: &str| {
        if let Ok(c) = CString::new(s) {
            on_caption(user_addr as *mut std::ffi::c_void, c.as_ptr());
        }
    };
    let preset = move |s: &str| {
        if let Ok(c) = CString::new(s) {
            on_preset(user_addr as *mut std::ffi::c_void, c.as_ptr());
        }
    };
    mirror_host::mirror_start(
        port,
        port,
        mirror_host::MirrorCallbacks {
            on_pixels: Some(Box::new(pixels)),
            on_caption: Some(Box::new(caption)),
            on_preset: Some(Box::new(preset)),
        },
    )
    .is_ok()
}

#[no_mangle]
pub extern "C" fn fm1d_install(
    pkg_path: *const c_char,
    bridge_only: u8,
    allow_overwrite: u8,
    progress: Fm1dProgressCb,
    status: Fm1dStatusCb,
    done: Fm1dDoneCb,
    user: *mut std::ffi::c_void,
) -> bool {
    if pkg_path.is_null() || BUSY.swap(true, Ordering::AcqRel) {
        return false;
    }
    editor_link::stop();
    mirror_host::mirror_stop();
    screen_out::suspend();
    // The engine threads run the guest flat-out on the performance cores. Hold them so the
    // USB-MIDI update has the machine, and so they are not still talking when the unit reboots
    // into its loader.
    super::engine::hold(true);
    // Let the mirror thread release CoreMIDI before we open the port for M-UPGRADE.
    std::thread::sleep(std::time::Duration::from_millis(600));
    let Ok(path) = (unsafe { CStr::from_ptr(pkg_path) }).to_str() else {
        super::engine::hold(false);
        BUSY.store(false, Ordering::Release);
        screen_out::release();
        return false;
    };
    let path = path.to_string();
    let user_addr = user as usize;
    thread::spawn(move || {
        let user = user_addr as *mut std::ffi::c_void;
        let say = |s: &str| {
            if let Ok(c) = CString::new(s) {
                status(user, c.as_ptr());
            }
        };
        let result = (|| -> Result<String, fm1_bridge::InstallError> {
            let pkg = load_pkg(&path)?;
            if bridge_only != 0 && pkg.identity != BRIDGE_IDENTITY {
                return Err(fm1_bridge::InstallError(format!("expected {BRIDGE_IDENTITY}, got {}", pkg.identity)));
            }
            let t = Timing::default();
            install_pkg(&pkg, &t, allow_overwrite != 0, |line| say(line), |p| progress(user, p))
        })();
        super::engine::hold(false);
        BUSY.store(false, Ordering::Release);
        screen_out::release();
        match result {
            Ok(id) => {
                let msg = format!("Installed {id}");
                let c = CString::new(msg).unwrap_or_default();
                done(user, 1, c.as_ptr());
            }
            Err(e) => {
                let c = CString::new(e.0).unwrap_or_default();
                done(user, 0, c.as_ptr());
            }
        }
    });
    true
}

#[no_mangle]
pub extern "C" fn fm1d_screen_bind(port: *const c_char, is_bridge: i32) {
    if port.is_null() {
        return;
    }
    if let Ok(port) = unsafe { CStr::from_ptr(port) }.to_str() {
        if !port.is_empty() {
            screen_out::bind_kind(port, is_bridge != 0);
        }
    }
}

/// `Fm1dGuestMode`: 0 = none, 1 = other firmware, 2 = SHRUB.
#[no_mangle]
pub extern "C" fn fm1d_screen_guest_mode(mode: i32) {
    let m = match mode {
        1 => screen_out::GUEST_OTHER,
        2 => screen_out::GUEST_SHRUB,
        _ => screen_out::GUEST_NONE,
    };
    screen_out::set_guest_mode(m);
}

/// 1 when the engine on screen is SHRUB. The Bridge still gets that picture. A SHRUB unit is let go.
#[no_mangle]
pub extern "C" fn fm1d_screen_guest_shrub(on: i32) {
    screen_out::set_guest_shrub(on != 0);
}

/// Ception ABORT to `port`, then drop it. A SHRUB unit left in remote mode draws itself again.
#[no_mangle]
pub extern "C" fn fm1d_screen_abort(port: *const c_char) {
    if port.is_null() {
        return;
    }
    if let Ok(port) = unsafe { CStr::from_ptr(port) }.to_str() {
        screen_out::abort_unit(port);
    }
}

#[no_mangle]
pub extern "C" fn fm1d_screen_frame(rgb565: *const u16, w: u32, h: u32) {
    if rgb565.is_null() || w != bigscreen::WIDTH as u32 || h != bigscreen::HEIGHT as u32 {
        return;
    }
    let n = bigscreen::WIDTH * bigscreen::HEIGHT;
    let px = unsafe { std::slice::from_raw_parts(rgb565, n) };
    screen_out::push_frame(px);
}

#[no_mangle]
pub extern "C" fn fm1d_screen_leds(fractions: *const f32, n: u32) {
    if fractions.is_null() || n == 0 {
        screen_out::push_leds(&[]);
        return;
    }
    let s = unsafe { std::slice::from_raw_parts(fractions, n as usize) };
    screen_out::push_leds(s);
}

#[no_mangle]
pub extern "C" fn fm1d_screen_maintain() {
    if BUSY.load(Ordering::Acquire) {
        return;
    }
    screen_out::maintain();
}

#[repr(C)]
pub struct Fm1dPanelEvent {
    pub kind: u8,
    pub id: u8,
    pub value: i16,
}

#[no_mangle]
pub extern "C" fn fm1d_panel_poll(out: *mut Fm1dPanelEvent) -> i32 {
    let Some(ev) = screen_out::poll_panel() else {
        return 0;
    };
    if !out.is_null() {
        unsafe {
            (*out).kind = ev.kind;
            (*out).id = ev.id;
            (*out).value = ev.value;
        }
    }
    1
}

pub type Fm1dShrubFn = extern "C" fn(*mut std::ffi::c_void, i32, *const c_char);

/// The engine whose Shrub should be mirrored onto the unit. Null until one is running.
#[no_mangle]
pub extern "C" fn fm1d_shrub_set_engine(engine: *mut std::ffi::c_void) {
    SHRUB_ENGINE.store(engine as *mut crate::Fm1e, Ordering::Release);
}

#[no_mangle]
pub extern "C" fn fm1d_shrub_stop() {
    editor_link::stop();
}

/// Editor link (HELLO, then WATCH 1). The screen is not part of it. `on_status` runs on the link thread.
#[no_mangle]
pub extern "C" fn fm1d_shrub_start(
    port: *const c_char,
    identity: *const c_char,
    user: *mut std::ffi::c_void,
    on_status: Fm1dShrubFn,
) -> bool {
    if port.is_null() {
        return false;
    }
    let Ok(port) = (unsafe { CStr::from_ptr(port) }).to_str() else {
        return false;
    };
    let identity = if identity.is_null() {
        ""
    } else {
        unsafe { CStr::from_ptr(identity) }.to_str().unwrap_or("")
    };
    let port = port.to_string();
    let identity = identity.to_string();
    let user_addr = user as usize;
    mirror_host::mirror_stop();
    editor_link::start(
        &port,
        &identity,
        editor_link::EngineEnd {
            token: Box::new(|| SHRUB_ENGINE.load(Ordering::Acquire) as usize),
            send: Box::new(|msg| crate::editor_send(SHRUB_ENGINE.load(Ordering::Acquire), msg)),
            take: Box::new(|| crate::editor_take(SHRUB_ENGINE.load(Ordering::Acquire))),
            clear: Box::new(|| crate::editor_clear(SHRUB_ENGINE.load(Ordering::Acquire))),
        },
        Box::new(move |ok, text| {
            if let Ok(c) = CString::new(text) {
                on_status(user_addr as *mut std::ffi::c_void, if ok { 1 } else { 0 }, c.as_ptr());
            }
        }),
    )
}