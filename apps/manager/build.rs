use std::{env, ffi::OsStr, fs, path::{Component, Path, PathBuf}, process::Command};

#[path = "src/branding.rs"]
mod branding;
use branding::APP_NAME;

fn sdk_version(name: &str) -> Option<[u32; 4]> {
    let mut parts = name.split('.');
    let mut version = [0; 4];
    for value in &mut version {
        let part = parts.next()?;
        if part.is_empty() || !part.bytes().all(|b| b.is_ascii_digit()) {
            return None;
        }
        *value = part.parse().ok()?;
    }
    parts.next().is_none().then_some(version)
}

fn absolute_sdk_path(path: &Path) -> bool {
    path.is_absolute() && !path.components().any(|c| matches!(c, Component::ParentDir | Component::CurDir))
}

fn compiler_in_sdk(sdk: &Path, selected: Option<&str>) -> Option<PathBuf> {
    if !absolute_sdk_path(sdk) {
        return None;
    }
    let bin = sdk.join("bin");
    if let Some(name) = selected.map(|s| s.trim_end_matches(['\\', '/']))
        && sdk_version(name).is_some()
    {
        let compiler = bin.join(name).join("x64/rc.exe");
        if compiler.is_file() {
            return Some(compiler);
        }
    }
    fs::read_dir(bin).ok()?.flatten().filter_map(|entry| {
        let version = sdk_version(entry.file_name().to_str()?)?;
        let compiler = entry.path().join("x64/rc.exe");
        compiler.is_file().then_some((version, compiler))
    }).max_by_key(|(version, _)| *version).map(|(_, compiler)| compiler)
}

fn named(path: &Path, name: &str) -> bool {
    path.file_name().and_then(OsStr::to_str).is_some_and(|s| s.eq_ignore_ascii_case(name))
}

fn compiler_on_path(entry: PathBuf) -> Option<PathBuf> {
    // Do not execute a project/current-directory rc.exe or an unrelated PATH
    // shadow. Only accept the standard versioned Windows Kits SDK layout.
    if !absolute_sdk_path(&entry) || !named(&entry, "x64") {
        return None;
    }
    let version = entry.parent()?;
    sdk_version(version.file_name()?.to_str()?)?;
    let bin = version.parent()?;
    let kit = bin.parent()?;
    if !named(bin, "bin") || !named(kit, "10") || !named(kit.parent()?, "Windows Kits") {
        return None;
    }
    let compiler = entry.join("rc.exe");
    // A PATH-only discovery must point to a real file, not a symlink shadow.
    fs::symlink_metadata(&compiler).ok()?.is_file().then_some(compiler)
}

fn find_resource_compiler(
    sdk: Option<&Path>,
    selected: Option<&str>,
    path: Option<&OsStr>,
    program_files: Option<&Path>,
) -> Option<PathBuf> {
    sdk.and_then(|sdk| compiler_in_sdk(sdk, selected))
        .or_else(|| path.and_then(|path| env::split_paths(path).find_map(compiler_on_path)))
        .or_else(|| program_files.and_then(|root| compiler_in_sdk(&root.join("Windows Kits/10"), selected)))
}

