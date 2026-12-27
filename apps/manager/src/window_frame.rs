mod alpha;
mod shadow;
use eframe::egui;
use raw_window_handle::{HasWindowHandle, RawWindowHandle};
use std::{cell::Cell, ffi::c_void, rc::Rc};
use windows::{
    Win32::{
        Foundation::{BOOL, HWND, LPARAM, LRESULT, POINT, RECT, WPARAM},
        Graphics::{
            Dwm::{
                DWMSBT_NONE, DWMSBT_TRANSIENTWINDOW, DWMWA_BORDER_COLOR, DWMWA_COLOR_NONE,
                DWMWA_SYSTEMBACKDROP_TYPE,
                DWMWA_USE_IMMERSIVE_DARK_MODE, DWMWA_WINDOW_CORNER_PREFERENCE, DWMWCP_DONOTROUND,
                DwmExtendFrameIntoClientArea, DwmSetWindowAttribute,
            },
            Gdi::{
                CombineRgn, CreateRectRgn, CreateRoundRectRgn, DeleteObject, HRGN, RGN_AND, RGN_OR, SetWindowRgn,
                GetMonitorInfoW, MONITOR_DEFAULTTONEAREST, MONITORINFO,
                MonitorFromRect, ScreenToClient, GetDC, ReleaseDC, PatBlt, BLACKNESS,
            },
        },
        System::{
            LibraryLoader::{GetModuleHandleW, GetProcAddress},
            Registry::{HKEY_CURRENT_USER, RRF_RT_REG_DWORD, RegGetValueW},
        },
        UI::{
            Controls::MARGINS,
            HiDpi::{GetDpiForWindow, GetSystemMetricsForDpi},
            Shell::{DefSubclassProc, RemoveWindowSubclass, SetWindowSubclass},
            WindowsAndMessaging::{
                DefWindowProcW, GWL_EXSTYLE, GWL_STYLE, GetWindowLongW, GetWindowRect, HTBOTTOM,
                HTBOTTOMLEFT, HTBOTTOMRIGHT, HTCAPTION, HTLEFT, HTRIGHT, HTTOP, HTTOPLEFT,
                HTTOPRIGHT, IsZoomed, SM_CXPADDEDBORDER, SM_CXSIZEFRAME, SM_CYSIZEFRAME,
                SIZE_MINIMIZED, SIZE_RESTORED, SIZE_MAXIMIZED, WM_SIZE,
                STYLESTRUCT, SWP_FRAMECHANGED, SWP_NOACTIVATE, SWP_NOMOVE, SWP_NOSIZE, SWP_NOZORDER,
                SetWindowLongW, SetWindowPos, WM_NCACTIVATE, WM_NCCALCSIZE, WM_NCDESTROY,
                WM_NCHITTEST, WM_NCPAINT, WM_STYLECHANGING, WM_WINDOWPOSCHANGED, WM_SHOWWINDOW,
                WS_CAPTION, WS_EX_CLIENTEDGE,
                WS_EX_DLGMODALFRAME, WS_EX_STATICEDGE, WS_EX_WINDOWEDGE, WS_POPUP, WS_SYSMENU,
            },
        },
    },
    core::{s, w},
};

fn enable_acrylic(hwnd: HWND) -> Result<&'static str, String> {
    let mut transparency = 1u32;
    let mut size = std::mem::size_of_val(&transparency) as u32;
    let _ = unsafe {
        RegGetValueW(
            HKEY_CURRENT_USER,
            w!("Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize"),
            w!("EnableTransparency"),
            RRF_RT_REG_DWORD,
            None,
            Some((&raw mut transparency).cast()),
            Some(&mut size),
        )
    };
    if transparency == 0 {
        return Err("Windows 已关闭透明效果".into());
    }
    let _ = set_dwm_value(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &BOOL::from(true));
    // The caption styles have already been cleared. Now the full-client
    // material cannot reveal a second set of system buttons.
    let margins = MARGINS {
        cxLeftWidth: -1,
        cxRightWidth: -1,
        cyTopHeight: -1,
        cyBottomHeight: -1,
    };
    unsafe { DwmExtendFrameIntoClientArea(hwnd, &margins) }
        .map_err(|error| format!("无法扩展 Acrylic 材质：{error}"))?;
    let _ = set_dwm_value(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &DWMSBT_NONE);
    if set_accent(hwnd, true) {
        return Ok("AccentPolicy");
    }
    set_dwm_value(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &DWMSBT_TRANSIENTWINDOW)
        .map(|()| "DWM Desktop Acrylic")
        .map_err(|error| format!("无法启用 Desktop Acrylic：{error}"))
}

