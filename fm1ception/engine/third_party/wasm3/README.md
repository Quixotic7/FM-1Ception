# wasm3 (vendored)

[wasm3](https://github.com/wasm3/wasm3) v0.5.0 (commit 6b8bcb1e), MIT licensed (see `LICENSE`):
the WebAssembly interpreter FM-1Ception runs `.rfm1` native firmwares on.

Only the core is here (`source/m3_*.c` and its headers), unmodified. Its API glue for libc,
WASI, uvwasi and the tracer is left out: the `.rfm1` host (`../../src/rfm1/`) links the few
imports an `.rfm1` may use itself. `../../build.rs` compiles it.

To update: copy the new release's `source/` core files over these, keeping the same files out.
