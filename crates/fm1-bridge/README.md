# fm1-bridge

Rust library for **FM-1CeptionBridge**: vault layout, Ception SysEx, and USB-MIDI
M-UPGRADE installation (`fm1-device`).

- Spec: [`docs/FM-1CeptionBridge.md`](../../docs/FM-1CeptionBridge.md)
- C header: [`fm1-bridge/include/ception_bridge.h`](../../fm1-bridge/include/ception_bridge.h)

```bash
cargo test -p fm1-bridge
cargo run -p fm1-bridge --bin fm1-device -- probe
```