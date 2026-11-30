# FM-1 on your desk (simple)

## What you have now

Bridge firmware **FM-1_902** on the FM-1. Check:

```bash
"/Users/steveduda/Documents/GitHub/FM-1Ception/target/release/fm1-device" probe
```

Expect: `identity: FM-1_902` and `mode: FM-1CeptionBridge`.

## Rules

1. **One app** uses USB-MIDI at a time (quit M-Flasher, Chrome installers, other DAWs using FM-1).
2. **Direct USB** to the Mac beats a hub.
3. Keep an **M-Flasher full backup** of Bridge.

## Put Bridge on the unit

**M-Flasher** (reliable):

- File: `fm1-bridge/dist/FM-1CeptionBridge_DEV.fwsc`
- FLASH FIRMWARE → WRITE

**If M-Flasher does not see the unit:** power off, hold **OCT− + OCT+**, power on, keep holding ~2s → USB recovery → M-Flasher download mode.

## Use FM-1Ception

1. Load **VST3/AU** from `fm1ception/build/FM1Ception_artefacts/Release/`.
2. Top **MENU** → **Attached FM-1…**
3. **Scan** — should show Bridge.
4. **Pick a `.fwsc`** from your library → **Flash** (keep USB connected; step 2 takes a few minutes).
5. After a guest firmware: **Restore Bridge** (same panel; package: `FM-1CeptionBridge_DEV.fwsc`).

Quit M-Flasher and other MIDI apps first. Use the **rebuilt** Standalone/VST3 (engine must include the latest `fm1-bridge`).

## If Flash / Restore still fails

1. **FM-1Ception engine** must show `…+midi-csum` (fixes a Rust port bug: large M-UPGRADE reply checksums must match Shrub `installer.js` `~sum & 0xff`).
2. **Shrub’s browser installer** (canonical host): open `FM1ShrubOS/web/editor/install.html` in Chrome, pick the same `.fwsc`, one MIDI client only — this is what `installer.test.mjs` tests against `upd.c`.
3. **M-Flasher** with the same `.fwsc` (full write; what `tools/chipprobe/flash.sh` uses), or OCT−/OCT+ recovery.

Bridge (FM-1_902) uses the same M-UPGRADE protocol as guest Shrub, but the **steward** app must receive large USB-MIDI replies during step 1 — flash the latest `FM-1CeptionBridge_DEV.fwsc` once if OTA stalls after the header.

## Paths

| What | Where |
|------|--------|
| Bridge package | `fm1-bridge/dist/FM-1CeptionBridge_DEV.fwsc` |
| SHRUB (example guest) | `../FM1ShrubOS/build/SHRUB.fwsc` |
| CLI | `target/release/fm1-device` |