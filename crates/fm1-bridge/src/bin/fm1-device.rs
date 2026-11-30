//! USB-MIDI tool for FM-1CeptionBridge — detect, install guest firmware, restore Bridge.
//!
//! ```text
//! fm1-device probe
//! fm1-device install [--yes] path.fwsc
//! fm1-device install-bridge [--yes] FM-1CeptionBridge.fwsc
//! fm1-device restore-bridge [--yes]   # same as install-bridge with bundled path from env
//! ```

use std::env;
use std::process::ExitCode;

use fm1_bridge::{BRIDGE_IDENTITY, Timing, confirm, install_pkg, load_pkg, probe, sniff_upgrade};

fn usage() -> ! {
    eprintln!(
        "Usage:\n  fm1-device probe\n  fm1-device install [--yes] <package.fwsc>\n  \
         fm1-device install-bridge [--yes] <FM-1CeptionBridge.fwsc>\n\n\
         Never unplug during step 2. Avoid F0 22 24 35 7D F7 (mask-ROM mode)."
    );
    std::process::exit(2);
}

fn main() -> ExitCode {
    let mut args = env::args().skip(1);
    let Some(cmd) = args.next() else { usage() };
    let t = Timing::default();
    let mut yes = false;
    let path = loop {
        match args.next() {
            Some(a) if a == "--yes" => yes = true,
            Some(a) => break Some(a),
            None => break None,
        }
    };

    let run = || -> Result<(), fm1_bridge::InstallError> {
        match cmd.as_str() {
            "probe" => probe(&t),
            "sniff" => {
                let secs = path.and_then(|s| s.parse().ok()).unwrap_or(12);
                sniff_upgrade(&t, secs)
            }
            "install" => {
                let path = path.ok_or_else(|| fm1_bridge::InstallError("missing .fwsc path".into()))?;
                let pkg = load_pkg(&path)?;
                if !yes {
                    confirm(
                        &format!(
                            "Install {} onto the attached FM-1? This replaces the running firmware.",
                            pkg.identity
                        ),
                        false,
                    )?;
                }
                let id = install_pkg(&pkg, &t, true, |s| println!("{s}"), |p| {
                    eprint!("\r{:.0}%", p * 100.0);
                    let _ = std::io::Write::flush(&mut std::io::stderr());
                })?;
                eprint!("\r100%\n");
                println!("Done: {id}");
                Ok(())
            }
            "install-bridge" | "restore-bridge" => {
                let path = path.ok_or_else(|| {
                    fm1_bridge::InstallError(
                        "missing FM-1CeptionBridge.fwsc (build from fm1-bridge/firmware)".into(),
                    )
                })?;
                let pkg = load_pkg(&path)?;
                if pkg.identity != BRIDGE_IDENTITY {
                    eprintln!("warning: expected identity {BRIDGE_IDENTITY}, package has {}", pkg.identity);
                }
                if !yes {
                    confirm("Install FM-1CeptionBridge as the home firmware?", false)?;
                }
                let id = install_pkg(&pkg, &t, true, |s| println!("{s}"), |_| {})?;
                println!("Bridge active: {id}");
                Ok(())
            }
            _ => usage(),
        }
    };

    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("error: {e}");
            ExitCode::FAILURE
        }
    }
}