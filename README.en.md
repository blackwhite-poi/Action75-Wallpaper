# Action75 Wallpaper

[简体中文](README.md) · **English**

Bring every keystroke to life on your Action75 keyboard display. Press a key to light up a star, shatter glass, or splash watercolor right beneath the corresponding key.

**[Download for Windows](https://github.com/blackwhite-poi/Action75-Wallpaper/releases/latest)** · [Browse online wallpapers](https://github.com/blackwhite-poi/Action75-Wallpaper-Library) · [Getting started](#getting-started) · [Troubleshooting](#troubleshooting) · [Create wallpapers](#create-and-import-your-own-wallpapers)

![Version 0.5.0 wallpaper library showing a live black hole preview, wallpaper selection, and controls for the accretion disk and keystroke-triggered stars](docs/images/library.png)

**The complete edition includes 52 interactive wallpapers.** It adds 31 designs to the original 21 and updates Water Ripple. The [four Christmas wallpapers](CHRISTMAS-LICENSE.txt) and [32 wallpapers in this collection](BUNDLE-LICENSE.txt) are distributed as closed-source packages, free for personal, non-commercial use. Commercial use requires prior written permission from the rights holder. Actual contents vary by installer version.

Select Black Hole, choose a different accretion disk color scheme in the common settings on the right, and press a few keys to see the stars light up. The live preview updates as you adjust the settings. Collapse the preview to make more room for browsing wallpapers.

## Getting started

**System requirements:** 64-bit Windows 10 (version 2004 or later) or Windows 11. Download the installer from **Assets** on the [Releases page](https://github.com/blackwhite-poi/Action75-Wallpaper/releases/latest), run it, and connect your keyboard.

The screenshots and some linked documentation are in Simplified Chinese. English descriptions of the interface are provided below alongside key Chinese labels to make the controls easier to find.

1. Press **Win + P** and select **Extend** to use the keyboard display as a separate monitor.
2. Launch the application. On the Connect Action75 (连接 Action75) screen, select the display on your keyboard. Its resolution is **1920 × 720**. Matching secondary displays are listed as keyboard-display candidates (键盘副屏候选). If the list is empty, check the Windows projection mode and cable connection, then refresh the devices (刷新设备).
3. Under Keyboard Input (键盘输入), select **Action75** and click Get Started (开始使用). Open the wallpaper library, choose a wallpaper, and press a few keys to try it.

<details>
<summary>View the initial connection screen</summary>

<img src="docs/images/setup.png" width="480" alt="Connect Action75 by selecting the 1920 × 720 secondary display and Action75 keyboard">

</details>

> [!IMPORTANT]
> **How to exit if you select the wrong display**  
> Enabling Prevent Mouse from Entering Keyboard Display (防止鼠标移入键盘副屏) blocks the mouse pointer from entering the selected display. If you select a regular monitor by mistake, you may be unable to use the mouse on that monitor. Press **Ctrl + Alt + Shift + Q** to exit the application completely, stop wallpaper playback, and release the mouse pointer. Reopen the application and choose the correct display under Devices & Output (设备与输出).

## Wallpapers and keystroke effects

| Black Hole | Shattered Glass | Fireworks |
| --- | --- | --- |
| ![Black hole and accretion disk in a nebula](docs/images/black-hole.jpg) | ![Radial cracks in dark blue glass](docs/images/glass-shatter.jpg) | ![Heart-shaped, golden pinwheel, blue-silver palm and star-petal dahlia fireworks above a mountain lake at dusk](docs/images/night-fireworks.jpg) |
| Press keys to light up stars. Adjust the size and position of the black hole. | A point of impact and spreading cracks appear where each key is pressed. Adjust their sizes independently. | Choose from 10 firework shapes, customize their playback order, and set how many keystrokes trigger each effect. |

| Watercolor Splash | Pixel Fluid Matrix | Silk Nebula |
| --- | --- | --- |
| ![Colorful water droplets on paper](docs/images/paintball-native.png) | ![Colorful fluid flowing through a dark pixel grid](docs/images/fluid-pixel-cursor.png) | ![Teal and blue ink patterns](docs/images/silk-nebula.png) |
| Each keystroke splashes droplets of watercolor that spread across the paper and fade. | Press keys or move the mouse to create flowing trails of color in the pixel grid. | Press keys to send ripples through the teal and blue ink patterns. |

<details>
<summary>View 11 more standard wallpapers</summary>

Afterimage (余像), Carrier Wave (载波), Vermilion Imprint (朱砂拓印), Golden Veins (鎏金脉络), Soundwave Fabric (声纹织物), Key Shadows (键影), Eclipse Meridian (日蚀经线), Water Ripple (水波), Tidal Glass (潮汐玻璃), Fluid Splash (流体溅射), and Patatap.

</details>

## Using wallpapers

- **Search and favorites:** Click the magnifying glass to the right of the category bar to open search. Hover over a thumbnail and click the heart in the upper-right corner, then enable Favorites Only (只看喜欢). Favorites work with both category filters and search.
- **Reorder wallpapers:** Drag a thumbnail and release it when the insertion line appears. The order is preserved when you reopen the application.
- **Online wallpapers:** Open Online Wallpapers (在线壁纸), select a design, and click Download and Import (下载并导入). If you already have a ZIP file or a local folder, use Import (导入) directly.

### Use your own image or video as a background

1. In the wallpaper library, choose Import → Video or Image (导入 → 视频或图片). Select the imported media to adjust brightness, hue, saturation, scale, and position. Videos loop without sound.
2. Enable **Use as Background Media (作为背景媒体)**, then switch back to an interactive wallpaper.
3. Reduce the interactive wallpaper's background opacity. To keep only the keystroke effects, set the background to 0% and the main subject or foreground to 100%.

Background media is visible only in transparent regions. All interactive wallpapers share the same background media selection. Select another image or video as the background to replace it. To remove the background, return to the selected image or video and clear the option.

### Import wallpapers created by others

1. Open the [Action75 Wallpaper Library](https://github.com/blackwhite-poi/Action75-Wallpaper-Library), select a wallpaper, and download its corresponding Chinese-language ZIP package.
2. In the wallpaper library, choose **Import → ZIP Files (Multiple Selection)** (导入 → ZIP 压缩包（可多选）). Hold Ctrl to select individual files or Shift to select a range, then click Open. Each ZIP should contain one wallpaper. For an extracted wallpaper, choose Import → Wallpaper Folder (导入 → 壁纸文件夹) and select the directory containing `manifest.json`.
3. After importing, select the new wallpaper's thumbnail. The controller displays the settings provided by that pack. Right-click the thumbnail to open its wallpaper folder or delete it.

Batch import validates each ZIP individually. Identical packages are skipped automatically. If a newer version of a wallpaper with the same ID exists, you can choose to update or skip it. A failed package does not prevent others from being imported. When importing finishes, click View Details (查看详情) to see failure reasons. Selecting Stop Import (停止导入) keeps all wallpapers already imported.

Native wallpaper packages may contain executable DLLs. Only download them from authors you trust.

### Background playback and updates

- **Background playback:** Wallpapers continue playing after the control panel is closed. Right-click the system tray icon to pause playback, configure launch at startup, or exit completely.
- **Resource usage:** Open Performance Monitor (性能监控) to check the player's resource usage. When comparing wallpapers, use the same resolution and input frequency.
- **Software updates:** The installed application checks for updates when the control panel opens and checks again every 24 hours while it remains open. You can also check manually in Settings (设置). When an update is available, click Update Now (立即更新). Playback pauses briefly during installation and resumes afterward with the previous wallpaper and settings.

## Devices & output

![Device and output settings: keyboard input, game compatibility and secondary-display settings on the left; main and keyboard display layout and mouse blocking status on the right](docs/images/devices.png)

The Keyboard Input (键盘输入) dropdown determines which keyboard triggers effects. The layout diagram on the right shows which display receives the wallpaper. After changing ports or reconnecting the keyboard, click Refresh Devices (刷新设备) in the upper-right corner of the diagram. If several secondary displays have a resolution of 1920 × 720, verify their actual positions. The primary display cannot be selected as the keyboard display.

To keep the mouse pointer on your regular monitors, enable Prevent Mouse from Entering Keyboard Display (防止鼠标移入键盘副屏). If a display overlap warning appears below the diagram, click Open Windows Display Settings (打开 Windows 显示设置), follow the arrows in the diagram to reposition the keyboard display, click Apply, and return to refresh the devices.

## Troubleshooting

| Problem | Solution |
| --- | --- |
| No keyboard-display candidates appear | Confirm that Windows recognizes the secondary display in Windows Display Settings. Press Win + P, select Extend, and refresh devices in the application. |
| The wallpaper plays, but keystrokes do not trigger effects | Under Devices & Output → Keyboard Input (设备与输出 → 键盘输入), select Action75 and test again. |
| Effects appear away from the corresponding keys | Open Key Calibration (键位校准), preview the fitted key positions, verify the alignment, and save. |
| Keystroke effects are missing only in games running as administrator | In Devices & Output, click Enable Game Input Compatibility (开启游戏输入兼容) and approve the Windows permission request. After successful activation, the application remembers your choice and requests activation automatically on the next launch; Windows may still require approval. Disable compatibility or select Cancel Automatic Activation (取消自动开启) to stop automatic requests. Wallpaper imports and software updates remain available as usual. |

## Source code

[Build and test](BUILDING.md) · [Apache-2.0](LICENSE) · [Third-party and asset licensing](LICENSING.md)

| What you want to explore | Where to look |
| --- | --- |
| Wallpaper library, settings, and keyboard and display selection | [Rust controller](apps/manager/) |
| How keystrokes trigger visuals and how frames are rendered to the secondary display | [C++ player](native/windows-player/) |
| Built-in wallpaper settings and how to add new designs | [Built-in wallpaper packages](wallpapers-native/) · [Examples](examples/) · [Authoring guide](skills/action75-wallpaper-author/SKILL.md) |
| Building, running tests, and packaging the installer | [Build guide](BUILDING.md) · [Tools](tools/) |

## Project and contributors

Action75 Wallpaper is developed by [blackwhite-poi](https://github.com/blackwhite-poi) in collaboration with [Codex](https://github.com/codex).

Bug reports and suggestions are welcome. Please include your application version, Windows version, wallpaper name, and steps to reproduce the problem. For display-related issues, a screenshot of Devices & Output, the display resolution, and projection mode can also help. You can copy diagnostic information from Settings. Please remove personal file paths before posting. [Report an issue](https://github.com/blackwhite-poi/Action75-Wallpaper/issues).

## Create and import your own wallpapers

A wallpaper is a self-contained folder. The player passes key coordinates and input events to the wallpaper, while the controller generates its settings panel from the package's parameter declarations. A simple keystroke animation can use illustrated frames; interactive characters or mini-games that maintain state can implement their own input logic and shaders.

| What you want to create | What you need |
| --- | --- |
| A hand-drawn animation that plays on each keystroke | A transparent PNG sprite sheet, a background image, and [sprite sheet settings](skills/action75-wallpaper-author/references/pack.md) such as the frame count and duration. |
| Particles that scatter, fall, or leave trails | Use Effekseer to create compatible CPU particle effects, and include the effect files and assets in the package. Multiple variants can use configurable [playback order and trigger intervals](skills/action75-wallpaper-author/references/playback.md). |
| Ferrofluid, interactive characters, or mini-games | Implement your own state, input, and rendering in C++ with D3D11 or D3D12, and compile to a Windows x64 DLL. See the [native interface and lifecycle](skills/action75-wallpaper-author/references/native.md). |

[Follow a keystroke animation example](docs/create-ring.md)

### Create wallpapers with the authoring skill

Give your development assistant the entire folder containing the [wallpaper authoring skill](skills/action75-wallpaper-author/SKILL.md), including its reference documentation, scripts, and assets. Specify the installation directory, the visual behavior you want, and the parameters users should be able to adjust. For example:

> Use this skill to create a keystroke-triggered halo wallpaper. The halo should expand outward from the corresponding key while the background stays still. Let users adjust halo brightness and size independently. Deliver an import-ready folder and a screenshot captured by the player after triggering the effect.

The [generation-to-preview workflow](skills/action75-wallpaper-author/references/workshop.md) includes off-screen verification commands for comparing parameter changes at fixed key positions and sampling times. Follow the [parameter grouping guidelines](skills/action75-wallpaper-author/references/pack.md#参数分组): place brightness, hue, and color under each object's basic settings, and motion and interaction under advanced settings. Before delivery, copy the finished package to a fresh directory, re-import it, and verify key positions, parameter behavior, and the results after reloading.
