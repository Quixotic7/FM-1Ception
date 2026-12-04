# FM-1Ception

Up to eight emulated **M-VAVE FM-1** pocket synths in one instrument plugin (AU, VST3 and a
standalone app), each running its own firmware on its own CPU core.

![Four engines side by side, one waiting for a firmware, one with its panel buttons up](fm1ception/docs/media/four-engines.png)

The FM-1 has a lively community writing its own firmwares: grooveboxes, trackers, drum
machines, chord harps, generative ambient machines and more. FM-1Ception runs them unchanged,
thanks to Joakim Eriksson's [fm1-emu](https://github.com/joakimeriksson/fm1-emu), which emulates
the FM-1's CPU, screen, keys, knobs and audio. This project wraps that emulator in a JUCE plugin
built for playing several firmwares at once:

- **Up to eight engines** in one instance. Each engine is an independent FM-1 on a thread of its
  own, so they run in parallel on separate cores, and their outputs are summed.
- **The screen comes first.** It is drawn at twice the real FM-1's size, and the controls are
  compact underneath: the four knobs, then MASTER / SELECT / PRESETS / ALGO / OCT-/+ on the left,
  a mini keyboard on the right.
- **Tiled or tabbed.** Tiled lays every engine out in a grid that reflows as you resize the
  window (4 across or 2×2, 8 across or 4×2). Tabbed shows one at a time under browser-style tabs.
- **Soft knobs.** Many firmwares draw their own knobs on screen. Tell FM-1Ception where they are
  and you can turn them by dragging on the screen.
- **MIDI routing** for several engines: play the selected engine, or one engine per MIDI channel.
- **Level meters** for each engine, plus a main output meter whose caret sets the overall volume.

