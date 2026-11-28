---
name: verify
description: Verify the Windows Action75 Wallpaper manager, native player, input response, wallpaper imports, and updates with isolated test runs and retained evidence.
---

# Verify Action75 Wallpaper

Read [the feature map](features/README.md) and follow the matching route. Run the commands from the repository root in PowerShell.

## Launch

Build the native player in a separate output directory:

```powershell
$build = Join-Path $env:TEMP 'Action75-verify-build'
.\tools\build-player.ps1 -BuildRoot $build
$player = Join-Path $build 'dist\Action75Native\Action75Native.exe'
```

Use the assembled `wallpapers-native/keycap-glow` from a matching QA build. The Windows workflow's Author SDK and Stage independently built native wallpapers steps produce this directory from a source checkout. The driver copies only that pack and the repository's default calibration into a fresh runtime. Python 3.11+ and Pillow are required.

## Doctor

```powershell
$pack = Join-Path $library 'keycap-glow'  # $library is the staged wallpaper library
python .agents/skills/verify/verify-input.py doctor --player $player --pack $pack
```

The read-only check prints the player, worker and DLL SHA-256, pack ID, and source tree revision. During launch, the driver also checks the named-pipe response belongs to its own process. It requires the requested pack active and a valid offscreen frame before measuring.

## Drive

```powershell
$proof = Join-Path $env:TEMP ('Action75-verify-' + [guid]::NewGuid().ToString('N'))
python .agents/skills/verify/verify-input.py first-frame --player $player --pack $pack --output $proof --hardware
```

Use the exact prerequisites and pack from [input and playback](features/input-playback.md). For UI import and the real updater, use the existing QA harnesses listed in the feature map.

## Evidence

Keep the exact invocation, JSON, visual evidence and any reproduction logs. Include the renderer, input source and whether the run has a physical output. The first-frame diagnostic measures submission from a test trigger. Display presentation and physical key input require their own evidence on the interactive desktop. An offscreen proof can verify effect rendering but cannot establish physical-screen output.

## Cleanup

The trace session stops the player it started and removes its fresh runtime. The new output directory remains. Verify there is no leftover test PID before handing off evidence. For install and UI tests, follow the existing scripts' cleanup and use their disposable installer identity.

## Helpers

Run `python .agents/skills/verify/verify-input.py --help` for the supported commands. The script reuses the player trace session and never attaches to a running production instance.
