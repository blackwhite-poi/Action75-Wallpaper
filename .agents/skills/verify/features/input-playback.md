# Input and playback

The player displays a wallpaper and reacts to keys from the selected device.

## Sub-features

- `input-first-frame` measures the real renderer's response to a test trigger and checks the captured pixels.
- `input-physical` checks key and Fn effects on the physical secondary display.
- `input-game` checks effects while an elevated window has focus.

## How to get to it (user POV)

- In 设备与输出, select the Action75 keyboard and secondary display.
- In 壁纸库, activate 键影 and press A or tap and release Fn.
- Enable game-compatible input and repeat with an elevated window focused.

## Driving it with the player trace

Preconditions: use a built player and a built 键影 pack with its `wallpaper.dll`. Use a fresh evidence directory. An attached action-capable Action75 and an interactive test instance are needed for physical checks.

- Set `$pack` to the built `wallpapers-native/keycap-glow` directory. Run the doctor and first-frame commands in the driver. Require a visibly different render, nonzero accepted triggers and a recorded first submission for both keys.
- For the physical path, launch a QA copy through the manager, select 键影, and tap A then Fn three times each. Capture the visible output and read-only player status. Require one visible effect per tap. Repeat with game-compatible mode enabled and a confirmed elevated window focused.
- Repeat the installed version's native keyboard regression with `ctest --test-dir (Join-Path $build 'build') -C Release -R '^native_mapping_input$' --output-on-failure --no-tests=error` after building with `-Test`.

## Gotchas

- Fn on Action75 emits its standalone effect on release.
- The trace uses real renderer code and synthetic diagnostic input. It cannot verify Raw Input delivery or display scan-out.
- Compare one input source at a time when both receive the same physical key.
