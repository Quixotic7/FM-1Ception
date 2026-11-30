# FM-1CeptionBridge — architecture and protocol

FM-1CeptionBridge turns a physical FM-1 into a **host-controlled lab unit**: a small
“steward” firmware (`FM-1_902`) that FM-1Ception talks to over USB-MIDI, **hot-flashes**
any library `.fwsc` via the stock **M-UPGRADE** path, and optionally streams panel events
to the plugin while you audition real silicon.

This document is the contract between:

- `fm1-bridge/firmware/` — on-device Bridge (Felucca-lineage BSP),
- `crates/fm1-bridge` — vault layout, Ception SysEx, host installer (`fm1-device`),
- `fm1ception/` — Device panel (phase 2 UI; host calls the same Rust APIs).

Related facts: `docs/recon.md`, FM1ShrubOS `spec/06-flash-storage.md`,
`spec/08-update-package.md`, Shrub `web/editor/installer.js`.

---

## 1. What the hardware allows

| Fact | Implication for Bridge |
|------|-------------------------|
| Single **application area** (PRCT, ~572 KiB at flash `0x4000`) | Only one firmware runs at a time. “Guest” **is** the app area after OTA. |
| SPL always boots app area | Bridge cannot hide a second executable in USR/VM; those are **data**, not XIP code. |
| M-UPGRADE is proven | Hot-flash = step 1 (stage loader) + step 2 (write image). Do not raw-write PRCT from the main app. |
| No recovery button | Brick guard: never `F0 22 24 35 7D F7`, verify package CRC, confirm identity after install. |
| VM ~344 KiB | Full guest image does **not** fit in VM. Store **Bridge backup** + metadata, not a second app. |

“Lives away from other firmwares” means: **dedicated package identity**, a **reserved flash vault**,
and a **host/library workflow** — not a second boot partition.

---

## 2. Roles

```mermaid
flowchart TB
  subgraph host [FM-1Ception host]
    Lib[Firmware library .fwsc]
    Dev[fm1-device / Device panel]
    Crate[crates/fm1-bridge]
  end
  subgraph device [FM-1 flash]
    Vault[CPBR vault 128 KiB]
    App[Application area PRCT]
    Stage[Update staging 0x0E0000]
  end
  Lib --> Dev
  Dev --> Crate
  Crate -->|M-UPGRADE + Ception SysEx| Bridge[Bridge FM-1_902]
  Bridge --> Vault
  Bridge -->|OTA| App
  App --> Guest[Guest firmware session]
```

| Party | Responsibility |
|-------|----------------|
| **Bridge** | Identity `FM-1_902`, vault I/O, Ception SysEx, UI shell, orchestrate OTA to guest, panel→host events. |
| **Guest** | Any community package; unchanged. No Ception cooperation required. |
| **Host** | Parse `.fwsc`, run M-UPGRADE, policies, restore Bridge, map MIDI to focused engine (optional). |

---

## 3. Identity and USB names

| Field | Value |
|-------|--------|
| Package identity | `FM-1_902` |
| USB product string (target) | `FM-1CeptionBridge` |
| Ception protocol version | `1` (byte after `F0 7D 43 42`) |

Detection on host: M-UPGRADE `CMD_QUERY` (0x11) → identity string; `kind()` in
`crates/fm1-bridge/src/upgrade.rs` sets `bridge = identity == FM-1_902`.

---

## 4. Flash vault (`CPBR`)

Reserved slice at the **start of the VM region** (128 KiB). Bridge is the only writer;
guest firmwares should treat `0x093000..0x094FFF` as off-limits (document in Bridge README).

Layout (`crates/fm1-bridge/src/vault.rs`, `fm1-bridge/include/ception_bridge.h`):

