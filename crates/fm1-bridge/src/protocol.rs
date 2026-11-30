//! USB-MIDI protocols: stock M-UPGRADE (`F0 22 24 35 …`) and Ception Bridge (`F0 7D 43 42 …`).

/// Package identity when Bridge is the running application (`FM-1CeptionBridge` firmware).
pub const BRIDGE_IDENTITY: &str = "FM-1_902";
pub const BRIDGE_USB_NAME: &str = "FM-1CeptionBridge";

/// Never send by hand — mask-ROM download mode (`docs/recon.md`).
pub const SYSEX_DOWNLOAD_DANGER: [u8; 6] = [0xf0, 0x22, 0x24, 0x35, 0x7d, 0xf7];

pub const SYSEX_UPGRADE: [u8; 6] = [0xf0, 0x22, 0x24, 0x35, 0x7f, 0xf7];

pub const CMD_QUERY: u8 = 0x11;
pub const CMD_READ: u8 = 0x30;

pub const STEP1_DONE: u32 = 0xe000_0000;
pub const STEP2_DONE: u32 = 0xf000_0000;
pub const SUCCESS: &[u8] = b"success\0";

/// Ception Bridge manufacturer block: `F0 7D 43 42` (+ opcode payload + `F7`).
pub const CEPTION_MANUFACTURER: [u8; 4] = [0x7d, 0x43, 0x42, 0x01];

#[repr(u8)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CeptionOp {
    Hello = 0x01,
    GetSession = 0x02,
    SetPolicy = 0x03,
    StageGuest = 0x10,
    CommitSoftBoot = 0x11,
    Abort = 0x12,
    PanelEvent = 0x20,
    RestoreBridge = 0x30,
}

pub fn crc16(bytes: &[u8]) -> u16 {
    let mut crc = 0u16;
    for &b in bytes {
        crc ^= (b as u16) << 8;
        for _ in 0..8 {
            crc = if crc & 0x8000 != 0 { (crc << 1) ^ 0x1021 } else { crc << 1 };
        }
    }
    crc
}

/// M-UPGRADE 7-bit packing (`spec/08` / Shrub `installer.js`).
pub fn pack7(bytes: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    let mut acc = 0u32;
    let mut bits = 0u32;
    for &b in bytes {
        acc |= (b as u32) << bits;
        bits += 8;
        while bits >= 7 {
            out.push((acc & 0x7f) as u8);
            acc >>= 7;
            bits -= 7;
        }
    }
    if bits > 0 {
        out.push((acc & 0x7f) as u8);
    }
    out
}

pub fn unpack7(wire: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    let mut acc = 0u32;
    let mut bits = 0u32;
    for &b in wire {
        acc |= ((b & 0x7f) as u32) << bits;
        bits += 7;
        if bits >= 8 {
            out.push((acc & 0xff) as u8);
            acc >>= 8;
            bits -= 8;
        }
    }
    out
}

/// `F0`, packed `00 59 cmd len24 body ~sum`, `F7`.
pub fn mupgrade_frame(cmd: u8, body: &[u8]) -> Vec<u8> {
    let n = body.len();
    let mut sum = 0u32;
    for &b in body {
        sum += b as u32;
    }
    let mut inner = vec![0x00, 0x59, cmd, (n & 0xff) as u8, ((n >> 8) & 0xff) as u8, ((n >> 16) & 0xff) as u8];
    inner.extend_from_slice(body);
    inner.push(!(sum as u8));
    let mut msg = vec![0xf0];
    msg.extend(pack7(&inner));
    msg.push(0xf7);
    msg
}

pub fn decode_mupgrade(msg: &[u8]) -> Option<Vec<u8>> {
    if msg.len() < 3 || msg[0] != 0xf0 || msg[msg.len() - 1] != 0xf7 {
        return None;
    }
    let m = unpack7(&msg[1..msg.len() - 1]);
    if m.len() < 7 || m[0] != 0x00 || m[1] != 0x59 {
        return None;
    }
    Some(m)
}

pub fn identity_from_query(msg: &[u8]) -> Option<String> {
    let d = decode_mupgrade(msg)?;
    // Stock replies are 34 bytes (27-byte identity). A guest loader may not pad the same way.
    if d.len() < 8 || d.len() > 80 || d[2] != CMD_QUERY {
        return None;
    }
    let s: String = d[6..d.len() - 1].iter().map(|&c| c as char).collect();
    let s = s.trim_end_matches('\0').to_string();
    if s.is_empty() { None } else { Some(s) }
}