fn main() {
    // Recompile changed source copies even when copied files retain old mtimes.
    println!("cargo:rerun-if-env-changed=ACTION75_SOURCE_DIGEST");
    println!("cargo:rerun-if-changed=../../assets/app.ico");
    println!("cargo:rerun-if-changed=src/branding.rs");
    println!("cargo:rerun-if-changed=manager.manifest");
    for variable in ["WindowsSdkDir", "WindowsSDKVersion", "PATH", "ProgramFiles(x86)"] {
        println!("cargo:rerun-if-env-changed={variable}");
    }
    if !env::var("TARGET")
        .unwrap_or_default()
        .contains("windows-msvc")
    {
        return;
    }
    let root = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").unwrap());
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    let icon = root
        .join("../../assets/app.ico")
        .canonicalize()
        .expect("application icon");
    let sdk = env::var_os("WindowsSdkDir").map(PathBuf::from);
    let selected = env::var("WindowsSDKVersion").ok();
    let path = env::var_os("PATH");
    let program_files = env::var_os("ProgramFiles(x86)").map(PathBuf::from);
    let compiler = find_resource_compiler(
        sdk.as_deref(), selected.as_deref(), path.as_deref(), program_files.as_deref(),
    ).unwrap_or_else(|| panic!(
        "Windows SDK x64 resource compiler (rc.exe) not found. Initialize the Visual Studio Developer shell or set WindowsSdkDir to the installed SDK. Checked WindowsSdkDir={sdk:?}, WindowsSDKVersion={selected:?}, Windows Kits SDK entries on PATH, and ProgramFiles(x86)={program_files:?}."
    ));
    let source = out.join("app.rc");
    let resource = out.join("app.res");
    let icon = icon.to_string_lossy().replace('\\', "/");
    let manifest = root
        .join("manager.manifest")
        .to_string_lossy()
        .replace('\\', "/");
    let version = env!("CARGO_PKG_VERSION");
    let numeric_version = concat!(
        env!("CARGO_PKG_VERSION_MAJOR"),
        ",",
        env!("CARGO_PKG_VERSION_MINOR"),
        ",",
        env!("CARGO_PKG_VERSION_PATCH"),
        ",0"
    );
    fs::write(
        &source,
        format!(
            r#"1 ICON "{icon}"
1 24 "{manifest}"
1 VERSIONINFO
FILEVERSION {numeric_version}
PRODUCTVERSION {numeric_version}
FILEOS 0x00040004
FILETYPE 0x1
BEGIN
    BLOCK "StringFileInfo"
    BEGIN
        BLOCK "040904B0"
        BEGIN
            VALUE "FileDescription", "{APP_NAME}\0"
            VALUE "FileVersion", "{version}\0"
            VALUE "OriginalFilename", "Action75Manager.exe\0"
            VALUE "ProductName", "{APP_NAME}\0"
            VALUE "ProductVersion", "{version}\0"
        END
    END
    BLOCK "VarFileInfo"
    BEGIN
        VALUE "Translation", 0x0409, 1200
    END
END
"#
        ),
    )
    .unwrap();
    let status = Command::new(&compiler)
        .arg("/nologo")
        .arg("/fo")
        .arg(&resource)
        .arg(source)
        .status()
        .unwrap_or_else(|error| panic!("Cannot execute Windows resource compiler {}: {error}", compiler.display()));
    assert!(status.success(), "Windows resource compiler {} exited with {status}", compiler.display());
    println!("cargo:rustc-link-arg-bins={}", resource.display());
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicUsize, Ordering};

    struct Fixture(PathBuf);
    impl Fixture {
        fn new() -> Self {
            static NEXT: AtomicUsize = AtomicUsize::new(0);
            let root = env::temp_dir().join(format!("action75-sdk-discovery-{}-{}",
                std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
            fs::create_dir(&root).unwrap();
            Self(root)
        }
        fn file(&self, relative: &str) -> PathBuf {
            let path = self.0.join(relative);
            fs::create_dir_all(path.parent().unwrap()).unwrap();
            fs::write(&path, b"fixture, never executed").unwrap();
            path
        }
    }
    impl Drop for Fixture {
        fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); }
    }

    #[test]
    fn alternate_sdk_and_explicit_version_precede_other_discovery() {
        let fixture = Fixture::new();
        let selected = fixture.file("alternate/bin/10.0.19041.0/x64/rc.exe");
        let newer = fixture.file("alternate/bin/10.0.26100.0/x64/rc.exe");
        let path_rc = fixture.file("path/Windows Kits/10/bin/10.0.99999.0/x64/rc.exe");
        let program_rc = fixture.file("program/Windows Kits/10/bin/10.0.99999.0/x64/rc.exe");
        let path = env::join_paths([path_rc.parent().unwrap(), program_rc.parent().unwrap()]).unwrap();
        let sdk = fixture.0.join("alternate");
        let program = fixture.0.join("program");
        assert_eq!(find_resource_compiler(Some(&sdk), Some("10.0.19041.0\\"),
            Some(&path), Some(&program)), Some(selected));
        assert_eq!(find_resource_compiler(Some(&sdk), None, Some(&path), Some(&program)), Some(newer));
    }

    #[test]
    fn numeric_version_and_x64_file_required() {
        let fixture = Fixture::new();
        let old = fixture.file("sdk/bin/10.0.9999.0/x64/rc.exe");
        let newest = fixture.file("sdk/bin/10.0.10000.0/x64/rc.exe");
        fixture.file("sdk/bin/10.0.99999.0/x86/rc.exe");
        fixture.file("sdk/bin/not-a-version/x64/rc.exe");
        fs::create_dir_all(fixture.0.join("sdk/bin/10.0.99999.0/x64/rc.exe")).unwrap();
        let sdk = fixture.0.join("sdk");
        assert_eq!(find_resource_compiler(Some(&sdk), None, None, None), Some(newest.clone()));
        assert_eq!(find_resource_compiler(Some(&sdk), Some("10.0.9999.0/"), None, None), Some(old));
        assert_eq!(find_resource_compiler(Some(&sdk), Some("../not-a-version"), None, None), Some(newest));
    }

    #[test]
    fn path_fallback_ignores_cwd_shadows_and_non_sdk_paths() {
        let fixture = Fixture::new();
        let shadow = fixture.file("shadow/rc.exe");
        let wrong_arch = fixture.file("Windows Kits/10/bin/10.0.26100.0/x86/rc.exe");
        let bad_version = fixture.file("Windows Kits/10/bin/latest/x64/rc.exe");
        let valid = fixture.file("alternate/Windows Kits/10/bin/10.0.26100.0/x64/rc.exe");
        let path = env::join_paths([Path::new("."), shadow.parent().unwrap(),
            wrong_arch.parent().unwrap(), bad_version.parent().unwrap(),
            valid.parent().unwrap()]).unwrap();
        assert_eq!(find_resource_compiler(None, None, Some(&path), None), Some(valid));
        let only_bad = env::join_paths([Path::new("."), shadow.parent().unwrap(),
            wrong_arch.parent().unwrap(), bad_version.parent().unwrap()]).unwrap();
        assert_eq!(find_resource_compiler(None, None, Some(&only_bad), None), None);
    }

    #[cfg(unix)]
    #[test]
    fn path_only_sdk_rc_symlink_shadow_is_rejected() {
        use std::os::unix::fs::symlink;
        let fixture = Fixture::new();
        let shadow = fixture.file("shadow/rc.exe");
        let sdk_bin = fixture.0.join("Windows Kits/10/bin/10.0.26100.0/x64");
        fs::create_dir_all(&sdk_bin).unwrap();
        symlink(shadow, sdk_bin.join("rc.exe")).unwrap();
        let path = env::join_paths([sdk_bin]).unwrap();
        assert_eq!(find_resource_compiler(None, None, Some(&path), None), None);
    }

    #[test]
    fn absent_or_invalid_sdk_environment_falls_back_without_relative_execution() {
        let fixture = Fixture::new();
        let official = fixture.file("program/Windows Kits/10/bin/10.0.26100.0/x64/rc.exe");
        let program = fixture.0.join("program");
        let missing = fixture.0.join("missing");
        assert_eq!(find_resource_compiler(Some(&missing), None, None, Some(&program)), Some(official.clone()));
        assert_eq!(find_resource_compiler(Some(Path::new(".")), None, None, Some(&program)), Some(official));
        assert_eq!(find_resource_compiler(Some(&missing), None, None, None), None);
    }
}