fn set_accent(hwnd: HWND, enabled: bool) -> bool {
    let apply_accent = unsafe { GetModuleHandleW(w!("user32.dll")) }.ok().and_then(|module| unsafe {
        GetProcAddress(module, s!("SetWindowCompositionAttribute"))
    });
    if let Some(set) = apply_accent {
        #[repr(C)]
        struct AccentPolicy {
            state: i32,
            flags: u32,
            color: u32,
            animation: u32,
        }
        #[repr(C)]
        struct CompositionAttribute {
            attribute: i32,
            data: *mut c_void,
            size: usize,
        }
        type SetComposition = unsafe extern "system" fn(HWND, *const CompositionAttribute) -> BOOL;
        // Final Spatial Audio uses this optional accent API to keep the material
        // visible when the window loses focus. Only one provider paints the backdrop.
        let set: SetComposition = unsafe { std::mem::transmute(set) };
        let mut accent = AccentPolicy {
            state: if enabled { 4 } else { 0 },
            flags: 0,
            color: 0xA020_2020,
            animation: 0,
        };
        let data = CompositionAttribute {
            attribute: 19,
            data: (&raw mut accent).cast(),
            size: std::mem::size_of::<AccentPolicy>(),
        };
        return unsafe { set(hwnd, &data) }.as_bool();
    }
    false
}

fn set_dwm_value<T>(
    hwnd: HWND,
    attribute: windows::Win32::Graphics::Dwm::DWMWINDOWATTRIBUTE,
    value: &T,
) -> windows::core::Result<()> {
    unsafe {
        DwmSetWindowAttribute(
            hwnd,
            attribute,
            (value as *const T).cast(),
            std::mem::size_of_val(value) as u32,
        )
    }
}

#[cfg_attr(test, derive(Default))]
pub struct WindowFrame {
    hwnd: HWND,
    state: Rc<FrameState>,
    format: Option<wgpu::TextureFormat>,
}

#[derive(Default)]
struct FrameState {
    caption: Cell<RECT>,
    outline: Cell<Option<Outline>>,
    shadow: shadow::Shadow,
    scale: Cell<f32>,
    restore: Cell<RestoreEvent>,
}

// winit may not render a single egui frame between minimize and restore.
// Keep one edge for the next visible frame, including restore-to-maximized.
#[derive(Clone, Copy, Default, PartialEq, Eq)]
enum RestoreEvent {
    #[default]
    Visible,
    Minimized,
    Restored,
}

impl RestoreEvent {
    fn after_size(self, kind: u32) -> Self {
        match kind {
            SIZE_MINIMIZED => Self::Minimized,
            SIZE_RESTORED | SIZE_MAXIMIZED if self == Self::Minimized => Self::Restored,
            _ => self,
        }
    }
}

// One HWND keeps focus, moves and resizes both pieces together. The space
// between the rail and the workspace belongs to the desktop, including clicks.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
struct Outline {
    width: i32,
    height: i32,
    rail_end: i32,
    body_start: i32,
    diameter: i32,
}

impl Outline {
    fn new(size: egui::Vec2, body: f32, scale: f32) -> Self {
        let px = |p: f32| (p * scale).round() as i32;
        Self {
            width: px(size.x),
            height: px(size.y),
            rail_end: px(body * crate::frost::RAIL_FRACTION),
            body_start: px(body),
            diameter: px(crate::frost::corner(size.y) * 2.),
        }
    }

    fn region(self, composited: bool) -> Option<Region> {
        let panel = |x: i32, end: i32| {
            // Grow the circle about its actual center, then trim the straight
            // sides. Reducing only the diameter clips pixels near the tangents.
            // The opaque GL fallback has no shader to clear this extra band.
            let margin = if composited { 2 } else { 0 };
            let d = self.diameter.min(end - x).min(self.height).max(1) + 2 * margin;
            let rounded = Region(unsafe {
                CreateRoundRectRgn(x - margin, -margin, end + margin + 1,
                                   self.height + margin + 1, d, d)
            });
            if rounded.0.is_invalid() { return None; }
            if composited {
                let bounds = Region(unsafe { CreateRectRgn(x, 0, end, self.height) });
                if bounds.0.is_invalid()
                    || unsafe { CombineRgn(rounded.0, rounded.0, bounds.0, RGN_AND) }.0 == 0
                {
                    return None;
                }
            }
            Some(rounded)
        };
        let body = panel(self.body_start, self.width)?;
        if self.rail_end > 0 {
            let rail = panel(0, self.rail_end)?;
            if unsafe { CombineRgn(body.0, body.0, rail.0, RGN_OR) }.0 == 0 {
                return None;
            }
        }
        Some(body)
    }

