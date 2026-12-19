use std::env;
use std::path::PathBuf;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=assets/icon.ico");
    println!("cargo:rerun-if-changed=assets/app.rc");

    let target = env::var("TARGET").unwrap_or_default();
    if !target.contains("windows") {
        return;
    }

    let manifest_dir = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap());
    let out_dir = PathBuf::from(env::var("OUT_DIR").unwrap());
    let rc_path = manifest_dir.join("assets").join("app.rc");
    let res_obj = out_dir.join("app_icon.o");

    // Prefer portable llvm-mingw windres under _toolchain/
    let portable_windres = manifest_dir
        .parent()
        .map(|p| p.join("_toolchain").join("llvm-mingw").join("bin").join("x86_64-w64-mingw32-windres.exe"))
        .filter(|p| p.exists());

    let windres = portable_windres
        .map(|p| p.to_string_lossy().to_string())
        .unwrap_or_else(|| "windres".to_string());

    let status = Command::new(windres)
        .args([
            "-I",
            manifest_dir.join("assets").to_str().unwrap(),
            "-O",
            "coff",
            "-o",
            res_obj.to_str().unwrap(),
            rc_path.to_str().unwrap(),
        ])
        .status();

    if let Ok(st) = status {
        if st.success() {
            println!("cargo:rustc-link-arg-bins={}", res_obj.display());
        }
    }
}
