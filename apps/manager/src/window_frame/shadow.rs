//! One click-through, unowned popup immediately behind the two-piece window.
//! An owned popup would always be above its owner. Windows keeps the uploaded
//! pixels, so moving the manager does not create a DC or touch the bitmap.
use super::Outline;
use std::cell::Cell;
use windows::{
    Win32::{
        Foundation::{COLORREF, HWND, POINT, RECT, SIZE},
        Graphics::Gdi::{
            AC_SRC_ALPHA, AC_SRC_OVER, BI_RGB, BITMAPINFO, BITMAPINFOHEADER, BLENDFUNCTION,
            CreateCompatibleDC, CreateDIBSection, DIB_RGB_COLORS, DeleteDC, DeleteObject, SelectObject,
        },
        UI::WindowsAndMessaging::{
            CreateWindowExW, DestroyWindow, GW_HWNDPREV, GetWindow, GetWindowRect, IsIconic, IsWindowVisible,
            IsZoomed, SW_HIDE, SWP_NOACTIVATE, SWP_NOOWNERZORDER, SWP_NOSIZE, SWP_SHOWWINDOW, SetWindowPos,
            ShowWindow, ULW_ALPHA, UpdateLayeredWindow, WS_EX_LAYERED, WS_EX_NOACTIVATE, WS_EX_TOOLWINDOW,
            WS_EX_TRANSPARENT, WS_POPUP,
        },
    },
    core::w,
};

#[derive(Default)]
pub(super) struct Shadow {
    window: Cell<Option<HWND>>,
    uploaded: Cell<Option<Mask>>,
    syncing: Cell<bool>,
}

impl Shadow {
    pub(super) fn hide(&self) {
        if let Some(window) = self.window.get()
            && unsafe { IsWindowVisible(window) }.as_bool()
        {
            let _ = unsafe { ShowWindow(window, SW_HIDE) };
        }
    }

    pub(super) fn sync(&self, hwnd: HWND, outline: Option<Outline>, scale: f32) {
        // Position changes can synchronously send more window messages.
        if self.syncing.replace(true) {
            return;
        }
        if outline
            .and_then(|o| Mask::new(o, scale))
            .and_then(|mask| self.place(hwnd, mask))
            .is_none()
        {
            self.hide();
        }
        self.syncing.set(false);
    }

    fn place(&self, hwnd: HWND, mask: Mask) -> Option<()> {
        let mut bounds = RECT::default();
        unsafe {
            if !IsWindowVisible(hwnd).as_bool() || IsIconic(hwnd).as_bool() || IsZoomed(hwnd).as_bool() {
                return None;
            }
            GetWindowRect(hwnd, &mut bounds).ok()?;
        }
        let position = POINT {
            x: bounds.left.checked_sub(mask.pad)?,
            y: bounds.top.checked_sub(mask.pad)?,
        };
        let window = match self.window.get() {
            Some(window) => window,
            None => {
                let window = unsafe {
                    CreateWindowExW(
                        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                        w!("STATIC"),
                        w!(""),
                        WS_POPUP,
                        position.x,
                        position.y,
                        0,
                        0,
                        None,
                        None,
                        None,
                        None,
                    )
                }
                .ok()?;
                self.window.set(Some(window));
                window
            }
        };
        if self.uploaded.get() != Some(mask) {
            mask.upload(window, position)?;
            self.uploaded.set(Some(mask));
        }
        unsafe {
            let mut current = RECT::default();
            if IsWindowVisible(window).as_bool()
                && GetWindowRect(window, &mut current).is_ok()
                && current.left == position.x
                && current.top == position.y
                && GetWindow(window, GW_HWNDPREV).ok() == Some(hwnd)
            {
                return Some(());
            }
            SetWindowPos(
                window,
                hwnd,
                position.x,
                position.y,
                0,
                0,
                SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSIZE | SWP_SHOWWINDOW,
            )
            .ok()
        }
    }
}

impl Drop for Shadow {
    fn drop(&mut self) {
        if let Some(window) = self.window.take() {
            let _ = unsafe { DestroyWindow(window) };
        }
    }
}

#[derive(Clone, Copy, Eq, PartialEq)]
struct Mask {
    outline: Outline,
    pad: i32,
    width: i32,
    height: i32,
}