/// `F0 7D 43 42 01 <op> <len16le> <payload…> <crc16le> F7`
pub fn ception_frame(op: CeptionOp, payload: &[u8]) -> Vec<u8> {
    let mut body = CEPTION_MANUFACTURER.to_vec();
    body.push(op as u8);
    let n = payload.len() as u16;
    body.extend_from_slice(&n.to_le_bytes());
    body.extend_from_slice(payload);
    let crc = crc16(&body);
    body.extend_from_slice(&crc.to_le_bytes());
    let mut msg = vec![0xf0];
    msg.extend_from_slice(&body);
    msg.push(0xf7);
    msg
}

pub fn decode_ception(msg: &[u8]) -> Option<(CeptionOp, Vec<u8>)> {
    if msg.len() < 8 || msg[0] != 0xf0 || msg[msg.len() - 1] != 0xf7 {
        return None;
    }
    let body = &msg[1..msg.len() - 1];
    if body.len() < CEPTION_MANUFACTURER.len() + 3 + 2 {
        return None;
    }
    if body[0..4] != CEPTION_MANUFACTURER {
        return None;
    }
    let op = match body[4] {
        0x01 => CeptionOp::Hello,
        0x02 => CeptionOp::GetSession,
        0x03 => CeptionOp::SetPolicy,
        0x10 => CeptionOp::StageGuest,
        0x11 => CeptionOp::CommitSoftBoot,
        0x12 => CeptionOp::Abort,
        0x20 => CeptionOp::PanelEvent,
        0x30 => CeptionOp::RestoreBridge,
        _ => return None,
    };
    let n = u16::from_le_bytes([body[5], body[6]]) as usize;
    let payload_end = 7 + n;
    if body.len() < payload_end + 2 {
        return None;
    }
    let crc = u16::from_le_bytes([body[payload_end], body[payload_end + 1]]);
    if crc16(&body[..payload_end]) != crc {
        return None;
    }
    Some((op, body[7..payload_end].to_vec()))
}

/// Port name heuristic for FM-1 USB-MIDI (Shrub installer).
pub fn port_looks_like_fm1(name: &str) -> bool {
    let n = name.to_ascii_lowercase();
    ["fm-1", "m-vave", "sinco", "composite", "usb-midi", "ota", "ception", "felucca"]
        .iter()
        .any(|p| n.contains(p))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip_pack7() {
        let raw = (0u8..200).collect::<Vec<_>>();
        assert_eq!(unpack7(&pack7(&raw)), raw);
    }

    /// Device `fetch()` validates host READ replies (upd.c).
    #[test]
    fn mupgrade_read_response_csum_large() {
        let req = [0u8, 0, 0, 0, 0, 0, 2, 0];
        let data = vec![0xabu8; 512];
        let mut body = req.to_vec();
        body.extend(&data);
        let frame = mupgrade_frame(CMD_READ, &body);
        let d = decode_mupgrade(&frame).unwrap();
        let len = 512usize;
        assert_eq!(d.len(), len + 15);
        assert_eq!(d[2], CMD_READ);
        let bl = d[3] as u32 | ((d[4] as u32) << 8) | ((d[5] as u32) << 16);
        assert_eq!(bl, (len + 8) as u32);
        let mut sum = 0u32;
        for i in 0..len + 8 {
            sum += d[6 + i] as u32;
        }
        assert_eq!(d[6 + len + 8], !(sum as u8));
        for i in 0..8 {
            assert_eq!(d[6 + i], req[i]);
        }
    }

    #[test]
    fn mupgrade_query_frame() {
        let f = mupgrade_frame(CMD_QUERY, &[]);
        assert_eq!(f[0], 0xf0);
        assert_eq!(f[f.len() - 1], 0xf7);
        let d = decode_mupgrade(&f).unwrap();
        assert_eq!(d[2], CMD_QUERY);
    }

    #[test]
    fn ception_hello() {
        let f = ception_frame(CeptionOp::Hello, &[1, 0]);
        let (op, pl) = decode_ception(&f).unwrap();
        assert_eq!(op, CeptionOp::Hello);
        assert_eq!(pl, &[1, 0]);
    }
}