| Flash offset | Size | Content |
|--------------|------|---------|
| `0x093000` | 64 | Header: magic `CPBR`, version, `RestorePolicy`, bridge package length/CRC, header CRC16 |
| `0x093040` | 64 | Session: state, guest identity (UTF-8, zero-padded), guest pkg CRC16, soft-boot counter |
| `0x093080` | ≤ 96 KiB | LZ4-compressed **Bridge `.fwsc` file** (self-backup before guest flash) |
| `0x093000 + 0x18000` | 256 | Guest metadata (identity, source path hash, installed Unix time) |

Constants: `VAULT_BASE = 0x093000`, `VAULT_SECTORS = 32`.

### Restore policies

| Value | Name | Behaviour |
|-------|------|-----------|
| `0` | **StickyGuest** | Power cycle keeps guest. USB restore via host only. Default for gigs. |
| `1` | **ColdBootHome** | Phase 3: staged **restore loader** + SPL record; cold power restores Bridge from vault. **UNVERIFIED** on retail FM-1 — requires hardware test. |
| `2` | **UsbHome** | On guest boot, host `fm1-device install-bridge` (or auto-prompt in plugin) on first USB attach. |

Before every guest flash, Bridge **must** refresh the vault backup if missing or stale.

---

## 5. Ception SysEx (Bridge firmware ↔ host)

Separate from M-UPGRADE (`F0 22 24 35 7F F7`). Uses universal non-commercial ID `7D`:

```text
F0 7D 43 42 01 <op> <len:u16le> <payload…> <crc16le> F7
```

CRC16: CRC-16/XMODEM (same as update packages), over bytes from `7D` through end of payload.

Opcodes (`protocol::CeptionOp`):

| Op | Dir | Payload | Purpose |
|----|-----|---------|---------|
| `0x01` Hello | ↔ | `ver:u8, caps:u8` | Capability bits: panel stream, cold-restore, OTA delegate |
| `0x02` GetSession | ← | — | Returns `SessionState`, policy, guest identity |
| `0x03` SetPolicy | → | `policy:u8` | Sticky / ColdBootHome / UsbHome |
| `0x10` StageGuest | → | `pkg_crc16, pkg_size:u32` | Bridge prepares vault; host will M-UPGRADE |
| `0x11` CommitSoftBoot | → | — | After successful OTA: set session GuestActive, reset |
| `0x12` Abort | → | — | Clear staging flags |
| `0x20` PanelEvent | ← | `time:u32, type:u8, index:u8, value:u16` | Key/enc/button while Bridge UI active (phase 2) |
| `0x30` RestoreBridge | → | — | Bridge runs OTA of vault backup or asks host to send Bridge package |

Host helpers: `fm1_bridge::ception_frame`, `decode_ception`.

Panel event types (proposed): `0` key down/up, `1` encoder, `2` button, `3` master ADC.

---

## 6. Hot-flash sequence (guest try)

**Prerequisites:** FM-1 runs Bridge (`FM-1_902`), USB connected, no other app owns MIDI.

1. **Host** optional: `CeptionOp::StageGuest` with package CRC/size.
2. **Bridge** writes vault backup (if needed), sets session `RestorePending`, acknowledges.
3. **Host** runs `install_pkg()` (`crates/fm1-bridge/src/upgrade.rs`):
   - Step 1: `F0 22 24 35 7F F7` + serve logical image until `STEP1_DONE` (`0xE0000000`).
   - Wait for `ota-…` loader identity.
   - Step 2: serve until `STEP2_DONE` (`0xF0000000`).
4. Device resets; guest identity appears on `CMD_QUERY`.
5. **Host** optional: `CeptionOp::CommitSoftBoot` if guest was flashed while Bridge still ran
   (normally guest replaces Bridge in app area — session metadata in vault survives in flash).

**Soft boot** = watchdog/reset after step 2 (same as any FM-1 update). **Not** a second OS.

**Power cycle:** SPL boots **guest** (app area). Bridge body is gone until restored from vault+OTA
or host `install-bridge`.

CLI:

```bash
cargo build -p fm1-bridge --release
./target/release/fm1-device probe
./target/release/fm1-device install --yes path/to/Felucca.fwsc
./target/release/fm1-device install-bridge --yes FM-1CeptionBridge.fwsc
```

