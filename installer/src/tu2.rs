//! Optional extras from the player's own console packages: Title Update 2 and
//! Marketplace DLC. Packages are told apart by their contents, so the player
//! only has to pick them. With the title update there, a second exe is built.

use crate::fsx;
use crate::report::{Reporter, sha256_file};
use anyhow::{Context, Result, bail};
use std::collections::HashMap;
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::time::SystemTime;

const TU2_SHA256: &str = "10d3b95c630f774d376ff504574e6107457a0a24768079d69bdd343bef88bb68";
const TU2_SIZE: u64 = 4_198_400;
const TITLE_ID: [u8; 4] = [0x45, 0x41, 0x09, 0x15];

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Package {
    Dlc,
    TitleUpdate,
}

impl Package {
    fn folder(self) -> &'static str {
        match self {
            Package::Dlc => "dlc/00000002",
            Package::TitleUpdate => "dlc/000B0000",
        }
    }
}

/// What a file is, from its package header.
fn header_kind(h: &[u8]) -> Option<Package> {
    if h.len() < 0x364
        || !(h.starts_with(b"LIVE") || h.starts_with(b"PIRS"))
        || h[0x360..0x364] != TITLE_ID
    {
        return None;
    }
    match h[0x344..0x348] {
        [0, 0, 0, 2] => Some(Package::Dlc),
        [0, 0x0B, 0, 0] => Some(Package::TitleUpdate),
        _ => None,
    }
}

pub fn identify(p: &Path) -> Result<Package> {
    let name = p.file_name().unwrap_or_default().to_string_lossy();
    let mut h = Vec::new();
    fs::File::open(p)
        .with_context(|| format!("could not open {}", p.display()))?
        .take(0x364)
        .read_to_end(&mut h)?;
    match header_kind(&h) {
        Some(Package::TitleUpdate) if !is_tu2(p) => bail!(
            "{name} is a Fight Night Champion title update, but not Title Update 2 for the US/EU disc."
        ),
        // The game looks a DLC package up by its original name.
        Some(Package::Dlc) if name.len() != 42 || !name.bytes().all(|c| c.is_ascii_hexdigit()) => {
            bail!("{name} is DLC, but needs its original 42-character file name.")
        }
        Some(k) => Ok(k),
        None => bail!("{name} is not a Fight Night Champion title update or DLC package."),
    }
}

fn is_tu2(p: &Path) -> bool {
    fs::metadata(p).is_ok_and(|m| m.len() == TU2_SIZE)
        && sha256_file(p).is_ok_and(|h| h.eq_ignore_ascii_case(TU2_SHA256))
}

/// Copies the picked packages to the folders the game and Setup read.
pub fn add_packages(r: &Reporter, dir: &Path, packages: &[PathBuf]) -> Result<()> {
    for p in packages {
        let to = dir.join(identify(p)?.folder());
        fs::create_dir_all(&to)?;
        let to = to.join(p.file_name().context("not a file")?);
        if !to.exists() {
            fs::copy(p, &to).with_context(|| format!("could not copy {}", p.display()))?;
        }
        r.log(format!("Added {}", to.display()));
    }
    Ok(())
}

/// The title update package in the install folder, if there is one.
pub fn package(dir: &Path) -> Option<PathBuf> {
    fs::read_dir(dir.join(Package::TitleUpdate.folder()))
        .ok()?
        .flatten()
        .map(|e| e.path())
        .find(|p| is_tu2(p))
}

/// default.xexp out of the package: one file in blocks 1..=1006, with the
/// package's hash tables between them.
fn extract_patch(b: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(0x3EE * 4096);
    for i in 1..=0x3EEusize {
        let n = i + 12 + i / 170 + usize::from(i >= 170);
        out.extend_from_slice(&b[n * 4096..(n + 1) * 4096]);
    }
    out
}

/// {"disc address": "TU2 address", ...}, both as 8 hex digits.
fn parse_map(json: &str) -> HashMap<String, String> {
    let s: Vec<&str> = json.split('"').skip(1).step_by(2).collect();
    s.as_chunks::<2>()
        .0
        .iter()
        .map(|c| (c[0].to_string(), c[1].to_string()))
        .collect()
}

/// Moves the disc's addresses (sub_82xxxxxx, 0x82xxxxxx) to TU2's.
fn remap(s: &str, map: &HashMap<String, String>) -> String {
    let mut out = String::with_capacity(s.len());
    let mut rest = s;
    while let Some(i) = [rest.find("sub_"), rest.find("0x")]
        .into_iter()
        .zip([4, 2])
        .filter_map(|(at, len)| Some(at? + len))
        .min()
    {
        out.push_str(&rest[..i]);
        rest = &rest[i..];
        if let Some(to) = rest.get(..8).and_then(|h| map.get(h)) {
            out.push_str(to);
            rest = &rest[8..];
        }
    }
    out + rest
}

const EXE_DIR: &str = "auto exe_dir = rex::filesystem::GetExecutableFolder();";
const TU2_GAME_ROOT: &str = r#"
    if (paths.game_data_root.empty() || !std::filesystem::exists(paths.game_data_root / "default.xexp"))
      paths.game_data_root = exe_dir.parent_path() / "build" / "tu2" / "game";
    if (!std::filesystem::exists(paths.game_data_root / "default.xexp"))
      throw std::runtime_error("Missing TU2 game folder. Run FNCReborn-Setup.exe again.");"#;

