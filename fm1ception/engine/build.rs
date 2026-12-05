//! wasm3 (MIT, third_party/wasm3), the interpreter .rfm1 firmwares run on.
fn main() {
    let src = std::path::Path::new("third_party/wasm3/source");
    let units = ["bind", "code", "compile", "core", "emit", "env", "exec", "function", "info", "module", "optimize", "parse"];
    let mut b = cc::Build::new();
    b.include(src).warnings(false).opt_level(3).define("d_m3HasWASI", "0").define("NDEBUG", None);
    if b.get_compiler().is_like_msvc() {
        b.flag("/std:c11");
    } else {
        b.flag("-std=c11").flag("-fno-strict-aliasing");
    }
    for u in units {
        let f = src.join(format!("m3_{u}.c"));
        println!("cargo:rerun-if-changed={}", f.display());
        b.file(f);
    }
    // our own: the module's globals for an .rfm1's save-states (it reads wasm3's module struct)
    b.file("src/rfm1/globals.c");
    println!("cargo:rerun-if-changed=src/rfm1/globals.c");
    println!("cargo:rerun-if-changed=build.rs");
    b.compile("wasm3");
}
