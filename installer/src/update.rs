// SPDX-License-Identifier: Apache-2.0
//! Fetch only stable Windows releases from this fork. The installer carries
//! its own matching source, build scripts and pinned toolchain information.
use crate::{
    config, fsx,
    pipeline::{GameSource, Options},
    report::{self, Reporter},
};
use anyhow::{Context, Result, ensure};
use semver::Version;
use serde_json::Value;
use std::{
    fs,
    io::{self, Read},
    path::{Path, PathBuf},
    process::Command,
    time::Duration,
};

const API: &str = "https://api.github.com/repos/isothetwink/FNCRebornOnline/releases/latest";
const PREFIX: &str = "https://github.com/isothetwink/FNCRebornOnline/releases/download/";
const SETUP: &str = "FNCReborn-Setup.exe";
const LIMIT: u64 = 128 * 1024 * 1024;

struct Release {
    version: Version,
    url: String,
    digest: String,
    zipped: bool,
}

fn parse(data: &Value) -> Result<Release> {
    ensure!(
        data["draft"] == false && data["prerelease"] == false,
        "Expected a published stable release"
    );
    let tag = data["tag_name"].as_str().context("Missing release tag")?;
    let tagged = Version::parse(tag.strip_prefix('v').unwrap_or(tag)).ok();
    let assets = data["assets"]
        .as_array()
        .context("Missing release assets")?;
    // The first public release used "Release" as its tag. Its ZIP carries the version.
    let mut direct = None;
    for a in assets {
        let name = a["name"].as_str().unwrap_or_default();
        let zipped = name != "FNCReborn-Setup.exe";
        let version = if zipped {
            let Some(v) = name
                .strip_prefix("FNCRebornOnline-v")
                .and_then(|s| s.strip_suffix("-Windows-x64.zip"))
            else {
                continue;
            };
            let v = Version::parse(v)?;
            ensure!(
                tagged.as_ref().is_none_or(|t| *t == v),
                "Release tag and ZIP version disagree"
            );
            v
        } else {
            let Some(v) = tagged.clone() else { continue };
            v
        };
        ensure!(version.pre.is_empty(), "Expected a stable version");
        let url = a["browser_download_url"]
            .as_str()
            .context("Missing asset URL")?;
        ensure!(
            url == format!("{PREFIX}{tag}/{name}"),
            "Unexpected GitHub download URL"
        );
        let digest = a["digest"]
            .as_str()
            .and_then(|d| d.strip_prefix("sha256:"))
            .context("GitHub did not supply an SHA-256 digest")?;
        ensure!(
            digest.len() == 64 && digest.bytes().all(|c| c.is_ascii_hexdigit()),
            "Invalid SHA-256 digest"
        );
        ensure!(
            matches!(a["size"].as_u64(), Some(1..=LIMIT)),
            "Invalid update size"
        );
        let release = Release {
            version,
            url: url.into(),
            digest: digest.to_ascii_lowercase(),
            zipped,
        };
        if zipped {
            return Ok(release);
        }
        direct = Some(release);
    }
    direct.context("No compatible Windows x64 Setup asset in the latest release")
}

fn latest() -> Result<Release> {
    let response = ureq::get(API)
        .set(
            "User-Agent",
            concat!("FNCReborn-Setup/", env!("CARGO_PKG_VERSION")),
        )
        .set("Accept", "application/vnd.github+json")
        .timeout(Duration::from_secs(20))
        .call()
        .context("Could not check GitHub. Retry Update or use Repair for the bundled version.")?;
    parse(&serde_json::from_reader(
        response.into_reader().take(2 * 1024 * 1024),
    )?)
}

fn unpack(zip: &Path, exe: &Path) -> Result<()> {
    let mut archive = zip::ZipArchive::new(fs::File::open(zip)?)?;
    let mut file = archive
        .by_name(SETUP)
        .context("The release ZIP is missing FNCReborn-Setup.exe")?;
    ensure!((1..=LIMIT).contains(&file.size()), "Invalid Setup size");
    let mut out = fs::File::create_new(exe)?;
    let size = io::copy(&mut (&mut file).take(LIMIT + 1), &mut out)?;
    ensure!(size == file.size(), "Unexpected Setup length");
    Ok(())
}

impl Release {
    fn fetch(&self, r: &Reporter, dir: &Path) -> Result<PathBuf> {
        let exe = dir.join(SETUP);
        let dest = if self.zipped {
            dir.join("release.zip")
        } else {
            exe.clone()
        };
        report::download(r, &self.url, &dest, Some(&self.digest))?;
        r.check()?;
        if self.zipped {
            unpack(&dest, &exe)?;
            fs::remove_file(dest)?;
        }
        Ok(exe)
    }
}

fn installed(dir: &Path) -> Option<Version> {
    fsx::read_text(&dir.join("build/stamps/source")).and_then(|s| Version::parse(&s).ok())
}

pub fn check_local(dir: &Path) -> Result<()> {
    if let Some(v) = installed(dir) {
        ensure!(
            v <= Version::parse(config::APP_VERSION)?,
            "Installed version {v} is newer than this Setup. Open FNCReborn-Setup.exe in the install folder."
        );
    }
    Ok(())
}

