# Software update

The manager discovers a newer installer and resumes playback after applying it.

## Sub-features

- `update-installed` verifies a version transition from an installed baseline.
- `update-restore` verifies playback restoration and rollback from an updater failure.
- `update-manual-download` verifies the official browser download links after automatic update failure.

## How to get to it (user POV)

- Open 设置 and choose 检查更新, then 立即更新.
- Reopen 设置 and confirm the version after installation.

## Driving it with the installed-update harness

Preconditions: a staged wallpaper library (`$library`), two distinct test versions and a scratch path (`$work`). Use the QA registration and an isolated user or desktop as documented by the harness.

- Run `python tools/verify-installed-update.py build --work $work --wallpapers $library --from-version 0.4.2 --to-version 0.4.3` to prepare the QA pair. Run `python tools/verify-installed-update.py run --work $work --playing`, then repeat with `--simulate-lock` to exercise failure. Capture the success and rollback receipts. Compare persistent playback state across the upgrade.
- To verify the UI entry point, record 设置 before the click, the new version after rebooting the app, and the restored playback status.
- With game input compatibility active, click 立即更新 and verify the same manager begins downloading. When the old player exits for installation, its game input process must exit. After installation, verify playback resumes at ordinary privilege.
- For the failure route, use a QA feed whose advertised installer is absent. Require the fallback dialog to show both official download buttons, and verify the version in the link when one was already discovered.
- To verify the live feed, record the actual source, version, and verified digest. The fixture update feed and the public feed cover distinct paths.

## Gotchas

- Checking for a newer version does not verify applying it.
- The QA installer identity prevents the fixture from replacing the user's installed build.
