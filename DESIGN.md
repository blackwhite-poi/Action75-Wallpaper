---
name: ACTION75
description: A native Windows wallpaper library shaped by the ACTION75 case.
colors:
  paper-highlight: "#c4e3fa"
  paper-ground: "#e1ebf8"
  paper-shade: "#efdcd2"
  paper-ink: "#162a3e"
  paper-muted: "#3d536b"
  paper-face: "#f9fcff"
  paper-edge: "#b5cadd"
  paper-selection: "#b2dbf9"
  paper-trace: "#427092"
  graphite-highlight: "#626fa6"
  graphite-ground: "#0e1120"
  graphite-shade: "#8d6858"
  graphite-ink: "#f2f2f8"
  graphite-muted: "#c1c4d6"
  graphite-face: "#272b3c"
  graphite-edge: "#474c63"
  graphite-selection: "#3c4a69"
  graphite-trace: "#97a1cd"
  paper-accent: "#255184"
  graphite-accent: "#b9d3f9"
  paper-error: "#99312a"
  graphite-error: "#f8a49b"
typography:
  display:
    fontFamily: "Microsoft YaHei, sans-serif, Action75 Display"
    fontSize: "36px"
  headline:
    fontFamily: "Microsoft YaHei, sans-serif, Action75 Display"
    fontSize: "31px"
  title:
    fontFamily: "Microsoft YaHei, sans-serif, Action75 Display"
    fontSize: "27px"
  body:
    fontFamily: "Microsoft YaHei, sans-serif"
    fontSize: "14px"
  label:
    fontFamily: "Microsoft YaHei, sans-serif"
    fontSize: "13px"
  small:
    fontFamily: "Microsoft YaHei, sans-serif"
    fontSize: "12px"
  wordmark:
    fontFamily: "Microsoft YaHei, sans-serif"
    fontSize: "15px"
    letterSpacing: "0.4px"
rounded:
  preview: "12px"
  control: "9px"
  theme-key: "12px"
spacing:
  control-gap-x: "9px"
  control-gap-y: "8px"
  navigation-inset-x: "16px"
  navigation-inset-y: "14px"
  page-gutter: "26px"
  gallery-gap: "22px"
  gallery-gap-compact: "18px"
components:
  button:
    backgroundColor: "{colors.paper-face}"
    textColor: "{colors.paper-ink}"
    typography: "{typography.body}"
    rounded: "{rounded.control}"
    padding: "7px 12px"
  button-graphite:
    backgroundColor: "{colors.graphite-face}"
    textColor: "{colors.graphite-ink}"
  search:
    typography: "{typography.body}"
    width: "26%"
  navigation:
    typography: "{typography.label}"
    width: "86px"
  preview:
    rounded: "{rounded.preview}"
    typography: "{typography.label}"
  slider:
    rounded: "2px"
    typography: "{typography.body}"
    height: "12px"
  theme-key:
    rounded: "{rounded.theme-key}"
    width: "28px"
    height: "29px"
  palette:
    rounded: "{rounded.control}"
    typography: "{typography.body}"
---

# ACTION75 design system

## Surface and contrast

A continuous gradient spans the window. Sample the preview perimeter for the ground and the colored highlights for reflected light. Start with the cover and refresh from a resting frame when the preset settles. A manually chosen solid background takes precedence. Keep the ink stable during playback. Restore the saved theme as the preview closes.

Extend light from the visible preview into the library and inspector. Blur a 48 × 18 sample of the same frame, with premultiplied alpha. Reflect the colors at the inspector seam and let them fade toward the far edge. The warm and cool areas should be recognizable without revealing outlines or text from the wallpaper. Bound strong flashes independently of the ink palette. Keep the projection fixed during drawer travel and release the live light map on collapse. The glass uses a soft upper reflection and a stationary grain at physical pixel scale. The detached rail remains 96% opaque.

The library, inspector and page surfaces share one translucent layer each. Fade the fine edge highlight away from the lit corners. Let the local gradient show through idle fields. Keep text on a solid background in floating dialogs. The full-height navigation rail and body have separate rounded silhouettes. Their shared shadow sits behind the native window and passes through clicks. Keep the middle of the gap completely transparent. Use the Windows backdrop only while maximized, since it fills the entire rectangular bounds. Hide the shadow when minimized or maximized.

The stored theme keys paper and graphite correspond to 冰蓝 and 夜蓝. Use the accent for active tabs, focused controls and the play indicator. Reserve red for errors. Use the system sans family for Chinese and English. Action75 Display remains a fallback with its license in Licenses/Action75Display-OFL.txt.

## Layout

Measurements use egui logical units. At the 1080 × 680 minimum, the title bar is 50 units high. Search expands beside the library filters. Pressing / outside an editor focuses it. Escape clears the query. Refresh, connection state, theme selectors, and window controls stay on the right.

The left column reserves 74 units for the rail and 18 for the gap. Center the five navigation targets vertically with 112 logical pixels between centers and about 58 pixels of clear space between buttons. The Devices icon stays at the midpoint. The glass selection, focus ring and click targets share the same positions. Keep keyboard focus visible independently of the sliding square and its short vertical marker.

The library and inspector scroll independently. Preserve the inspector width and open state. Align parameter values to the right above silver slider tracks. Light only the active slider. Underline the active library category and inspector tab. Wrap filters before hiding any actions. Keep the search button available for filtering all parameters.

The wall presents 8:3 artwork with twelve-unit corners. A sound wave beside the caption marks confirmed playback. Keep hover free of descriptive overlays. Load visible rows and the current preview cover. Clicking a preset swatch opens its color picker and switches to a custom palette.

Settings and the tray open the same local diagnostics view. Show connection and playback status before offering a local report.

## Motion

- The navigation marker takes 265 ms. Retarget from its current position when the user changes direction.
- Use 130 ms for hover, 170 ms for page changes, 310 ms for preview and panel travel, and 480 ms for theme changes.
- Reveal the same full-size preview by clipping its visible area. Keep its texture and input coordinates aligned. Slide the library with the lower edge and scale the inter-panel gap with the same progress.
- Keep the rail fixed when the preview opens or closes. At full collapse, release the idle stream. Direct input may briefly wake the active thumbnail.
- Respect the Windows animation setting and settle immediately with reduced motion.