It runs on macOS (Apple silicon and Intel), 64-bit Windows and 64-bit Linux (VST3 and standalone;
Linux is built from source, see [Building](#building)).

This repository is a fork of [fm1-emu](https://github.com/joakimeriksson/fm1-emu): the emulator
is at its top level as upstream has it, with the changes FM-1Ception needs, and the plugin is in
[`fm1ception/`](fm1ception). For the emulator itself (its own desktop, browser and plugin
builds), see [upstream's README](https://github.com/joakimeriksson/fm1-emu#readme).

## Getting firmware

FM-1Ception ships with no firmware. Firmware packages are `.fwsc` files, the same update packages
you would install on a real FM-1:

- **Community firmwares:** [the FM-1 Firmware Hub](https://thefirmwarehub.com/) and
  [fm1-editor.com](https://fm1-editor.com/firmware/) link each author's releases. fm1-emu's
  [firmware list](https://github.com/joakimeriksson/fm1-emu/blob/master/docs/FIRMWARES.md) covers
  the 200 that run in the emulator, and you can try any of them in your browser at
  [joakimeriksson.github.io/fm1-emu](https://joakimeriksson.github.io/fm1-emu/).
- **M-VAVE's stock firmware:** download `FM-1.fwsc` from M-VAVE. It is much heavier to emulate
  than the community firmwares: on an Apple silicon Mac it runs at about half of real time while
  a note sounds, so expect dropouts. It also listens on MIDI channel 2 (see [MIDI](#midi)).

### Native firmwares (.rfm1)

An `.rfm1` is a firmware built for a computer rather than for the FM-1's chip: a WebAssembly
module in [RemoteFM1's format](https://github.com/Quixotic7/remotefm1format), the one RemoteFM1's
site and iOS app run. FM-1Ception runs them on [wasm3](https://github.com/wasm3/wasm3) instead of
emulating an FM-1, so they cost a fraction of an emulated firmware's CPU, and they load, save
presets, take MIDI and fill the library just as a `.fwsc` does.

- **From the Cloud:** the Firmware Library's **CLOUD RFM1** tab lists them, and only them, from the
  same feeds RemoteFM1 uses: [remotefm1.com's catalog](https://remotefm1.com/catalog.json), the
  [RemoteFM1FW](https://github.com/Quixotic7/RemoteFM1FW) release they are published in, and its
  cards (the link at the bar's middle opens RemoteFM1FW's catalog). **CLOUD** keeps to the `.fwsc`s,
  so a firmware built both ways is one row on each tab. A download has to match the size and
  SHA-256 its feed lists.
- **Fantasy CFWs** (FORMAT says **Fantasy CFW**, ElastiCat among them) run only in hosts: they
  get more memory and a shared folder for their samples and data. It is
  `~/Music/RemoteFM1` (`Documents\RemoteFM1` on Windows), where FM1VST keeps it too. Put samples
  in its `audio` folder, or pick another with **MENU › RemoteFM1 › Fantasy CFW Folder**.
- **Firmware Labels** (**MENU › View**, off by default): an `.rfm1` can name its knobs, buttons
  and keys for what they do now. With this on they're drawn with those names (amber on the knobs),
  in every layout, Hardware's front panel included.

Firmwares that need audio input (`ain1`) are refused for now.

## Using it

### Loading a firmware

Click **OPEN BROWSER** on an empty engine's screen to pick one from the Firmware Library (or
**LOAD FIRMWARE** under it for a file dialog), drop a `.fwsc`, `.rfm1` or `.fm1save` file onto the engine,
or use **MENU › Firmware Library** or **MENU › Load Firmware**. The firmware, and everything it has saved to its flash
(patches, settings, samples), is stored in your project, so the song reopens with the same sounds.

**MENU › Export Save** writes a `.fm1save`: the firmware plus its saved state in one file, which
also opens in fm1-emu's browser and plugin versions. Changes a firmware is only holding in memory
need its own Save command first.

**MENU › Init Engine** clears an engine back to empty.

### The header

- **MENU:** firmware, MIDI, CPU clock and layout settings. Each engine also has its own menu:
  click the ☰ at the right end of the strip above its screen, or right-click the engine.
- **The meter** in the middle is the plugin's output. Drag its caret to set the main volume. This
  is separate from each engine's MASTER knob, and the host can automate both.
- **ENGINES 1–8** sets how many engines run. An engine with no firmware loaded costs next to
  nothing.

### Each engine's panel

![One engine in the tabbed layout](fm1ception/docs/media/tabbed.png)

- Click the keys of the mini keyboard to play, and drag or scroll the knobs to turn them.
- **The panel buttons** (FX, SCL, ENV, LFO, EDIT, GLO, HOME, SAVE, ARP, SEQ, PLAY, REC) are
  hidden to keep things small. Hold **Shift** with the mouse over an engine to show them over its
  controls, or click the grid button at the bottom right to keep them up. Right-click a button to
  latch it down; right-click again to release it.
- **The small meter** beside MASTER is that engine's own output.
- The strip above the screen shows the firmware's name, its CPU clock and how much faster than
  real time it could run on this computer.

### Soft knobs

Many firmwares draw their own knobs on screen, usually a row of four controlled by KNOB1–4. To
turn them by touching the screen:

1. Right-click the screen at the height of those on-screen knobs, and choose
   **Set Knob Y Value Here**.
2. Now a band around that height works like the four knobs, one per quarter of the screen's
   width. Drag up or down, or scroll, to turn them. The four zones are outlined while the pointer
   is over them.
3. If you set it by mistake, right-click and choose **Remove Knobs Set Position**.

The position is remembered per firmware, for every engine and every project, in
`~/Library/Application Support/Xfer Records/FM-1Ception/Firmware/` on macOS
(`%APPDATA%\Xfer Records\FM-1Ception\Firmware\` on Windows, `~/.config/Xfer Records/FM-1Ception/Firmware/`
on Linux): one small JSON file per firmware.

### Layout

**MENU › Layout** switches between:

- **Tiled:** every engine at once, in whichever grid gives them the most room in the window.
- **Tabbed:** one engine at a time. Each tab shows the engine's number, firmware and output
  level. Click a tab to switch, or right-click it for that engine's menu.

Clicking an engine selects it. In Tiled the selected engine has an amber line under its strip.

### MIDI

**MENU › MIDI** picks how incoming MIDI reaches the engines:

| Mode | What plays |
|---|---|
| **Selected Engine** (default) | Every channel plays the selected engine, sent to its firmware on Ch 1. |
| **MultiChannel** | Ch 1 plays engine 1, Ch 2 plays engine 2, and so on, each sent to its firmware on Ch 1. |
| **Custom** | Each engine has its own receive channel (Omni or 1–16). |

Below the modes, each engine's submenu sets which channel its firmware hears. For example, set
**Send to Firmware On › Ch 2** for M-VAVE's stock firmware, which listens on channel 2. When the
routing changes, any notes still held on an engine that stops hearing them are released, so
nothing hangs.

### A real FM-1 as the panel (RemoteFM1)

An FM-1 running [RemoteFM1](https://github.com/Quixotic7/RemoteFM1) can be the panel of the
selected engine: its screen and LEDs show that engine, and its keys, buttons, encoders and MASTER
play it. Select another engine and the FM-1 follows. It works with the plugin's window closed.

1. Install RemoteFM1 on the FM-1 ([its web installer](https://remotefm1.com/installer/)).
2. Connect it over USB, or over Bluetooth MIDI once it is paired with the computer (on a Mac:
   Audio MIDI Setup's MIDI Studio, its Bluetooth button). Bluetooth carries a few KB/s, so a moving screen
   updates in steps there.
3. That's it: FM-1Ception finds it by itself. **MENU › RemoteFM1** shows whether it is
   connected, over which link and to which engine, and turns the feature off or on.

- **Keys** reach the firmware as the FM-1's own keys, with how hard you played them (RemoteFM1
  0.3.1 and later) and their pressure as aftertouch.
- **MASTER** sets the engine's MASTER knob. It picks up where the knob is: turning the pot does
  nothing until it reaches the knob's value, so connecting never makes a jump.
- **The TRS MIDI in** of the FM-1 plays FM-1Ception as its MIDI input does.
- The FM-1 also sends its panel as plain MIDI (notes on channels 15 and 16, a few CCs on 15). If
  the host passes those on too (a track listening to every MIDI input), FM-1Ception ignores
  them while the FM-1 is its panel, so nothing plays twice.
- An engine that is switched off or has no firmware shows a screen saying so.
- Several FM-1Ception instances share one FM-1: it follows the first one opened, and
  **Follow this FM-1Ception's engines instead** in another instance's menu moves it there.
- An FM-1 running FM-1Ception's own Bridge firmware is driven from **MENU › Attached FM-1**
  instead, and this link leaves it alone.

### CPU clock

**MENU › CPU Clock** sets the emulated clock for one engine or all of them: 120, 160, **240**
(the default), 320 or 400 MHz. 240 MHz is the real chip's clock, and it is also the cheapest
setting for your computer: firmwares spend their spare time waiting, and at a higher clock the
emulator has more of that waiting to emulate. Only raise it if a firmware runs out of cycles.
Changing it restarts the firmware.

On an Apple silicon Mac, most community firmwares run at 4–12× real time per engine at 240 MHz
with a chord held, so eight engines fit comfortably. Firmware code is compiled to native code
(JIT) on Apple silicon, Windows and Linux; elsewhere it is interpreted, which is much slower.

The emulator runs a little ahead of the host and reports that as the plugin's latency, so the
host compensates and notes land where they were placed.

## Building

You need:

- **CMake** 3.22 or later, and **Ninja** (`brew install cmake ninja`)
- **Rust** (stable, via [rustup](https://rustup.rs)). CMake finds `cargo` on your `PATH` or in
  `~/.cargo/bin`.
- **[JUCE](https://github.com/juce-framework/JUCE)** 8 or later (developed against 9.0.2). By
  default the build looks for it beside the repository, at `../Libraries/Juce`; point elsewhere
  with `-DJUCE_DIR=/path/to/JUCE`. If it is in neither place, CMake downloads JUCE 9.0.2 into the
  build folder when it configures (23 MB, once).
- Xcode's command line tools on macOS, or Visual Studio 2026 with the C++ tools on Windows.
- On Linux, GCC or Clang and the libraries JUCE needs. On Debian or Ubuntu:

  ```sh
  sudo apt install build-essential pkg-config cmake ninja-build libasound2-dev libcurl4-openssl-dev \
      libfontconfig1-dev libfreetype-dev libx11-dev libxcomposite-dev libxcursor-dev libxext-dev \
      libxi-dev libxinerama-dev libxrandr-dev libxrender-dev libjack-jackd2-dev
  ```

```sh
git clone https://github.com/stevexfer/FM-1Ception.git
cd FM-1Ception
cmake -S fm1ception -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

No submodules are needed for the plugin.

On macOS this builds universal binaries (Apple silicon and Intel). To build only for your own Mac,
which takes half the time, add `-DCMAKE_OSX_ARCHITECTURES=arm64`. The plugins are not installed
by the build: they are in `build/FM1Ception_artefacts/Release/` (AU, VST3, Standalone). On Linux,
copy `FM-1Ception.vst3` into `~/.vst3/` for your hosts to find it.

On Windows, the **Standalone** build includes JUCE's ASIO driver type (the Steinberg headers
shipped with JUCE), so **Options → Audio settings** can use ASIO as well as WASAPI. The VST3
relies on the host for I/O (Reaper, Ableton, etc. already expose ASIO there). No separate SDK
checkout is required.

### Installers

`fm1ception/installer/build_all.sh` makes the release installers: a signed, notarized macOS
`.pkg`, a Windows `.exe` built in a Parallels VM with Inno Setup, and (with `linux` on the command
line) zip archives for Linux x86-64 and arm64 from the Ubuntu VM via `installer/linux/build_packages.sh`.
Each Linux zip has the VST3 bundle, the standalone binary, `LICENSE` and `INSTALL.txt`. Signing
comes from the environment or a git-ignored `fm1ception/installer/macos/signing.local.sh` (see
`make_installer.sh`).

### Tests

The build also makes a console smoke test that drives the real processor. It checks engines
starting and stopping, state round trips, firmware preferences and, given a firmware, that it
boots, sounds, routes MIDI correctly and keeps up in real time with four engines:

```sh
build/FM1CeptionTests_artefacts/Release/FM1CeptionTests path/to/firmware.fwsc
```

Without an argument it uses `$FM1C_TEST_FIRMWARE`, or looks in `~/Documents/FM1/`. With
`--snapshot DIR` it renders the editor to PNGs instead (that's where the pictures here come from).
Set `FM1C_TEST_NETWORK=1` to also fetch the real firmware lists over HTTPS, and
`FM1C_TEST_RFM1=path/to.rfm1` to download, scan and boot a native firmware too (the engine's
own `cargo test` takes the same variable).

## How it's put together

- **The top level** is fm1-emu, as upstream has it, with FM-1Ception's changes to the emulator
  (save states among them). Upstream's changes are merged in from its `master`.
- **`fm1ception/engine/`** is a small Rust crate that compiles fm1-emu's CPU and chip models,
  and its plugin's engine thread, straight out of `crates/`, and exposes them to C++ through a C
  API (`engine/include/fm1ception_engine.h`). Each engine runs on its own high-priority thread
  and talks to the audio thread through lock-free ring buffers.
- **`fm1ception/engine/src/rfm1/`** is the `.rfm1` host, written from RemoteFM1's format
  documents: it checks a module's manifest, imports and memory, runs it on wasm3 (vendored,
  unmodified, in `engine/third_party/wasm3`) and serves a Fantasy CFW's shared folder. The engine
  thread drives it as it drives an emulated FM-1, through the `Cart` trait in
  `crates/fm1-plugin/src/engine.rs`.
- **`fm1ception/Source/`** is the JUCE plugin: the processor (engines, MIDI routing, mixing,
  state), the editor, and `EngineView`, which draws one FM-1.
- **`fm1ception/Source/RemoteFM1Link`** makes an FM-1 running RemoteFM1 the selected engine's
  panel, through RemoteFM1's own host library (`fm1ception/ThirdParty/libremotefm1`) and JUCE's
  MIDI ports.
- **`fm1ception/Tests/`** has the smoke test.

## License

FM-1Ception's own code is MIT licensed (see [fm1ception/LICENSE](fm1ception/LICENSE)), as is
fm1-emu (see [LICENSE](LICENSE)), which carries its own copyright notice.

`fm1ception/ThirdParty/libremotefm1` is RemoteFM1's host library, under the Mozilla Public
License 2.0 file by file (its [README](fm1ception/ThirdParty/libremotefm1/README.md)).

The plugin is built with [JUCE](https://juce.com), which is dual licensed under AGPLv3 and a
commercial licence. If you distribute binaries you build from this code, you need to meet JUCE's
terms as well, either by releasing under the AGPLv3 or by holding a JUCE licence.

[wasm3](https://github.com/wasm3/wasm3) is MIT licensed (see
[its LICENSE](fm1ception/engine/third_party/wasm3/LICENSE)).

Firmwares belong to their authors and are not part of this repository. FM-1 is a product of
M-VAVE; this project isn't affiliated with or endorsed by M-VAVE.

## Credits

- [Joakim Eriksson](https://github.com/joakimeriksson) for
  [fm1-emu](https://github.com/joakimeriksson/fm1-emu), which does all the actual emulation, and
  the community reverse engineering it builds on (see its
  [credits](https://github.com/joakimeriksson/fm1-emu#credits)).
- [Michael P Jones/Quixotic7](https://github.com/Quixotic7) for [RemoteFM1](https://remotefm1.com/) support to use your real FM-1 as a control surface, and for native `.rfm1` firmwares, the CLOUD RFM1 tab and firmware labels.
- Every firmware author who publishes their work.