pub enum Action {
    Build,
    Restart,
    Message(String),
}

pub fn checkout(dir: &Path) -> bool {
    dir.join(".git").exists()
        && !dir.join("build/stamps/source").exists()
        && dir.join("project/src/fnc_lan.cpp").exists()
}

pub fn handoff(r: &Reporter, o: &Options) -> Result<Action> {
    r.open_log(&o.dir.join("build/setup.log"));
    r.status("Checking GitHub for updates");
    let release = latest()?;
    r.check()?;
    let version = &release.version;
    r.log(format!("Latest stable release: {version}"));
    if *version <= Version::parse(config::APP_VERSION)? {
        if checkout(&o.dir)
            || (installed(&o.dir) == Some(Version::parse(config::APP_VERSION)?)
                && o.packages.is_empty()
                && o.game == GameSource::None
                && fsx::read_text(&o.dir.join("build/stamps/setup-complete")).as_deref()
                    == Some(config::APP_VERSION))
        {
            return Ok(Action::Message(format!(
                "No newer Setup available. Latest GitHub release: {version}."
            )));
        }
        return Ok(Action::Build);
    }
    ensure!(
        installed(&o.dir).is_none_or(|v| v <= *version),
        "The installed version is newer than the published release."
    );
    r.status(format!("Downloading Setup {version}"));
    let root = o.dir.join("build/updates");
    fs::create_dir_all(&root)?;
    let stage = tempfile::Builder::new()
        .prefix("setup-")
        .tempdir_in(&root)?;
    let exe = release.fetch(r, stage.path())?;
    r.check()?;
    if checkout(&o.dir) {
        let _ = stage.keep();
        return Ok(Action::Message(format!(
            "Git working folder left unchanged. Setup {version} downloaded to {}",
            exe.display()
        )));
    }
    resume_command(&exe, o)
        .spawn()
        .context("Could not launch the verified Setup update")?;
    let _ = stage.keep();
    Ok(Action::Restart)
}

fn resume_command(exe: &Path, o: &Options) -> Command {
    let mut cmd = Command::new(exe);
    cmd.arg("--resume-update").arg("--dir").arg(&o.dir);
    if let GameSource::Iso(p) | GameSource::Folder(p) = &o.game {
        cmd.arg("--game").arg(p);
    }
    for p in &o.packages {
        cmd.arg("--add").arg(p);
    }
    if o.accept_license {
        cmd.arg("--accept-license");
    }
    cmd
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    fn fixture(tag: &str, name: &str) -> Value {
        json!({"tag_name":tag,"draft":false,"prerelease":false,"assets":[{"name":name,"browser_download_url":format!("{PREFIX}{tag}/{name}"),"size":120,"digest":format!("sha256:{}","a".repeat(64))}]})
    }
    #[test]
    fn legacy_and_versioned_assets() {
        let zip = "FNCRebornOnline-v1.1.0-Windows-x64.zip";
        assert_eq!(
            parse(&fixture("Release", zip)).unwrap().version,
            Version::new(1, 1, 0)
        );
        assert!(parse(&fixture("v1.1.0", zip)).unwrap().zipped);
        assert!(!parse(&fixture("v1.2.0", SETUP)).unwrap().zipped);
        assert!(parse(&fixture("v1.2.0", zip)).is_err());
    }
    #[test]
    fn rejects_untrusted_or_unpublished_assets() {
        for key in ["draft", "prerelease"] {
            let mut f = fixture("v1.2.0", SETUP);
            f[key] = json!(true);
            assert!(parse(&f).is_err());
        }
        for key in ["digest", "browser_download_url", "size"] {
            let mut f = fixture("v1.2.0", SETUP);
            f["assets"][0][key] = json!("invalid");
            assert!(parse(&f).is_err());
        }
    }
    #[test]
    fn handoff_keeps_install_and_packages() {
        let o = Options {
            dir: "Game folder".into(),
            game: GameSource::None,
            packages: vec!["Title Update".into(), "DLC".into()],
            desktop_shortcut: true,
            integrate: true,
            accept_license: true,
        };
        let cmd = resume_command(Path::new(SETUP), &o);
        assert_eq!(
            cmd.get_args().collect::<Vec<_>>(),
            [
                "--resume-update",
                "--dir",
                "Game folder",
                "--add",
                "Title Update",
                "--add",
                "DLC",
                "--accept-license"
            ]
        );
    }

    #[test]
    fn blocks_local_downgrade() {
        let tmp = tempfile::tempdir().unwrap();
        let stamps = tmp.path().join("build/stamps");
        fs::create_dir_all(&stamps).unwrap();
        fs::write(stamps.join("source"), "999.0.0").unwrap();
        assert!(check_local(tmp.path()).is_err());
        fs::write(stamps.join("source"), "1.1.0").unwrap();
        check_local(tmp.path()).unwrap();
    }

    #[test]
    #[ignore = "downloads the public release without executing it"]
    fn live_release() {
        let r = Reporter::new(None, Default::default(), true);
        let tmp = tempfile::tempdir().unwrap();
        let release = latest().unwrap();
        let path = release.fetch(&r, tmp.path()).unwrap();
        assert!(fs::read(path).unwrap().starts_with(b"MZ"));
    }
}
