# Wallpaper import

The manager imports a wallpaper into its library and can select it again after a restart.

## Sub-features

- `import-library` imports through the actual file picker and checks library persistence.
- `import-elevated` checks the prompt and compares the result with ordinary startup.
- `import-online` browses the official catalogue, verifies the download, and checks local library persistence.

## How to get to it (user POV)

- Open 壁纸库 and click 导入.
- Select a supported file in the Windows file picker.
- Open 壁纸库 → 在线壁纸 and choose 获取 on a wallpaper that is absent from the test library.

## Driving it with the release QA harness

Preconditions: a build receipt (`$receipt`) from `tools/release_build.py`, Inno Setup, a staged library (`$library`), and an evidence directory (`$proof`). The harness creates a disposable QA app identity.

- Run `python tools/verify-release.py --receipt $receipt --wallpapers $library --output-dir $proof --skip-performance`. The harness opens the actual launcher and file picker on its isolated Windows desktop. Inspect `verification.json` in the generated run directory.
- For an interactive run, check that the imported entry appears, reopens after manager restart, and is stored under the QA root. Capture the picker action and a second read of the library.
- For the elevated route, trigger 导入 in the elevated QA manager. Cancel once, then select a file type and choose 继续导入. Require the matching native picker to open after the ordinary manager starts. Check that the old playback state survives the handoff.
- For the online route, select 获取 for 磁流体 in an isolated library that does not contain it. Require its manifest to appear locally and confirm it is present after reopening the manager. Check that the active wallpaper remains the same. Run `cargo test --manifest-path apps/manager/Cargo.toml --bin Action75Manager public_sources_serve_the_same_verified_catalog_package -- --ignored` to exercise downloads from both public sources directly.

## Gotchas

- Selecting a wallpaper for offscreen rendering does not exercise the import picker.
- Use disposable state before testing overwrite or reinstall.
