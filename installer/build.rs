// Puts the game project's source inside the exe (src/source.rs unpacks it), so
// Setup is one file, and on Windows gives the exe the FNC Reborn icon.
use std::fmt::Write;
use std::path::Path;

/// What a player's install folder needs to build the game.
const SOURCE: &[&str] = &[
    "config",
    "patches",
    "project",
    "tools/xiso_extract",
    "README.md",
    "LICENSE",
    "NOTICE",
    "THIRD_PARTY_NOTICES.md",
];

fn add(root: &Path, rel: &str, out: &mut String) {
    // Written by the recompiler from the player's game: never packed.
    if rel == "config/generated" {
        return;
    }
    let p = root.join(rel);
    println!("cargo:rerun-if-changed={}", p.display());
    if p.is_dir() {
        let mut names: Vec<String> = std::fs::read_dir(&p)
            .unwrap()
            .map(|e| e.unwrap().file_name().into_string().unwrap())
            .collect();
        names.sort();
        for n in names {
            add(root, &format!("{rel}/{n}"), out);
        }
    } else {
        assert!(p.is_file(), "{} is missing", p.display());
        writeln!(
            out,
            "    ({rel:?}, include_bytes!({:?})),",
            p.to_str().unwrap()
        )
        .unwrap();
    }
}

fn main() {
    let root = Path::new(&std::env::var("CARGO_MANIFEST_DIR").unwrap())
        .parent()
        .unwrap()
        .to_path_buf();
    let mut out = String::from("pub const FILES: &[(&str, &[u8])] = &[\n");
    for s in SOURCE {
        add(&root, s, &mut out);
    }
    out += "];\n";
    let dest = Path::new(&std::env::var("OUT_DIR").unwrap()).join("source_files.rs");
    std::fs::write(dest, out).unwrap();

    #[cfg(windows)]
    {
        let mut res = winresource::WindowsResource::new();
        res.set_icon("../project/res/FNCReborn.ico");
        res.set("ProductName", "FNC Reborn Setup");
        res.set("FileDescription", "FNC Reborn Setup");
        if let Err(e) = res.compile() {
            println!("cargo:warning=no icon: {e}");
        }
    }
}
