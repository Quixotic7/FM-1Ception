//! Screen reader host (`F0 7D 53 52`, fm1-base `announce.c`).

pub const ID: [u8; 3] = [0x7d, 0x53, 0x52];

pub const HELLO: u8 = 1;
pub const BYE: u8 = 2;
pub const WHERE: u8 = 3;
pub const SAY: u8 = 16;
pub const FLAG_NOW: u8 = 1;

pub fn hello_frame() -> [u8; 7] {
    [0xf0, 0x7d, 0x53, 0x52, HELLO, 1, 0xf7]
}

pub fn bye_frame() -> [u8; 6] {
    [0xf0, 0x7d, 0x53, 0x52, BYE, 0xf7]
}

#[derive(Clone, Debug)]
pub enum DeviceToHost {
    HelloAnswer { name: String, words_url: String },
    Say { text: String, interrupt: bool },
}

pub fn parse_device(msg: &[u8]) -> Option<DeviceToHost> {
    if msg.len() < 7 || msg[0] != 0xf0 || msg[1..4] != ID || msg[msg.len() - 1] != 0xf7 {
        return None;
    }
    let cmd = msg[4];
  let body = &msg[5..msg.len() - 1];
    match cmd {
        HELLO if body.len() >= 2 => {
            let rest = &body[1..];
            let zero = rest.iter().position(|&b| b == 0)?;
            let name = String::from_utf8_lossy(&rest[..zero]).into_owned();
            let url = String::from_utf8_lossy(&rest[zero + 1..]).into_owned();
            Some(DeviceToHost::HelloAnswer { name, words_url: url })
        }
        SAY if !body.is_empty() => {
            let flags = body[0];
            let text = String::from_utf8_lossy(&body[1..]).into_owned();
            Some(DeviceToHost::Say {
                text,
                interrupt: flags & FLAG_NOW != 0,
            })
        }
        _ => None,
    }
}