    // At large radii the old square corner hit target sits entirely outside
    // the visible window. Follow the diagonal part of the arc instead.
    fn resize_corner(self, x: i32, y: i32, thickness: i32) -> Option<u32> {
        let left = x < self.width / 2;
        let top = y < self.height / 2;
        let diameter = if left && self.rail_end > 0 {
            self.diameter.min(self.rail_end)
        } else {
            self.diameter
        };
        let radius = diameter / 2;
        let dx = radius - x.min(self.width - 1 - x);
        let dy = radius - y.min(self.height - 1 - y);
        if dx <= radius / 4 || dy <= radius / 4 || dx > radius || dy > radius {
            return None;
        }
        let inner = (radius - thickness).max(0);
        if dx * dx + dy * dy < inner * inner {
            return None;
        }
        Some(match (left, top) {
            (true, true) => HTTOPLEFT,
            (true, false) => HTBOTTOMLEFT,
            (false, true) => HTTOPRIGHT,
            (false, false) => HTBOTTOMRIGHT,
        })
    }
}

struct Region(HRGN);
impl Drop for Region {
    fn drop(&mut self) {
        // A successfully installed region is owned by Windows.
        let _ = unsafe { DeleteObject(self.0) };
    }
}

const SYSTEM_CAPTION_STYLES: u32 = WS_CAPTION.0 | WS_SYSMENU.0;
const SYSTEM_EDGE_STYLES: u32 =
    WS_EX_CLIENTEDGE.0 | WS_EX_DLGMODALFRAME.0 | WS_EX_STATICEDGE.0 | WS_EX_WINDOWEDGE.0;

impl WindowFrame {
    pub fn attach(window: &eframe::CreationContext<'_>) -> Option<Self> {
        let RawWindowHandle::Win32(handle) = window.window_handle().ok()?.as_raw() else {
            return None;
        };
        let hwnd = HWND(handle.hwnd.get() as *mut _);
        // The region supplies both silhouettes. Suppress the default DWM border.
        let _ = set_dwm_value(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &DWMWCP_DONOTROUND);
        let _ = set_dwm_value(hwnd, DWMWA_BORDER_COLOR, &DWMWA_COLOR_NONE);
        let state = Rc::new(FrameState::default());
        // The subclass owns one reference until its window is destroyed.
        let data = Rc::into_raw(Rc::clone(&state));
        let installed = unsafe { SetWindowSubclass(hwnd, Some(hit_test), 0, data as usize) };
        if !installed.as_bool() {
            unsafe { drop(Rc::from_raw(data)) };
            return None;
        }
        // Winit retains standard caption bits on undecorated windows. Acrylic
        // can reveal what those bits let Windows paint into the redirection
        // surface, so use the same frameless HWND structure in both themes.
        unsafe {
            let style = GetWindowLongW(hwnd, GWL_STYLE) as u32;
            let extra = GetWindowLongW(hwnd, GWL_EXSTYLE) as u32;
            SetWindowLongW(hwnd, GWL_STYLE, frame_style(style) as i32);
            SetWindowLongW(hwnd, GWL_EXSTYLE, (extra & !SYSTEM_EDGE_STYLES) as i32);
            let _ = SetWindowPos(
                hwnd, None, 0, 0, 0, 0,
                SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER,
            );
        }
        let format = window.wgpu_render_state.as_ref().map(|state| state.target_format);
        Some(Self { hwnd, state, format })
    }

    pub fn is_maximized(&self) -> bool {
        unsafe { IsZoomed(self.hwnd) }.as_bool()
    }

    pub(crate) fn take_restore(&self) -> bool {
        if self.state.restore.get() == RestoreEvent::Restored {
            self.state.restore.set(RestoreEvent::Visible);
            return true;
        }
        false
    }

    pub(crate) fn native_minimized(&self) -> bool {
        self.state.restore.get() == RestoreEvent::Minimized
    }