---

## 7. Brick safeguards (required)

1. Refuse packages failing `fwsc::upgrade_pkg()` CRC checks.
2. Never emit `SYSEX_DOWNLOAD_DANGER` (`7D F7`).
3. Confirm identity after install; offer rollback Bridge package from vault.
4. UI: show step 1/2 progress; block unplug during step 2.
5. Document **WL80UBOOT** + USB_KEY as last resort (`docs/recon.md`).

---

## 8. FM-1Ception plugin integration

### 8.1 Attached FM-1 (flash — **shipped**)

| UI | Action |
|----|--------|
| MENU → **Attached FM-1** | Probe, flash, restore Bridge, library **Flash to FM-1…** |
| Auto-scan | On open: USB identity; guest → optional **Restore Bridge** prompt |

`fm1d_*` in `fm1ception/engine` → `crates/fm1-bridge`.

### 8.2 Reverse mirror (pixels + a11y — **phase 1 shipped**)

**Ception default:** the plugin *is* up to eight FM-1s (emulated LCD in `EngineView`).

**Reverse mirror:** the *metal* FM-1 is the synth; the computer is the **big display + librarian**,
like Shrub’s fm1-mirror but inside FM-1Ception:

| Stream | Protocol | Direction | Host job |
|--------|-----------|-----------|----------|
| Pixels | **Big Screen** `F0 7D 46 53` (`spec/05-usb.md`) | Device → host (RLE RGB565); host → device remote panel | Draw 240×240; optional mouse/keys as fm1-mirror |
| Fidelity | **VIEW** `0x46` (`spec/13` §4.1) | Device → host `view_t` blocks | Draw with **guest-specific wasm** (SHRUB editor path) |
| A11y | **Screen reader** `F0 7D 53 52` | Bidirectional HELLO; device → SAY | Caption + optional TTS |
| Bridge-only | **Ception** `F0 7D 43 42` | Bridge firmware only | Vault, session, staging |

Mirror + flash share one **USB-MIDI port** and one Attached FM-1 window (see §13).

**Phase 1 (2026-11-29):** after a successful USB scan (non-loader), Attached FM-1 starts
`fm1-bridge::mirror_host` — ~1 Hz Big Screen `HELLO`, ~2 s screen-reader `HELLO`, 240×240 canvas,
caption line for `SAY` text. Flash/scan stops the mirror (exclusive port). **Not yet:** remote
panel SysEx, VIEW+wasm, TTS/words fetch.

### 8.3 Still optional later

| UI | Action |
|----|--------|
| Policy menu | Sticky / USB home / cold-boot home |
| Engine focus | MIDI learn: map guest USB MIDI to a focused emulated engine |

---

## 9. Bridge firmware (phase 1–3)

Repository path: `fm1-bridge/`.

| Phase | Deliverable |
|-------|-------------|
| **1** | Felucca fork: minimal LCD (“Ception Link”), USB, vault driver, M-UPGRADE step-1 compatible with stock loader in package, Ception SysEx dispatch, ship `.fwsc` |
| **1b** | **Done:** plugin **MENU → Attached FM-1**, library **Flash to FM-1…**, `fm1d_*` FFI in `fm1ception/engine` |
| **2** | Panel event streaming; encoder debounce; MIDI merge with host |
| **3** | Cold-boot restore loader staged at `0x0E1000` + SPL record hookup; policy `ColdBootHome` |

Size budget: target **&lt; 120 KiB** `app.bin` (plenty of headroom in ~568 KiB slot).

Build rules: unchanged boot head in packages (`uboot.boot`, `isd_config.ini` byte-identical to
stock V15/V16 per `spec/08`).

Shared C header: `fm1-bridge/include/ception_bridge.h`.

---

## 10. Testing matrix

| Test | How |
|------|-----|
| Protocol unit tests | `cargo test -p fm1-bridge` |
| Package parse | `fwsc::upgrade_pkg` on catalog samples |
| Emulated install | FM1ShrubOS `host/update_pipe` + `installer.js` (regression) |
| Hardware | User FM-1: probe → install Bridge → install guest → power cycle → restore |