/// The TU2 version of one of project/src's files.
fn tu2_source(name: &str, text: &str, map: &HashMap<String, String>) -> Result<String> {
    if !(name.ends_with(".cpp") || name.ends_with(".h")) {
        return Ok(text.to_string());
    }
    let mut s = remap(text, map);
    if name == "fnc_hooks.cpp" {
        s = s.replace("v0.0.0.3", "v0.0.2.3") + "\n#include \"fnc_bare_knuckles.inl\"";
    }
    if ["fnc_menu.cpp", "fnc_blaze.cpp", "fnc_hooks.cpp"].contains(&name) {
        s.insert_str(0, "#define FNC_TU2 1\n");
    }
    if name == "fnc_app.h" {
        if !s.contains(EXE_DIR) {
            bail!("fnc_app.h changed: update src/tu2.rs to match.");
        }
        s = s.replace(EXE_DIR, &format!("{EXE_DIR}{TU2_GAME_ROOT}"));
    }
    Ok(s)
}

fn write_changed(p: &Path, data: &[u8]) -> Result<()> {
    if fs::read(p).is_ok_and(|old| crate::source::same_text(&old, data)) {
        return Ok(());
    }
    if let Some(d) = p.parent() {
        fs::create_dir_all(d)?;
    }
    fs::write(p, data).with_context(|| format!("could not write {}", p.display()))
}

fn each_file(dir: &Path, f: &mut dyn FnMut(&Path) -> Result<()>) -> Result<()> {
    for e in fs::read_dir(dir)? {
        let p = e?.path();
        if p.is_dir() {
            each_file(&p, f)?;
        } else {
            f(&p)?;
        }
    }
    Ok(())
}

fn size_and_time(p: &Path) -> Option<(u64, SystemTime)> {
    let m = fs::metadata(p).ok()?;
    Some((m.len(), m.modified().ok()?))
}

/// The title update needs the disc files plus default.xexp in one folder.
/// Links to the files in dist/game take no space; copies are the fallback.
fn link_game(r: &Reporter, from: &Path, to: &Path) -> Result<()> {
    each_file(from, &mut |p| {
        r.check()?;
        let dst = to.join(p.strip_prefix(from)?);
        let have = size_and_time(&dst);
        if have.is_some() && have == size_and_time(p) {
            return Ok(());
        }
        if have.is_some() {
            fs::remove_file(&dst)?;
        }
        fs::create_dir_all(dst.parent().unwrap())?;
        if fs::hard_link(p, &dst).is_err() {
            fs::copy(p, &dst).with_context(|| format!("could not copy {}", p.display()))?;
        }
        Ok(())
    })
}

/// Everything the TU2 build needs, in build/tu2: the game files with the
/// patch, the recompiler settings and the project moved to TU2's addresses.
pub fn prepare(r: &Reporter, root: &Path, package: &Path) -> Result<PathBuf> {
    let t = root.join("build").join("tu2");
    r.status("Preparing Title Update 2");
    link_game(r, &root.join("dist").join("game"), &t.join("game"))?;
    let xexp = extract_patch(&fs::read(package)?);
    let xexp_path = t.join("game").join("default.xexp");
    if fs::read(&xexp_path).ok().as_deref() != Some(&xexp[..]) {
        fs::write(&xexp_path, &xexp)?;
    }
    write_changed(
        &t.join("config").join("fnc_manifest.toml"),
        &fs::read(root.join("config").join("tu2_manifest.toml"))?,
    )?;
    let map = parse_map(&fs::read_to_string(
        root.join("config").join("tu2_hooks.json"),
    )?);
    let project = root.join("project");
    each_file(&project, &mut |p| {
        let dst = t.join("project").join(p.strip_prefix(&project)?);
        let data = fs::read(p)?;
        let name = p.file_name().unwrap().to_string_lossy();
        if p.parent() == Some(&project.join("src")) {
            let s = tu2_source(&name, std::str::from_utf8(&data)?, &map)?;
            write_changed(&dst, s.as_bytes())
        } else {
            write_changed(&dst, &data)
        }
    })?;
    fsx::require(&xexp_path, "The title update patch")?;
    Ok(t)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn remaps_only_known_addresses() {
        let map = parse_map("{\n \"82D6CAE0\": \"82D71DA8\",\n \"82318818\": \"823180A0\"\n}");
        assert_eq!(map.len(), 2);
        assert_eq!(
            remap(
                "sub_82D6CAE0 0x82318818 __imp__sub_82D6CAE0 0x82000000 82D6CAE0 0x1 é",
                &map
            ),
            "sub_82D71DA8 0x823180A0 __imp__sub_82D71DA8 0x82000000 82D6CAE0 0x1 é"
        );
    }

    #[test]
    fn tells_packages_apart() {
        let mut h = vec![0u8; 0x364];
        h[..4].copy_from_slice(b"LIVE");
        h[0x360..].copy_from_slice(&TITLE_ID);
        h[0x347] = 2;
        assert_eq!(header_kind(&h), Some(Package::Dlc));
        h[0x344..0x348].copy_from_slice(&[0, 0x0B, 0, 0]);
        assert_eq!(header_kind(&h), Some(Package::TitleUpdate));
        h[0x360] = 0;
        assert_eq!(header_kind(&h), None);
        assert_eq!(header_kind(b"LIVE"), None);
    }

    #[test]
    fn the_packed_project_converts() {
        let map = crate::source::FILES
            .iter()
            .find(|(n, _)| *n == "config/tu2_hooks.json")
            .map(|(_, d)| parse_map(std::str::from_utf8(d).unwrap()))
            .unwrap();
        for (n, d) in crate::source::FILES {
            if let Some(name) = n.strip_prefix("project/src/") {
                tu2_source(name, std::str::from_utf8(d).unwrap(), &map).unwrap();
            }
        }
    }
}
