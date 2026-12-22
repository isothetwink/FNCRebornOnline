# FNC Reborn Setup

`FNCReborn-Setup` installs and updates FNC Reborn on Windows. It builds the
game on the player's own PC from their own disc image or game folder. Neither
the program nor the release contains game code.

What it does:

1. Downloads a portable build toolchain into the install folder
   (`build/toolchain`, on the same drive as the game): LLVM/clang 19.1.5 (only
   the parts the build uses, about 0.7 GB), CMake, Ninja, and Microsoft's C++
   headers and libraries through [xwin](https://github.com/Jake-Shadle/xwin).
   The player accepts Microsoft's license for those in the window. Every
   download is checked against a SHA-256 hash in `src/config.rs` and unpacked
   by Setup itself. Nothing is installed system-wide, and Visual Studio is not
   needed. Portable Git is downloaded when Git is missing, and the Visual C++
   runtime is installed when it is missing. Setup stops early when the drive
   has too little free space for what is still missing.
2. Unpacks the project's source, which is inside the exe (`build.rs` packs it,
   `src/source.rs` unpacks it). Only files that differ are written, and setup
   scripts from earlier versions are removed. A git work folder is built as it
   is and never written over.
3. Extracts the disc image, or copies a folder with the game files, to
   `dist/game`.
4. Builds the ReXGlue SDK with `patches/rexglue-sdk.patch`, recompiles
   `default.xex`, builds the game and copies it to `dist` with the default
   settings. Each step is skipped when its inputs have not changed.
5. Adds the DISPLAY tab to the game's Settings screen in the player's own
   `fe.big` (`src/display_tab.rs`; the original is kept as `fe.big.orig`), and
   creates shortcuts.
6. Adds the title update and DLC packages the player picked, and builds the
   Title Update 2 version when its package is there (`src/tu2.rs`).

## Command line

```
FNCReborn-Setup --cli --dir <folder> [--game <.iso, default.xex or folder>]
                [--add <package>]... --accept-license [--no-shortcut]
FNCReborn-Setup --sdk-only <source folder> --accept-license
```

## GitHub updates

The GUI's Update button reads the latest published stable release of
`isothetwink/FNCRebornOnline`. Bump the Cargo package version for each release
and tag the matching commit `vX.Y.Z`. Attach `FNCReborn-Setup.exe` or
`FNCRebornOnline-vX.Y.Z-Windows-x64.zip` containing that file at the root.
Setup verifies GitHub's SHA-256 asset digest before using either format.
Repair, fresh installs and CLI builds use the local bundle.

Run `cargo test --release live_release -- --ignored` to download and validate
the public release without launching it.

## Building

```
cd installer
cargo test --release
cargo build --release
```

Rebuild it after changing anything in `project`, `config` or `patches`: the exe
carries that source.

CI builds the program and attaches `FNCReborn-Setup.exe` to every published
release (`.github/workflows/setup-app.yml`).