---

## 11. Full target (no intentional feature cuts)

These are **in scope** for “all of it,” with compromises called out in §13 instead of silent cuts:

1. **`FM-1CeptionBridge.fwsc`** — home firmware `FM-1_902`, vault, M-UPGRADE step 1.
2. **Soft-flash** any library `.fwsc` from Attached FM-1 / CLI (with brick guards).
3. **Restore Bridge** after guest (USB prompt + one-click OTA).
4. **Reverse mirror — display:** live 240×240 on the computer while USB connected.
5. **Reverse mirror — remote:** computer sends panel actions where Big Screen remote is supported.
6. **Screen reader** caption (and optional voice) on the mirror bar.
7. **SHRUB-class fidelity:** VIEW + wasm when the running firmware speaks editor protocol 5+.
8. **Eight emulated engines unchanged** — parallel to attached hardware, not a replacement.

Delivery is **phased** (mirror before/after Bridge `.fwsc` depending on guest support), not
“we dropped remote to ship pixels.” §13 labels what is **physics**, what is **guest-dependent**,
and what is **schedule only**.

---

## 12. Compromise register

Read this when something feels “less than ideal.” Rows marked **HARD** cannot be removed without
new hardware or a different product; **GUEST** depends on the firmware you flashed; **PHASE** is
implementation order only (full target still stands).

| # | You want | Full solution | What we compromise (if anything) | Because… | How to avoid the compromise |
|---|----------|---------------|--------------------------------|----------|------------------------------|
| 1 | Bridge always in RAM while guest runs | Two OSes at once | **HARD:** only one app in PRCT; guest **replaces** Bridge until OTA restore | Silicon: single XIP app bank | Accept OTA restore; optional vault + cold-boot loader (§4 policy 1, unverified) |
| 2 | Power cycle → auto Bridge | Always home without USB | **HARD:** SPL boots app area = guest after flash | No second boot partition | USB restore on attach (policy 2); or verified cold-boot restore loader |
| 3 | Flash + full-rate VIEW mirror during step 2 | Mirror never pauses while flashing | **HARD:** OTA loader owns USB; app (and mirror) is gone for ~minutes | Update is a separate mini-firmware | Expect mirror freeze during step 2; flash UI shows progress; resume after reboot |
| 4 | Pixel-perfect mirror for **every** of 647 firmwares | One host renderer | **GUEST:** only firmwares with Big Screen and/or fm1-base screen reader / VIEW | Community code must export | Prefer guests with `7D 46 53` or fm1-base reader; SHRUB gets wasm VIEW |
| 5 | Same mirror quality as Shrub editor on Felucca | `view_t` over USB | **GUEST + bandwidth:** Felucca has no VIEW; Big Screen or reader only unless patched | VIEW is SHRUB/editor-protocol shape; ~2 KB/frame cap | Use Big Screen path (slightly different look than wasm) or flash SHRUB for editor-grade mirror |
| 6 | Remote panel from computer for every guest | fm1-mirror for all | **GUEST:** remote `07/04/06` only where firmware implements Big Screen inbound | Not in stock V15 / many FWs | Use physical panel on device; or pick Big Screen–capable guests |
| 7 | Ception vault + SysEx while guest runs | Host reads session on guest | **GUEST:** Ception opcodes only on Bridge identity | Guest code doesn’t include Bridge | Session in **flash vault** (survives) but live Ception RPC needs Bridge app |
| 8 | 128 KiB vault + full guest `.fwsc` cache | Store whole guest image in flash | **HARD:** VM budget ~128 KiB reserved; guest package ~600 KiB+ | 1 MiB flash, VM not large enough | Host keeps `.fwsc` on disk; vault stores Bridge backup + metadata only |
| 9 | Reserve `0x093000` vault | Zero conflict with all FW | **GUEST:** SHRUB/user data starts at `0x093000`; Felucca etc. may use VM | Overlap if guest ignores reservation | Dedicated “Ception lab” unit, or guest builds that skip vault sector |
| 10 | DAW + Attached FM-1 + Shrub web editor at once | All open | **OS:** one USB-MIDI consumer per port on some hosts | Exclusive MIDI access | Close other apps during flash/mirror; or aggregate with IAC (advanced) |
| 11 | Mirror + 8 emulated engines on one CPU | No cost | **PHASE / soft:** mirror thread + optional wasm + 8 JIT engines | CPU/USB budget | Pause emulators while mirroring (optional); not required forever |
| 12 | LCD on computer + AUDIO from same USB cable | One cable for UI + audio | **HARD on FM-1:** FM-1 is not a USB audio interface | Hardware is MIDI (+ charge) | Audio from **line/headphone** into DAW; USB = MIDI/mirror/flash only |
| 13 | Never use M-VAVE loader in Bridge package | 100% community loader | **RISK tradeoff:** some guests need stock step-1 behaviour first | Interop matrix unknown for all 647 | Ship Bridge with **community loader** (Shrub pattern); fall back to stock-assisted install doc if one guest fails |
| 14 | Cold-boot home without host | Policy 1 | **UNVERIFIED:** SPL record + restore loader timing | Not tested on your FM-1 yet | Ship policy 2 first; enable policy 1 after hardware proof |
| 15 | Big Screen + VIEW + SR + flash at max rate | All protocols full blast | **HARD:** ~42 KB/s practical SysEx (`spec/13` §4.1); shared 512 B TX queue | USB-MIDI bandwidth | Prioritize **one** pixel path (Big Screen *or* VIEW); SR text is cheap; backoff when flashing |

