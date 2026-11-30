//! On-flash Ception vault (`CPBR`). Offsets are FM-1 flash chip bytes.

/// First sector of the vault (VM region; does not overlap stock staging at 0x0E4000+).
pub const VAULT_BASE: u32 = 0x093_000;
pub const VAULT_SECTORS: u32 = 32; // 128 KiB
pub const VAULT_END: u32 = VAULT_BASE + VAULT_SECTORS * 4096;

pub const MAGIC: &[u8; 4] = b"CPBR";
pub const VERSION: u8 = 1;

pub const HDR_SIZE: usize = 64;
pub const SESSION_OFF: usize = 64;
pub const SESSION_SIZE: usize = 64;
pub const BRIDGE_PKG_OFF: usize = 128;
/// Max stored Bridge `.fwsc` (LZ4); must fit under `VAULT_SECTORS`.
pub const BRIDGE_PKG_MAX: usize = 96 * 1024;
pub const GUEST_META_OFF: usize = BRIDGE_PKG_OFF + BRIDGE_PKG_MAX;
pub const GUEST_META_SIZE: usize = 256;

#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RestorePolicy {
    /// Power cycle stays on guest until USB restore (default for performances).
    StickyGuest = 0,
    /// After cold boot, run staged restore loader → Bridge (phase 3; needs hardware proof).
    ColdBootHome = 1,
    /// FM-1Ception restores Bridge on first USB attach after guest boot.
    UsbHome = 2,
}

#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SessionState {
    Idle = 0,
    GuestActive = 1,
    RestorePending = 2,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct VaultHeader {
    pub version: u8,
    pub policy: RestorePolicy,
    pub bridge_pkg_len: u32,
    pub bridge_pkg_crc: u16,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Session {
    pub state: SessionState,
    pub guest_identity: String,
    pub guest_pkg_crc: u16,
    pub soft_boot_count: u32,
}

impl VaultHeader {
    pub fn encode(&self) -> [u8; HDR_SIZE] {
        let mut b = [0u8; HDR_SIZE];
        b[0..4].copy_from_slice(MAGIC);
        b[4] = self.version;
        b[5] = self.policy as u8;
        b[8..12].copy_from_slice(&self.bridge_pkg_len.to_le_bytes());
        b[12..14].copy_from_slice(&self.bridge_pkg_crc.to_le_bytes());
        let crc = crate::protocol::crc16(&b[0..14]);
        b[14..16].copy_from_slice(&crc.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < HDR_SIZE || &b[0..4] != MAGIC {
            return None;
        }
        let crc = u16::from_le_bytes([b[14], b[15]]);
        if crate::protocol::crc16(&b[0..14]) != crc {
            return None;
        }
        Some(VaultHeader {
            version: b[4],
            policy: match b[5] {
                1 => RestorePolicy::ColdBootHome,
                2 => RestorePolicy::UsbHome,
                _ => RestorePolicy::StickyGuest,
            },
            bridge_pkg_len: u32::from_le_bytes([b[8], b[9], b[10], b[11]]),
            bridge_pkg_crc: u16::from_le_bytes([b[12], b[13]]),
        })
    }
}