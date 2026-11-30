//! Compare host READ frames with Shrub `installer.js` packing.

use fm1_bridge::{load_pkg, protocol::{decode_mupgrade, mupgrade_frame, CMD_READ}};

#[test]
fn shrub_93400_frame_device_shape() {
    let path = "/Users/steveduda/Documents/GitHub/FM1ShrubOS/build/SHRUB.fwsc";
    let pkg = load_pkg(path).expect("SHRUB.fwsc");
    let addr = 0x93400usize;
    let req = [
        0u8,
        addr as u8,
        (addr >> 8) as u8,
        (addr >> 16) as u8,
        (addr >> 24) as u8,
        0,
        2,
        0,
    ];
    let data = &pkg.logical[addr..addr + 512];
    let mut body = req.to_vec();
    body.extend_from_slice(data);
    let frame = mupgrade_frame(CMD_READ, &body);
    assert!(frame.len() <= 736, "wire len {}", frame.len());
    let d = decode_mupgrade(&frame).unwrap();
    let len = 512usize;
    assert_eq!(d.len(), len + 15);
    let mut sum = 0u32;
    for i in 0..len + 8 {
        sum += d[6 + i] as u32;
    }
    assert_eq!(d[6 + len + 8], !(sum as u8));
    for i in 0..8 {
        assert_eq!(d[6 + i], req[i]);
    }
}