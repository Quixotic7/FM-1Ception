//! FM-1CeptionBridge — shared host protocol (`docs/FM-1CeptionBridge.md`).
//!
//! Vault layout, Ception SysEx framing, device identity, and the M-UPGRADE installer
//! used by `fm1-device` and (later) the FM-1Ception plugin Device panel.

pub mod bigscreen;
pub mod editor_link;
pub mod mirror_host;
pub mod protocol;
pub mod screen_out;
pub mod screen_reader;
pub mod upgrade;
pub mod vault;

pub use protocol::{BRIDGE_IDENTITY, BRIDGE_USB_NAME, CeptionOp, SYSEX_DOWNLOAD_DANGER};
pub use protocol::{ception_frame, decode_ception, mupgrade_frame};
pub use upgrade::{
    DeviceKind, InstallError, Timing, confirm, find_device, install_pkg, load_pkg, probe, sniff_upgrade,
};
pub use vault::*;