    pub fn enable_acrylic(&self) -> Result<&'static str, String> {
        enable_acrylic(self.hwnd).inspect_err(|_| self.disable_acrylic())
    }

    pub fn disable_acrylic(&self) {
        set_accent(self.hwnd, false);
        let _ = set_dwm_value(self.hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &DWMSBT_NONE);
        let _ = set_dwm_value(self.hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &BOOL::from(false));
        let _ = unsafe { DwmExtendFrameIntoClientArea(self.hwnd, &MARGINS::default()) };
    }

    pub fn sync_outline(&self, ctx: &egui::Context) {
        if self.hwnd.0.is_null() {
            return;
        }
        let screen = ctx.content_rect();
        self.state.scale.set(ctx.pixels_per_point());
        let width = ctx.available_rect().left() - screen.left();
        let next = (!self.is_maximized() && screen.is_positive())
            .then(|| Outline::new(screen.size(), width, ctx.pixels_per_point()));
        if self.state.outline.get() == next {
            self.state.shadow.sync(self.hwnd, next, ctx.pixels_per_point());
            return;
        }
        if let Some(outline) = next
            && let Some(region) = outline.region(self.format.is_some())
            && unsafe { SetWindowRgn(self.hwnd, region.0, true) } != 0
        {
            std::mem::forget(region);
            // A maximized DWM backdrop can leave opaque pixels underneath
            // the composition visual. Clear only the backing DC on restore.
            if self.format.is_some() && self.state.outline.get().is_none() {
                unsafe {
                    let dc = GetDC(self.hwnd);
                    if !dc.is_invalid() {
                        let _ = PatBlt(dc, 0, 0, outline.width, outline.height, BLACKNESS);
                        ReleaseDC(self.hwnd, dc);
                    }
                }
            }
            self.state.outline.set(next);
            self.state.shadow.sync(self.hwnd, next, ctx.pixels_per_point());
            return;
        }
        // A maximized window must cover the work area. Fall back to a full
        // rectangle on GDI failure rather than leaving the previous size clipped.
        if unsafe { SetWindowRgn(self.hwnd, HRGN::default(), true) } != 0 {
            self.state.shadow.hide();
            self.state.outline.set(None);
        }
    }

    pub fn set_caption(&self, rect: egui::Rect, pixels_per_point: f32) {
        self.state.caption.set(RECT {
            left: (rect.left() * pixels_per_point).ceil() as i32,
            top: (rect.top() * pixels_per_point).ceil() as i32,
            right: (rect.right() * pixels_per_point).floor() as i32,
            bottom: (rect.bottom() * pixels_per_point).floor() as i32,
        });
    }
}

fn frame_style(style: u32) -> u32 {
    (style & !SYSTEM_CAPTION_STYLES) | WS_POPUP.0
}

