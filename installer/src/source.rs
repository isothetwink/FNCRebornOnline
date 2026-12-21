//! The game project's source, carried inside this program (see build.rs).

use crate::fsx;
use crate::report::{Reporter, capture};
use crate::tools::Toolchain;
use anyhow::{Context, Result};
use std::fs;
use std::path::Path;

include!(concat!(env!("OUT_DIR"), "/source_files.rs"));

/// Setup files of earlier versions; this program replaces all of them.
const OBSOLETE: &[&str] = &[
    "setup.bat",
    "install.bat",
    "update.bat",
    "build-tu2.bat",
    "INSTALL.txt",
    "UPDATE.txt",
    "TU2.txt",
    "DLC.txt",
    "scripts/setup.ps1",
    "scripts/update.ps1",
    "scripts/build-tu2.ps1",
];

/// Equal apart from Windows / Unix line ends.
pub fn same_text(a: &[u8], b: &[u8]) -> bool {
    a == b
        || a.iter()
            .filter(|c| **c != b'\r')
            .eq(b.iter().filter(|c| **c != b'\r'))
}

/// A git checkout someone works in: Setup builds what is there and never
/// writes over it. The official release (a clean checkout from before LAN
/// play) is an ordinary install and gets this program's source.
fn is_work_folder(tc: &Toolchain, dir: &Path) -> bool {
    if !dir.join(".git").exists() || dir.join("build/stamps/source").exists() {
        return false;
    }
    if dir.join("project/src/fnc_lan.cpp").exists() {
        return true;
    }
    let mut c = tc.env.command(&tc.git);
    c.args(["-c", "safe.directory=*", "-C"])
        .arg(dir)
        .args(["diff", "--numstat", "HEAD"]);
    // Can't tell: leave the folder's files alone.
    capture(&mut c).is_none_or(|s| !s.is_empty())
}

/// Brings the source in `dir` to this program's version. Only files that
/// differ are written, so the build only redoes what they touch.
pub fn unpack(r: &Reporter, tc: &Toolchain, dir: &Path) -> Result<()> {
    if is_work_folder(tc, dir) {
        r.log("This folder is a git work folder: building the source in it as it is.");
        return Ok(());
    }
    r.status("Unpacking FNC Reborn");
    write_files(r, dir)?;
    for old in OBSOLETE {
        let _ = fs::remove_file(dir.join(old));
    }
    // Only goes when empty.
    let _ = fs::remove_dir(dir.join("scripts"));
    fsx::write_text(&dir.join("build/stamps/source"), crate::config::APP_VERSION)
}

fn write_files(r: &Reporter, dir: &Path) -> Result<()> {
    let mut n = 0;
    for (rel, data) in FILES {
        let p = dir.join(rel);
        if fs::read(&p).is_ok_and(|old| same_text(&old, data)) {
            continue;
        }
        if let Some(d) = p.parent() {
            fs::create_dir_all(d)?;
        }
        fs::write(&p, data).with_context(|| format!("could not write {}", p.display()))?;
        r.log(format!("  {rel}"));
        n += 1;
    }
    r.log(format!("{n} of {} source files updated.", FILES.len()));
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn carries_the_project_and_no_game_files() {
        for want in [
            "project/CMakeLists.txt",
            "project/src/fnc_lan.cpp",
            "project/src/fnc_blaze.cpp",
            "config/sdk_commit.txt",
            "config/tu2_hooks.json",
            "patches/rexglue-sdk.patch",
            "tools/xiso_extract/xiso_extract.cpp",
        ] {
            assert!(FILES.iter().any(|(n, _)| *n == want), "{want}");
        }
        for (n, d) in FILES {
            assert!(!n.contains("generated"), "{n}");
            assert!(d.len() < 1 << 20, "{n} is too big to be source");
            for magic in [b"XEX2", b"LIVE", b"PIRS", b"BIGF"] {
                assert!(!d.starts_with(magic), "{n}");
            }
        }
    }

    #[test]
    fn line_ends_do_not_count_as_a_change() {
        assert!(same_text(b"a\r\nb\n", b"a\nb\r\n"));
        assert!(!same_text(b"a\nb", b"a\nc"));
    }
}
