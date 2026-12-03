use std::{env, fs, path::PathBuf, process::Command};

fn main() {
    println!("cargo:rerun-if-changed=resources/app.rc");
    println!("cargo:rerun-if-changed=resources/lumilink.ico");
    println!("cargo:rerun-if-env-changed=RC");
    if !env::var("TARGET").unwrap_or_default().ends_with("windows-msvc") { return; }
    let compiler = env::var_os("RC").map(PathBuf::from).filter(|p| p.is_file()).or_else(|| {
        let root = PathBuf::from(env::var_os("ProgramFiles(x86)").unwrap_or_else(|| r"C:\Program Files (x86)".into())).join(r"Windows Kits\10\bin");
        let mut versions: Vec<_> = fs::read_dir(root).ok()?.filter_map(Result::ok).map(|e| e.path()).filter(|p|p.file_name().is_some_and(|n|n.to_string_lossy().starts_with("10."))).collect();
        versions.sort();
        versions.into_iter().rev().map(|p|p.join(r"x64\rc.exe")).find(|p|p.is_file())
    }).expect("Windows SDK resource compiler not found; install the SDK or set RC to rc.exe");
    let resources = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").unwrap()).join("resources");
    let output = PathBuf::from(env::var_os("OUT_DIR").unwrap()).join("lanclip-brand.res");
    let status = Command::new(compiler).current_dir(&resources).arg("/nologo").arg("/fo").arg(&output).arg(resources.join("app.rc")).status().expect("Cannot start Windows resource compiler");
    assert!(status.success(), "Windows icon resource compilation failed");
    println!("cargo:rustc-link-arg-bin=lanclip-pc={}",output.display());
}