unsafe extern "system" fn hit_test(
    window: HWND,
    message: u32,
    wparam: WPARAM,
    lparam: LPARAM,
    id: usize,
    data: usize,
) -> LRESULT {
    let state = data as *const FrameState;
    if message == WM_STYLECHANGING && lparam.0 != 0 {
        // Winit can reapply its default styles when showing or maximizing.
        let style = unsafe { &mut *(lparam.0 as *mut STYLESTRUCT) };
        match wparam.0 as i32 {
            index if index == GWL_STYLE.0 => style.styleNew = frame_style(style.styleNew),
            index if index == GWL_EXSTYLE.0 => style.styleNew &= !SYSTEM_EDGE_STYLES,
            _ => {}
        }
    } else if message == WM_NCCALCSIZE {
        if lparam.0 != 0 && unsafe { IsZoomed(window) }.as_bool() {
            // Both forms of WM_NCCALCSIZE begin with the proposed outer RECT.
            let rect = lparam.0 as *mut RECT;
            let monitor = unsafe { MonitorFromRect(rect, MONITOR_DEFAULTTONEAREST) };
            let mut info = MONITORINFO { cbSize: std::mem::size_of::<MONITORINFO>() as u32, ..Default::default() };
            if unsafe { GetMonitorInfoW(monitor, &mut info) }.as_bool() {
                unsafe { *rect = info.rcWork };
            }
        }
        return LRESULT(0);
    } else if message == WM_NCPAINT {
        return LRESULT(0);
    } else if message == WM_NCACTIVATE {
        return unsafe { DefWindowProcW(window, message, wparam, LPARAM(-1)) };
    } else if message == WM_NCHITTEST {
        // Both coordinates are signed because a monitor can be left of or above the primary.
        let mut point = POINT {
            x: i32::from(lparam.0 as i16),
            y: i32::from((lparam.0 >> 16) as i16),
        };
        let mut bounds = RECT::default();
        if !unsafe { IsZoomed(window) }.as_bool()
            && unsafe { GetWindowRect(window, &mut bounds) }.is_ok()
        {
            let dpi = unsafe { GetDpiForWindow(window) };
            let padding = unsafe { GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi) };
            let horizontal = unsafe { GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) } + padding;
            let vertical = unsafe { GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) } + padding;
            if let Some(outline) = unsafe { (*state).outline.get() }
                && let Some(edge) = outline.resize_corner(
                    point.x - bounds.left,
                    point.y - bounds.top,
                    horizontal.min(vertical),
                )
            {
                return LRESULT(edge as isize);
            }
            if let Some(edge) = resize_edge(bounds, point, horizontal, vertical) {
                return LRESULT(edge as isize);
            }
        }
        if unsafe { ScreenToClient(window, &mut point) }.as_bool()
            && contains(unsafe { (*state).caption.get() }, point)
        {
            return LRESULT(HTCAPTION as isize);
        }
    } else if message == WM_SIZE {
        let restore = unsafe { &(*state).restore };
        restore.set(restore.get().after_size(wparam.0 as u32));
    } else if message == WM_WINDOWPOSCHANGED {
        // During a native caption drag the main render loop can be paused.
        let frame = unsafe { &*state };
        frame.shadow.sync(window, frame.outline.get(), frame.scale.get());
    } else if message == WM_SHOWWINDOW && wparam.0 == 0 {
        unsafe { (*state).shadow.hide() };
    } else if message == WM_NCDESTROY
        && unsafe { RemoveWindowSubclass(window, Some(hit_test), id) }.as_bool()
    {
        let frame = unsafe { Rc::from_raw(state) };
        frame.shadow.hide();
    }
    unsafe { DefSubclassProc(window, message, wparam, lparam) }
}

fn contains(rect: RECT, point: POINT) -> bool {
    (rect.left..rect.right).contains(&point.x) && (rect.top..rect.bottom).contains(&point.y)
}