impl Mask {
    fn new(outline: Outline, scale: f32) -> Option<Self> {
        if !(0.25..=8.).contains(&scale)
            || !(1..=16_384).contains(&outline.width)
            || !(1..=16_384).contains(&outline.height)
            || !(0..outline.width).contains(&outline.body_start)
            || !(0..=outline.body_start).contains(&outline.rail_end)
        {
            return None;
        }
        let pad = (38. * scale).ceil() as i32;
        let width = outline.width + 2 * pad;
        let height = outline.height + 2 * pad;
        // Limit one transient 32-bit DIB to 64 MiB, including both margins.
        (width * height <= 16 * 1024 * 1024).then_some(Self {
            outline,
            pad,
            width,
            height,
        })
    }

    fn upload(self, window: HWND, position: POINT) -> Option<()> {
        let info = BITMAPINFO {
            bmiHeader: BITMAPINFOHEADER {
                biSize: std::mem::size_of::<BITMAPINFOHEADER>() as u32,
                biWidth: self.width,
                biHeight: -self.height,
                biPlanes: 1,
                biBitCount: 32,
                biCompression: BI_RGB.0,
                ..Default::default()
            },
            ..Default::default()
        };
        let blend = BLENDFUNCTION {
            BlendOp: AC_SRC_OVER as u8,
            BlendFlags: 0,
            SourceConstantAlpha: 255,
            AlphaFormat: AC_SRC_ALPHA as u8,
        };
        let size = SIZE {
            cx: self.width,
            cy: self.height,
        };
        let mut bits = std::ptr::null_mut();
        // A top-down 32 bpp BI_RGB DIB has exactly width pixels per scanline.
        // Initialize it before borrowing the memory. No GDI operation can
        // access the bitmap until we have finished writing it and selected it.
        unsafe {
            let bmp = CreateDIBSection(None, &info, DIB_RGB_COLORS, &mut bits, None, 0).ok()?;
            let dc = CreateCompatibleDC(None);
            let mut result = None;
            if !dc.is_invalid() && !bits.is_null() {
                let len = (self.width * self.height) as usize;
                let pixels = bits.cast::<u32>();
                pixels.write_bytes(0, len);
                self.paint(std::slice::from_raw_parts_mut(pixels, len));
                let old = SelectObject(dc, bmp);
                if !old.is_invalid() {
                    result = UpdateLayeredWindow(
                        window,
                        None,
                        Some(&position),
                        Some(&size),
                        dc,
                        Some(&POINT::default()),
                        COLORREF(0),
                        Some(&blend),
                        ULW_ALPHA,
                    )
                    .ok();
                    let _ = SelectObject(dc, old);
                }
            }
            if !dc.is_invalid() {
                let _ = DeleteDC(dc);
            }
            let _ = DeleteObject(bmp);
            result
        }
    }

    fn paint(self, pixels: &mut [u32]) {
        let o = self.outline;
        let scale = self.pad as f32 / 38.;
        let w = self.width as usize;
        let pad = self.pad as usize;
        let rail = Panel::new(0, o.rail_end, o);
        let body = Panel::new(o.body_start, o.width, o);
        let edge = self.pad + o.diameter.clamp(1, o.height) / 2 + (7. * scale).ceil() as i32;
        let right = pad + o.width as usize;
        let gap = pad + o.rail_end as usize..pad + o.body_start as usize;
        // Integer half-width keeps both center pixels clear for an even
        // number of columns, including narrow widths during rail travel.
        let reach = (gap.len().saturating_sub(1) / 2) as f32 * 0.90;
        for row in 0..self.height {
            let base = row as usize * w;
            // Straight sides repeat. Copy only those few columns and the
            // narrow gap. The large transparent interiors stay untouched.
            if row > edge && row < self.height - edge {
                for band in [0..pad, gap.clone(), right..w] {
                    let src = base - w + band.start..base - w + band.end;
                    pixels.copy_within(src, base + band.start);
                }
                continue;
            }
            let y = (row - self.pad) as f32 + 0.5;
            let straight = crate::ui_style::smooth(
                (y.min(o.height as f32 - y) / body.radius).clamp(0., 1.)
            );
            let sample = |col: usize| {
                let x = col as f32 - self.pad as f32 + 0.5;
                let a = body.opacity(x, y, scale)?;
                let b = if o.rail_end > 0 {
                    rail.opacity(x, y, scale)?
                } else {
                    0.
                };
                // Taper the facing shadows before they meet. Leave a clear
                // strip of desktop between the two penumbras.
                let mut alpha = a + b - a * b / 255.;
                if gap.contains(&col) {
                    let nearest = (col - gap.start).min(gap.end - 1 - col) as f32;
                    let fade = if reach > 0. { (nearest / reach).min(1.) } else { 1. };
                    alpha *= 1. - crate::ui_style::smooth(fade) * straight;
                }
                Some((alpha.round() as u32) << 24)
            };
            let line = &mut pixels[base..base + w];
            // Horizontal spans beyond both corner arcs have constant opacity.
            let inner = (pad + o.body_start as usize + edge as usize).min(right);
            let end = right.saturating_sub(edge as usize).max(inner);
            if inner < end
                && let Some(color) = sample(inner)
            {
                line[inner..end].fill(color);
            }
            for col in (0..inner).chain(end..w) {
                if let Some(color) = sample(col) {
                    line[col] = color;
                }
            }
        }
    }
}

