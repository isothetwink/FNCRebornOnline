// SPDX-License-Identifier: Apache-2.0
//! FNC Reborn Setup: the one program that installs, updates and repairs FNC
//! Reborn. It carries the project's source, downloads a portable build
//! toolchain (no Visual Studio) and builds the game from the player's own disc.
#![windows_subsystem = "windows"]

mod config;
mod display_tab;
mod fsx;
mod gui;
mod pipeline;
mod platform;
mod report;
mod source;
mod tools;
mod tu2;
mod update;

use pipeline::{GameSource, Options};
use report::Reporter;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;

const HELP: &str = "FNC Reborn Setup

Without options the setup window opens. Command line use:
  FNCReborn-Setup --cli --dir <folder> [--game <.iso, default.xex or folder>]
                  [--add <package>]... --accept-license [--no-shortcut]

  --dir <folder>       install folder (a new one, or your FNC Reborn folder)
  --game <path>        your Fight Night Champion (Xbox 360) disc image, or the
                       folder with your game files (default.xex, databigs)
  --add <package>      your Title Update 2 or a DLC package (can be repeated)
  --accept-license     accept the Microsoft Visual Studio license terms for the
                       C++ headers and libraries that are downloaded
  --no-shortcut        no desktop shortcut
  --no-integration     no shortcuts or menu entries at all, and the folder is
                       not remembered (for test builds)
  --sdk-only <src>     only build the toolchain, the SDK and the recompiler
                       for a source folder (for CI; no game files needed)";

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let has = |f: &str| args.iter().any(|a| a.eq_ignore_ascii_case(f));
    let values = |f: &str| -> Vec<PathBuf> {
        args.windows(2)
            .filter(|w| w[0].eq_ignore_ascii_case(f))
            .map(|w| std::path::absolute(&w[1]).unwrap_or_else(|_| PathBuf::from(&w[1])))
            .collect()
    };
    let value = |f: &str| values(f).into_iter().next();
    if has("--cli") || has("--help") || has("-h") || has("--sdk-only") {
        platform::attach_console();
        std::process::exit(cli(&has, &value, values("--add")));
    }

    let resume = has("--resume-update");
    // A disc image, game folder or package dropped onto the exe.
    let dropped = args
        .iter()
        .filter(|a| !resume && !a.starts_with("--"))
        .map(PathBuf::from)
        .filter(|p| p.exists())
        .collect();
    let options = eframe::NativeOptions {
        viewport: eframe::egui::ViewportBuilder::default()
            .with_title("FNC Reborn Setup")
            .with_inner_size([660.0, 430.0])
            .with_min_inner_size([560.0, 380.0]),
        ..Default::default()
    };
    let _ = eframe::run_native(
        "FNC Reborn Setup",
        options,
        Box::new(move |cc| {
            cc.egui_ctx.set_theme(eframe::egui::Theme::Dark);
            let mut app = gui::SetupApp::new(dropped);
            if resume && let Some(dir) = value("--dir") {
                app.resume(
                    &cc.egui_ctx,
                    dir,
                    value("--game"),
                    values("--add"),
                    has("--accept-license"),
                );
            }
            Ok(Box::new(app))
        }),
    );
}

/// Returns the exit code.
fn cli(
    has: &dyn Fn(&str) -> bool,
    value: &dyn Fn(&str) -> Option<PathBuf>,
    packages: Vec<PathBuf>,
) -> i32 {
    if has("--help") || has("-h") {
        println!("{HELP}");
        return 0;
    }
    let r = Reporter::new(None, Arc::new(AtomicBool::new(false)), true);
    let result = if let Some(src) = value("--sdk-only") {
        pipeline::sdk_only(&r, &src, has("--accept-license"))
    } else {
        let Some(dir) = value("--dir") else {
            eprintln!("--dir is needed.\n\n{HELP}");
            return 2;
        };
        let o = Options {
            dir,
            game: value("--game").map_or(GameSource::None, GameSource::from_path),
            packages,
            desktop_shortcut: !has("--no-shortcut"),
            integrate: !has("--no-integration"),
            accept_license: has("--accept-license"),
        };
        if let Err(e) = pipeline::validate(&o) {
            eprintln!("{e:#}");
            return 2;
        }
        pipeline::run_all(&r, &o)
    };
    let code = i32::from(result.is_err());
    r.log(result.unwrap_or_else(|e| format!("ERROR: {e:#}")));
    r.close_log();
    code
}