fn resize_edge(bounds: RECT, point: POINT, horizontal: i32, vertical: i32) -> Option<u32> {
    if !contains(bounds, point) {
        return None;
    }
    let column = i32::from(point.x >= bounds.right - horizontal)
        - i32::from(point.x < bounds.left + horizontal);
    let row =
        i32::from(point.y >= bounds.bottom - vertical) - i32::from(point.y < bounds.top + vertical);
    match (column, row) {
        (-1, -1) => Some(HTTOPLEFT),
        (0, -1) => Some(HTTOP),
        (1, -1) => Some(HTTOPRIGHT),
        (-1, 0) => Some(HTLEFT),
        (1, 0) => Some(HTRIGHT),
        (-1, 1) => Some(HTBOTTOMLEFT),
        (0, 1) => Some(HTBOTTOM),
        (1, 1) => Some(HTBOTTOMRIGHT),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn restore_edge_survives_coalesced_frames_but_not_ordinary_resizes() {
        let frame = WindowFrame::default();
        let resize = |kind| {
            let event = &frame.state.restore;
            event.set(event.get().after_size(kind));
        };
        resize(SIZE_MAXIMIZED);
        resize(SIZE_RESTORED);
        assert!(!frame.take_restore());
        for destination in [SIZE_RESTORED, SIZE_MAXIMIZED] {
            resize(SIZE_MINIMIZED);
            assert!(frame.native_minimized());
            resize(destination);
            resize(destination);
            assert!(frame.take_restore());
            assert!(!frame.take_restore());
        }
        resize(SIZE_MINIMIZED);
        resize(SIZE_RESTORED);
        resize(SIZE_MINIMIZED);
        assert!(frame.native_minimized() && !frame.take_restore());
    }

    #[test]
    fn native_clip_preserves_fractional_pixels_on_every_arc() {
        use windows::Win32::Graphics::Gdi::PtInRegion;
        for scale in [1., 1.25, 1.5, 1.75, 2., 2.5, 3.] {
            for (height, rail) in [(680., 0.), (707., 46.), (880., 110.), (960., 122.)] {
                let o = Outline::new(egui::vec2(1380., height), rail, scale);
                let region = o.region(true).unwrap();
                for (left, right) in [(0, o.rail_end), (o.body_start, o.width)] {
                    let r = o.diameter.min(right - left) as f32 * 0.5;
                    for y in 0..r.ceil() as i32 {
                        for x in 0..r.ceil() as i32 {
                            let d = (r - x as f32 - 0.5).hypot(r - y as f32 - 0.5) - r;
                            if d.abs() > 0.88 { continue; }
                            for px in [left + x, right - 1 - x] {
                                for py in [y, o.height - 1 - y] {
                                    assert!(unsafe { PtInRegion(region.0, px, py) }.as_bool(),
                                        "DPI {scale}, {o:?}, clipped ({px},{py}), distance {d}");
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn split_frame_leaves_a_real_gap_and_retains_both_resize_edges() {
        use windows::Win32::Graphics::Gdi::PtInRegion;
        for scale in [1., 1.25, 1.5, 2.] {
            for width in [0., 43., 86., 122.] {
                let outline = Outline::new(egui::vec2(1380., 880.), width, scale);
                let region = outline.region(true).unwrap();
                let hit = |x, y| unsafe { PtInRegion(region.0, x, y) }.as_bool();
                let cy = outline.height / 2;
                assert!(!hit(0, 0));
                assert!(hit(0, cy) && hit(outline.width - 1, cy));
                assert!(hit(outline.width / 2, 0) && hit(outline.width / 2, outline.height - 1));
                assert!(!hit(outline.width, cy) && !hit(0, outline.height));
                if width > 0. {
                    let gap = (outline.rail_end + outline.body_start) / 2;
                    assert!(!hit(gap, cy));
                    assert!(hit(outline.body_start, cy) && hit(outline.rail_end - 1, cy));
                }
            }
        }
    }

    #[test]
    fn rounded_corners_resize_from_the_first_visible_diagonal_pixels() {
        use windows::Win32::Graphics::Gdi::PtInRegion;
        for scale in [1., 1.25, 1.5, 2.] {
            for rail in [0., 86., 122.] {
                let o = Outline::new(egui::vec2(1380., 880.), rail, scale);
                let region = o.region(true).unwrap();
                let thickness = (scale * 8.) as i32;
                for (right, bottom, code) in [
                    (false, false, HTTOPLEFT),
                    (false, true, HTBOTTOMLEFT),
                    (true, false, HTTOPRIGHT),
                    (true, true, HTBOTTOMRIGHT),
                ] {
                    let point = |d| (
                        if right { o.width - 1 - d } else { d },
                        if bottom { o.height - 1 - d } else { d },
                    );
                    let (x, y) = (0..o.diameter).map(point)
                        .find(|&(x, y)| unsafe { PtInRegion(region.0, x, y) }.as_bool()).unwrap();
                    assert_eq!(o.resize_corner(x, y, thickness), Some(code));
                    let (x, y) = point(o.diameter / 2);
                    assert_eq!(o.resize_corner(x, y, thickness), None);
                }
            }
        }
    }

    #[test]
    fn resizing_keeps_all_edges_and_corners_on_scaled_negative_origin_displays() {
        let bounds = RECT {
            left: -1800,
            top: -600,
            right: -720,
            bottom: 80,
        };
        for thickness in [8, 10, 12] {
            let left = bounds.left + thickness - 1;
            let right = bounds.right - thickness;
            let top = bounds.top + thickness - 1;
            let bottom = bounds.bottom - thickness;
            let center_x = (bounds.left + bounds.right) / 2;
            let center_y = (bounds.top + bounds.bottom) / 2;
            for (x, y, expected) in [
                (left, top, Some(HTTOPLEFT)),
                (center_x, top, Some(HTTOP)),
                (right, top, Some(HTTOPRIGHT)),
                (left, center_y, Some(HTLEFT)),
                (right, center_y, Some(HTRIGHT)),
                (left, bottom, Some(HTBOTTOMLEFT)),
                (center_x, bottom, Some(HTBOTTOM)),
                (right, bottom, Some(HTBOTTOMRIGHT)),
                (left + 1, top + 1, None),
                (right - 1, bottom - 1, None),
                (bounds.right, bottom, None),
            ] {
                assert_eq!(
                    resize_edge(bounds, POINT { x, y }, thickness, thickness),
                    expected
                );
            }
        }
    }
}