### 12.1 Not compromises (explicit non-goals)

- Replacing the eight-engine emulator with “hardware only” — **no**; both coexist.
- Cross-mentioning Shrub/Hotwire on public Ception pages — product rule, not technical.
- Mask-ROM `7D F7` auto-recovery in software — **refused** (brick risk); document USB_KEY instead.

### 12.2 PHASE-only items (full target kept)

| Item | Status now | Full target |
|------|------------|-------------|
| `FM-1CeptionBridge.fwsc` | **DEV** (`fm1-bridge/build/FM-1CeptionBridge_DEV.fwsc`) | retail name + vault on-device |
| Big Screen mirror in Attached FM-1 | **Phase 1** (`bigscreen.rs`, DeviceView canvas) | + remote input, bandwidth backoff |
| VIEW + wasm guest mirror | Not built | Per-family wasm module (SHRUB first) |
| Screen reader in Attached FM-1 | **Phase 1** (caption; `screen_reader.rs`) | + words TSV fetch / TTS |
| Big Screen remote input | Not built | After display path stable |
| Ception on-device handlers | Spec only | Bridge firmware |

---

## 13. FAQ

**Q: Can Bridge run guest in RAM while staying resident?**  
No — guest size exceeds practical RAM-only execution; app area must hold guest code.

**Q: Does this replace emulator panel mirroring?**  
No — complementary. Bridge = real hardware; plugin still emulates eight engines.

**Q: Will every guest forward panel to host?**  
No — only firmwares that implement **Big Screen** and/or **VIEW** / screen reader do. Others:
use the physical panel; flash still works if M-UPGRADE step 1 accepts the package.

**Q: What is “reverse” mirror vs Shrub fm1-mirror?**  
Shrub: hardware runs SHRUB, browser mirrors. Ception reverse: hardware runs **your chosen guest**,
**Attached FM-1** mirrors (Big Screen / VIEW / SR) and flashes — the plugin’s emulators are
the opposite default (computer = FM-1).

---

## Changelog

| Date | Note |
|------|------|
| 2026-11-29 | Initial spec + `fm1-bridge` crate + `fm1-device` CLI scaffold |
| 2026-11-29 | §11–12: full target + compromise register; §8 reverse mirror |