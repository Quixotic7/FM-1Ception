//! FM-1 Big Screen (`F0 7D 'F' 'S'`) — host side (fm1-mirror / SHRUB `bigscreen.c`).

pub const ID: [u8; 4] = [0x7d, b'F', b'S', 0];
pub const WIDTH: usize = 240;
pub const HEIGHT: usize = 240;

pub const HELLO_CONTINUE: u8 = 0;
pub const HELLO_RESTART: u8 = 1;
pub const HELLO_NAME: u8 = 2;

#[derive(Clone, Default)]
pub struct FrameBuffer {
    pub pixels: Vec<u16>,
}

impl FrameBuffer {
    pub fn new() -> Self {
        Self { pixels: vec![0; WIDTH * HEIGHT] }
    }

    /// Apply one row fragment SysEx (full `F0 … F7` message).
    pub fn apply_sysex(&mut self, msg: &[u8]) -> Option<PresetName> {
        if msg.len() < 12 || msg[0] != 0xf0 || msg[msg.len() - 1] != 0xf7 {
            return None;
        }
        if msg[1..5] != [0x7d, b'F', b'S', 1] {
            if msg.len() >= 6 && msg[1..5] == [0x7d, b'F', b'S', HELLO_NAME] {
                let text = String::from_utf8_lossy(&msg[5..msg.len() - 1]).into_owned();
                return Some(PresetName(text));
            }
            return None;
        }
        let y = msg[5] as usize | ((msg[6] as usize) << 7);
        let x0 = msg[7] as usize | ((msg[8] as usize) << 7);
        if y >= HEIGHT {
            return None;
        }
        let mut x = x0;
        let mut k = 9usize;
        while k + 4 <= msg.len() - 1 {
            let run = msg[k] as usize;
            if run == 0 {
                break;
            }
            let c = msg[k + 1] as u16 | ((msg[k + 2] as u16) << 7) | ((msg[k + 3] as u16 & 0x7) << 14);
            for _ in 0..run {
                if x < WIDTH {
                    self.pixels[y * WIDTH + x] = c;
                    x += 1;
                }
            }
            k += 4;
        }
        None
    }

    /// One Big Screen row fragment, same packing as Shrub `row_out` (`what = 1`).
    /// `x0` is the first pixel's column. Message stays under 300 bytes (Bridge USB SysEx cap).
    pub fn encode_span(y: usize, x0: usize, px: &[u16]) -> Vec<u8> {
        let mut msg = vec![
            0xf0,
            0x7d,
            b'F',
            b'S',
            1,
            (y & 127) as u8,
            ((y >> 7) & 127) as u8,
            (x0 & 127) as u8,
            ((x0 >> 7) & 127) as u8,
        ];
        let mut i = 0;
        while i < px.len() {
            if msg.len() + 5 > 300 {
                break;
            }
            let c = px[i];
            let mut run = 1usize;
            while i + run < px.len() && run < 127 && px[i + run] == c && msg.len() + 5 <= 300 {
                run += 1;
            }
            msg.push(run as u8);
            msg.push((c & 127) as u8);
            msg.push(((c >> 7) & 127) as u8);
            msg.push((c >> 14) as u8);
            i += run;
        }
        msg.push(0xf7);
        msg
    }

    /// Split a full row into spans that fit one SysEx each. Each item is `(x, message)`.
    pub fn encode_row(y: usize, row: &[u16]) -> Vec<(usize, Vec<u8>)> {
        let mut out = Vec::new();
        let mut x = 0;
        while x < row.len() {
            let msg = Self::encode_span(y, x, &row[x..]);
            let mut consumed = 0usize;
            let mut k = 9usize;
            while k + 4 <= msg.len().saturating_sub(1) {
                let run = msg[k] as usize;
                if run == 0 {
                    break;
                }
                consumed += run;
                k += 4;
            }
            if consumed == 0 {
                break;
            }
            out.push((x, msg));
            x += consumed;
        }
        out
    }

    pub fn hello_frame(restart: bool) -> [u8; 6] {
        [0xf0, 0x7d, b'F', b'S', if restart { 1 } else { 0 }, 0xf7]
    }

    /// Remote panel: button `id` (0..13), `down` 0/1 (`bigscreen.c` what=7).
    pub fn remote_button(id: u8, down: bool) -> [u8; 8] {
        [0xf0, 0x7d, b'F', b'S', 7, id, down as u8, 0xf7]
    }

    /// Encoder `id` (0..7; 7=master turn), signed `clicks` as 7-bit (`what=4`).
    pub fn remote_encoder(id: u8, clicks: i8) -> [u8; 8] {
        let b = if clicks < 0 { (clicks as u8).wrapping_add(128) | 0x40 } else { clicks as u8 };
        [0xf0, 0x7d, b'F', b'S', 4, id, b, 0xf7]
    }

    /// Master pot 0..1023 (`what=6`).
    pub fn remote_master(value: u16) -> [u8; 8] {
        [0xf0, 0x7d, b'F', b'S', 6, (value & 0x7f) as u8, (value >> 7) as u8, 0xf7]
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PresetName(pub String);

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn paints_a_run() {
        let mut fb = FrameBuffer::new();
        let msg = [0xf0, 0x7d, b'F', b'S', 1, 10, 0, 100, 0, 5, 0x2f, 0x1, 0, 0xf7];
        assert!(fb.apply_sysex(&msg).is_none());
        assert_eq!(fb.pixels[10 * WIDTH + 100], 0x00af);
        assert_eq!(fb.pixels[10 * WIDTH + 104], 0x00af);
    }

    #[test]
    fn encode_roundtrip() {
        let mut row = vec![0x001fu16; WIDTH];
        row[10] = 0xf800;
        row[11] = 0xf800;
        let mut fb = FrameBuffer::new();
        for (x, msg) in FrameBuffer::encode_row(4, &row) {
            assert!(msg.len() <= 300);
            assert_eq!(msg[7] as usize | ((msg[8] as usize) << 7), x);
            fb.apply_sysex(&msg);
        }
        assert_eq!(&fb.pixels[4 * WIDTH..5 * WIDTH], row.as_slice());
    }
}