struct Panel {
    left: f32,
    right: f32,
    bottom: f32,
    radius: f32,
}

impl Panel {
    fn new(start: i32, end: i32, o: Outline) -> Self {
        let r = o.diameter.max(1).min(end - start).min(o.height) as f32 * 0.5;
        Self {
            left: start as f32 + r,
            right: end as f32 - r,
            bottom: o.height as f32 - r,
            radius: r,
        }
    }

    fn opacity(&self, x: f32, y: f32, scale: f32) -> Option<f32> {
        let dx = (self.left - x).max(x - self.right).max(0.);
        let distance = |y: f32| {
            let dy = (self.radius - y).max(y - self.bottom).max(0.);
            (dx * dx + dy * dy).sqrt() - self.radius
        };
        let d0 = distance(y);
        // Continue the contact shadow under the fractional GPU coverage.
        // A binary cut here would expose a second staircase on pale desktops.
        let curved = dx > 0. && (y < self.radius || y > self.bottom);
        if d0 <= 0. && (!curved || d0 <= -1.25) {
            return None;
        }
        let falloff = |d: f32, spread: f32| {
            let t = (1_f32 - d.max(0.) / (spread * scale)).max(0.);
            t * t
        };
        let d1 = distance(y - 1.5 * scale);
        let shadow = 50. * falloff(d0, 13.) + 55. * falloff(d1, 23.);
        Some(shadow * crate::ui_style::smooth((d0 + 1.25).clamp(0., 1.)))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn shadow_tracks_both_round_rects_and_stays_out_of_their_interiors() {
        for scale in [1., 1.25, 1.5, 2.] {
            for rail in [0., 46., 94.] {
                let o = Outline::new(eframe::egui::vec2(520., 320.), rail, scale);
                let mask = Mask::new(o, scale).unwrap();
                let mut pixels = vec![0; (mask.width * mask.height) as usize];
                mask.paint(&mut pixels);
                let alpha =
                    |x: i32, y: i32| pixels[((y + mask.pad) * mask.width + x + mask.pad) as usize] >> 24;
                let mid = o.height / 2;
                let center = o.width / 2;
                assert_eq!(alpha(center, mid), 0);
                assert_eq!(alpha(0, mid), 0);
                assert_eq!(alpha(o.width - 1, mid), 0);
                assert!(alpha(-1, mid) > alpha(-7, mid));
                assert_eq!(alpha(-1, mid), alpha(o.width, mid));
                assert!(alpha(center, o.height + 3) > alpha(center, -4));
                assert_eq!(alpha(center, -mask.pad), 0);
                assert_eq!(alpha(center, o.height + mask.pad - 1), 0);
                assert!(alpha(o.body_start, 0) > 0);
                if o.rail_end > 0 {
                    assert_eq!(alpha(o.rail_end / 2, mid), 0);
                    assert_eq!(alpha(o.body_start, mid), 0);
                    assert_eq!(alpha((o.rail_end + o.body_start) / 2, mid), 0);
                    assert!(alpha(o.rail_end, mid) > 0);
                    assert!(alpha(o.body_start - 1, mid) > 0);
                }
            }
        }
    }

    #[test]
    fn invalid_dpi_and_unbounded_bitmaps_do_not_allocate() {
        let mut o = Outline::new(eframe::egui::vec2(3840., 2160.), 120., 1.);
        assert!(Mask::new(o, 2.).is_some());
        assert!(Mask::new(o, f32::NAN).is_none());
        o.width = 15_000;
        assert!(Mask::new(o, 1.).is_none());
        o.width = i32::MAX;
        assert!(Mask::new(o, 2.).is_none());
    }
}
