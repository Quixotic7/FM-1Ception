# FM-1CeptionBridge firmware

Minimal steward firmware for the M-VAVE FM-1. See **`docs/FM-1CeptionBridge.md`** for the
full protocol and flash layout.

## Layout

| Path | Purpose |
|------|---------|
| `include/ception_bridge.h` | Vault offsets and Ception opcodes (shared with `crates/fm1-bridge`) |
| `firmware/` | *(phase 1)* Felucca-lineage app — not checked in yet |

## Host tools (today)

```bash
cargo build -p fm1-bridge --release
target/release/fm1-device probe
target/release/fm1-device install-bridge --yes path/to/FM-1CeptionBridge.fwsc
target/release/fm1-device install --yes path/to/AnyFirmware.fwsc
```

## Building the Bridge `.fwsc` (phase 1)

1. Fork Felucca BSP; set identity `FM-1_902` in the package header.
2. Implement vault at `CEPTION_VAULT_BASE`; never erase outside allow-list.
3. Reuse stock-compatible update loader in the package (not M-VAVE’s `0xEBAA` loader).
4. Build with JieLi pi32v2 toolchain; wrap per FM1ShrubOS `spec/08`.

**Phase 0 firmware** builds from `fm1-bridge/Makefile` → `build/FM-1CeptionBridge_DEV.fwsc`.
Flash once on a lab unit, then use Attached FM-1 **Restore Bridge** after guest auditions.

## Flash coexistence

Bridge reserves **128 KiB** at `0x093000`. Firmwares that use VM from `0x093000` (e.g. SHRUB
user storage) should not be the “home” image on a Ception-dedicated unit, or they must relocate
above `CEPTION_VAULT_END` (`0x095000`).