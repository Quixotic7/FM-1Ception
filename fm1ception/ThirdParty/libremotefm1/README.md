# libremotefm1 (vendored)

The portable core of [RemoteFM1](https://github.com/Quixotic7/RemoteFM1)'s host library: the computer's half of
RemoteFM1 protocol v2, with which an FM-1 running the RemoteFM1 firmware becomes the panel of a firmware running on
the computer. FM-1Ception uses it in `Source/RemoteFM1Link.cpp` to make such an FM-1 the panel of the selected
engine.

| Path here | From RemoteFM1 |
|---|---|
| `include/rfm/*.h`, `src/*.c` | `host/include/rfm/`, `host/src/`: codec, panel, screen, session, audio, tiles_ref, fake |
| `proto/rfm1.h` | `proto/rfm1.h` (the protocol's constants) |
| `proto/remote_proto.h`, `proto/rfm_adpcm.h` | `firmware/src/` (the framing helpers, IMA ADPCM) |

Copied from RemoteFM1 commit `010e5bf` (2026-12). The protocol itself is RemoteFM1's `docs/PROTOCOL.md`.

**Licence:** Mozilla Public License 2.0 (`LICENSE`), file by file, as each file's first line says. RemoteFM1's macOS
back ends (CoreMIDI, libusb) are GPL-3.0 and are **not** here: FM-1Ception talks to the unit through JUCE's MIDI
ports instead.

**Local changes** (MPL-2.0 asks that they stay under it, and be marked):

- `proto/remote_proto.h`: `RF_FN` is plain `static` under MSVC, which has no `__attribute__((unused))`.

`fake.c` and `tiles_ref.c` (a fake unit and a reference tile decoder) are only used by the smoke test, which runs
the link against the fake unit.

To update: copy the files above from a newer RemoteFM1 checkout, keep the change above, and run the smoke test
(`build/FM1CeptionTests_artefacts/Release/FM1CeptionTests`), whose "RemoteFM1 panel" section drives the whole link.
