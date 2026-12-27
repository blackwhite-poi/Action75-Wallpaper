use action75_manager::storage::InterfaceTheme;
use eframe::egui::{
    self, Color32, FontFamily, FontId, Id, Pos2, Rect, Stroke, Vec2, epaint::Mesh, pos2, vec2,
};
use std::{
    fs::{self, File, OpenOptions},
    os::windows::fs::OpenOptionsExt,
    sync::{Arc, OnceLock},
};

const DISPLAY: &str = "Action75 Display";
pub const FEEDBACK: f32 = 0.13;
pub const PAGE: f32 = 0.17;
pub const PANEL: f32 = 0.31;
pub const THEME: f32 = 0.48;

pub fn display_font(size: f32) -> FontId {
    FontId::new(size, FontFamily::Name(DISPLAY.into()))
}

fn chinese_font() -> Option<egui::FontData> {
    const PATH: &str = r"C:\Windows\Fonts\msyh.ttc";
    const FILE_SHARE_READ: u32 = 1;
    const FILE_SHARE_DELETE: u32 = 4;
    static FONT: OnceLock<Option<(File, memmap2::Mmap)>> = OnceLock::new();

    if let Some((_, mapped)) = FONT
        .get_or_init(|| {
            let file = OpenOptions::new()
                .read(true)
                .share_mode(FILE_SHARE_READ | FILE_SHARE_DELETE)
                .open(PATH)
                .ok()?;
            // Keep the file open without write sharing for the lifetime of the mapping.
            let mapped = unsafe { memmap2::MmapOptions::new().map(&file).ok()? };
            Some((file, mapped))
        })
        .as_ref()
    {
        return Some(egui::FontData::from_static(mapped));
    }
    fs::read(PATH).ok().map(egui::FontData::from_owned)
}

pub fn install_fonts(ctx: &egui::Context) {
    let mut fonts = egui::FontDefinitions::default();
    if let Some(data) = chinese_font() {
        fonts.font_data.insert("chinese".into(), data.into());
        fonts
            .families
            .entry(FontFamily::Proportional)
            .or_default()
            .insert(0, "chinese".into());
        fonts
            .families
            .entry(FontFamily::Monospace)
            .or_default()
            .push("chinese".into());
    }
    fonts.font_data.insert(
        DISPLAY.into(),
        egui::FontData::from_static(include_bytes!("../../../assets/ui/action75-display.otf"))
            .into(),
    );
    let mut display = vec![DISPLAY.to_owned()];
    display.splice(0..0, fonts.families[&FontFamily::Proportional].iter().cloned());
    fonts
        .families
        .insert(FontFamily::Name(DISPLAY.into()), display);
    crate::ui_chrome::register_wordmark(&mut fonts);
    ctx.set_fonts(fonts);
}

pub fn motion_duration(ctx: &egui::Context, seconds: f32) -> f32 {
    if ctx.style().animation_time <= 0. {
        0.
    } else {
        seconds
    }
}

pub fn ease_out(t: f32) -> f32 {
    1. - (1. - t).powi(3)
}

pub fn animate(ctx: &egui::Context, id: Id, on: bool, seconds: f32) -> f32 {
    let duration = motion_duration(ctx, seconds);
    if duration == 0. {
        return u8::from(on) as f32;
    }
    // egui mirrors the easing function on a closing transition. A symmetric
    // curve keeps the same position if the user reverses it mid-flight.
    ctx.animate_bool_with_time_and_easing(id, on, duration, smooth)
}

pub fn smooth(t: f32) -> f32 {
    t * t * (3. - 2. * t)
}

/// Motion follows Windows' "Animation effects" setting.
fn system_animates() -> bool {
    #[link(name = "user32")]
    unsafe extern "system" {
        fn SystemParametersInfoW(action: u32, param: u32, value: *mut i32, flags: u32) -> i32;
    }
    const SPI_GETCLIENTAREAANIMATION: u32 = 0x1042;
    let mut enabled = 1;
    // SPI_GETCLIENTAREAANIMATION writes a BOOL to the supplied pointer.
    unsafe { SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &mut enabled, 0) };
    enabled != 0
}

/// Bounded entrance feedback. No repaint is scheduled once the transition settles.
#[derive(Default)]
pub struct Reveal {
    started: Option<f64>,
}

impl Reveal {
    pub fn opacity(&mut self, ctx: &egui::Context, changed: bool) -> f32 {
        0.72 + 0.28 * self.progress(ctx, changed)
    }

    pub fn progress(&mut self, ctx: &egui::Context, changed: bool) -> f32 {
        let duration = motion_duration(ctx, PAGE);
        if duration == 0. {
            self.started = None;
            return 1.;
        }
        let now = ctx.input(|input| input.time);
        if changed {
            self.started = Some(now);
        }
        if let Some(started) = self.started {
            let elapsed = ((now - started) as f32 / duration).max(0.);
            if elapsed < 1. {
                ctx.request_repaint();
                return ease_out(elapsed);
            }
            self.started = None;
        }
        1.
    }
}

pub fn reveal_page_content(ui: &mut egui::Ui, progress: f32, show: impl FnOnce(&mut egui::Ui)) {
    let offset = vec2(0., 9. * (1. - progress));
    let mut content = ui.new_child(
        egui::UiBuilder::new()
            .id_salt("page-content")
            .max_rect(ui.available_rect_before_wrap().translate(offset)),
    );
    content.multiply_opacity(egui::lerp(0.62..=1., progress));
    show(&mut content);
    // Report the resting bounds to the scroll area while the controls move.
    ui.advance_cursor_after_rect(content.min_rect().translate(-offset));
}

#[derive(Clone, Copy)]
struct Colors {
    bright: Color32,
    ground: Color32,
    cast: Color32,
    ink: Color32,
    muted: Color32,
    face: Color32,
    edge: Color32,
    selected: Color32,
    trace: Color32,
    error: Color32,
}

impl Colors {
    // Both saved themes converge on the same artwork. Resolve contrast from
    // the visible ground, including midway through a reveal or reversal.
    fn preview(self, edge: Color32, glint: Color32, amount: f32) -> (Self, bool) {
        let (mut paint, dark) = self.wallpaper(edge, amount);
        if amount <= 0. {
            return (self, dark);
        }
        let project = |color: Color32, peak: f32, span: f32| {
            let high = color.r().max(color.g()).max(color.b()) as f32;
            let low = color.r().min(color.g()).min(color.b()) as f32;
            let gain = span / (high - low + 12.);
            let channel = |v: u8| (peak - (high - v as f32) * gain).round() as u8;
            Color32::from_rgb(channel(color.r()), channel(color.g()), channel(color.b()))
        };
        let peak = edge.r().max(edge.g()).max(edge.b());
        let chroma = peak - edge.r().min(edge.g()).min(edge.b());
        let ambient = mix(glint, edge, smooth((chroma as f32 / 9.).min(1.)));
        let light = |source| if dark { project(source, 122., 96.) } else { project(source, 253., 60.) };
        paint.bright = mix(self.bright, light(ambient), amount);
        paint.cast = mix(self.cast, light(glint), amount);
        paint.trace = mix(self.trace, paint.bright, amount);
        paint.selected = mix(self.selected, mix(paint.ground, paint.cast, 0.43), amount);
        paint.face = mix(paint.face, paint.cast, 0.10 * amount);
        (paint, dark)
    }

    fn wallpaper(self, base: Color32, amount: f32) -> (Self, bool) {
        // Text contrast follows the actual paper under the controls, not
        // the saved light/dark preference. No theme setting is overwritten.
        let ground = mix(self.ground, base, amount);
        let light = luminance(ground);
        let dark = light < 0.18;
        let ink = if dark { Color32::WHITE } else { Color32::BLACK };
        let contrast = if (0.10..0.36).contains(&light) {
            1.
        } else {
            0.94
        };
        let face = if dark {
            mix(ground, ink, 0.081)
        } else {
            mix(ground, Color32::WHITE, 0.37)
        };
        let colors = Self {
            bright: mix(self.bright, base, amount),
            ground,
            cast: mix(self.cast, base, amount),
            ink: mix(ground, ink, contrast),
            muted: mix(
                ground,
                ink,
                if (0.08..0.42).contains(&light) {
                    0.91
                } else {
                    0.72
                },
            ),
            face,
            edge: mix(ground, ink, 0.34),
            selected: mix(ground, ink, 0.17),
            trace: mix(ground, ink, 0.28),
            error: Colors::at(if dark { 1. } else { 0. }).error,
        };
        (colors, dark)
    }

    fn at(t: f32) -> Self {
        let pair = |a: [u8;3], b: [u8;3]| mix(Color32::from_rgb(a[0],a[1],a[2]), Color32::from_rgb(b[0],b[1],b[2]), t);
        // Interpolating dark and light ink would become unreadable halfway
        // through the transition. Keep it legible over the moving surface.
        let ink = if t < 0.46 {
            Color32::from_rgb(22,42,62)
        } else {
            Color32::from_rgb(242,242,248)
        };
        let muted = if (0.18..0.8).contains(&t) {
            ink
        } else {
            pair([61,83,107],[193,196,214])
        };
        Self {
            bright: pair([216,226,241],[62,68,88]),
            ground: pair([249,250,252],[9,10,14]),
            cast: pair([244,233,230],[51,49,62]),
            ink,
            muted,
            face: pair([249,252,255],[39,43,60]),
            edge: pair([181,202,221],[71,76,99]),
            selected: pair([178,219,249],[60,74,105]),
            trace: pair([66,112,146],[151,161,205]),
            error: mix(
                Color32::from_rgb(153, 49, 42),
                Color32::from_rgb(248, 164, 155),
                t,
            ),
        }
    }
}

pub fn luminance(color: Color32) -> f32 {
    let c = egui::Rgba::from(color);
    0.2126 * c.r() + 0.7152 * c.g() + 0.0722 * c.b()
}

pub fn mix(a: Color32, b: Color32, t: f32) -> Color32 {
    let channel = |a: u8, b: u8| egui::lerp(a as f32..=b as f32, t).round() as u8;
    Color32::from_rgb(
        channel(a.r(), b.r()),
        channel(a.g(), b.g()),
        channel(a.b(), b.b()),
    )
}

fn gray_alpha(color: Color32, alpha: f32) -> Color32 {
    Color32::from_rgba_unmultiplied(color.r(), color.g(), color.b(), (255. * alpha) as u8)
}

#[derive(Default)]
pub struct Shell {
    animations: Option<bool>,
    wave: Option<(f64, Pos2, InterfaceTheme)>,
    tone: Option<u8>,
    surface: Option<(Rect, u8, bool, Arc<Mesh>)>,
    wallpaper: Option<(Color32, u8)>,
    highlight: Option<Color32>,
}

impl Shell {
    pub fn theme_wave(&mut self, ctx: &egui::Context, origin: Pos2, theme: InterfaceTheme) {
        self.wave = Some((ctx.input(|i| i.time), origin, theme));
    }

    pub fn clear_color(&self, theme: InterfaceTheme) -> [f32; 4] {
        let tone = self.tone.unwrap_or(if theme == InterfaceTheme::Graphite {
            255
        } else {
            0
        });
        Colors::at(tone as f32 / 255.)
            .ground
            .to_normalized_gamma_f32()
    }

    pub fn paint(
        &mut self,
        ctx: &egui::Context,
        theme: InterfaceTheme,
        acrylic: bool,
        wallpaper: Option<(Color32, f32)>,
    ) {
        let enabled = *self.animations.get_or_insert_with(system_animates);
        if self.tone.is_none() {
            ctx.style_mut(|style| style.animation_time = if enabled { PAGE } else { 0. });
        }
        let t = animate(
            ctx,
            Id::new("interface-theme"),
            theme == InterfaceTheme::Graphite,
            THEME,
        );
        let tone = (255. * t).round() as u8;
        let wallpaper = wallpaper
            .map(|(c, a)| (c, (a * 255.).round() as u8))
            .filter(|(_, a)| *a > 0);
        let base = Colors::at(tone as f32 / 255.);
        let highlight = crate::frost::light(ctx).map(|(color, _)| color);
        let wash = wallpaper.map_or(0., |(_, alpha)| alpha as f32 / 255.);
        let (colors, dark) = wallpaper.map_or((base, tone >= 118), |(color, _)| {
            base.preview(color, highlight.unwrap_or(color), wash)
        });
        if self.tone != Some(tone) || self.wallpaper != wallpaper || self.highlight != highlight {
            self.tone = Some(tone);
            self.highlight = highlight;
            self.wallpaper = wallpaper;
            self.surface = None;
            apply_visuals(ctx, colors, dark);
        }
        let rect = ctx.content_rect();
        if rect.is_positive() {
            if !self
                .surface
                .as_ref()
                .is_some_and(|(bounds, step, glass, _)| {
                    *bounds == rect && *step == tone && *glass == acrylic
                })
            {
                self.surface = Some((
                    rect,
                    tone,
                    acrylic,
                    Arc::new(case_surface(rect, colors, acrylic, wash)),
                ));
            }
            if let Some((_, _, _, mesh)) = &self.surface {
                ctx.layer_painter(egui::LayerId::background())
                    .add(egui::Shape::Mesh(mesh.clone()));
            }
            if let Some((started, origin, destination)) = self.wave {
                let elapsed = (ctx.input(|i| i.time) - started) as f32;
                let duration = motion_duration(ctx, THEME);
                if elapsed >= duration {
                    self.wave = None;
                } else {
                    let p = elapsed / duration;
                    let color = Colors::at(if destination == InterfaceTheme::Graphite {
                        1.
                    } else {
                        0.
                    })
                    .ground;
                    let mut mesh = Mesh::default();
                    let extent = rect.size().length();
                    let front = (p * 1.45 - 0.15) * extent;
                    // Blend only the moving front into the shell. Controls and
                    // artwork stay untouched and never need a screenshot copy.
                    for y in 0..=16 {
                        for x in 0..=24 {
                            let point =
                                rect.min + vec2(x as f32 / 24., y as f32 / 16.) * rect.size();
                            let distance = (front - origin.distance(point)) / (extent * 0.32);
                            let intensity =
                                (1. - distance.abs()).max(0.) * (p * std::f32::consts::PI).sin();
                            mesh.colored_vertex(point, gray_alpha(color, intensity * 0.24));
                            if y < 16 && x < 24 {
                                let i = y * 25 + x;
                                mesh.add_triangle(i, i + 1, i + 25);
                                mesh.add_triangle(i + 1, i + 26, i + 25);
                            }
                        }
                    }
                    ctx.layer_painter(egui::LayerId::background()).add(mesh);
                    ctx.request_repaint();
                }
            }
        }
    }
}

fn apply_visuals(ctx: &egui::Context, c: Colors, dark: bool) {
    let mut v = if dark {
        egui::Visuals::dark()
    } else {
        egui::Visuals::light()
    };
    v.panel_fill = c.ground;
    v.window_fill = c.face;
    // Keep popups readable while allowing embedded fields to pick up the
    // local light. A fixed opaque face would flatten the entire inspector.
    let field = if dark {
        Color32::from_white_alpha(17)
    } else {
        Color32::from_white_alpha(151)
    };
    v.extreme_bg_color = field;
    v.faint_bg_color = gray_alpha(c.face, 0.42);
    v.override_text_color = Some(c.ink);
    v.weak_text_color = Some(c.muted);
    v.error_fg_color = c.error;
    v.selection.bg_fill = c.selected;
    v.selection.stroke = Stroke::new(1_f32, c.ink);
    v.widgets.noninteractive.bg_stroke = Stroke::new(1_f32, c.edge);
    v.widgets.noninteractive.fg_stroke = Stroke::new(1_f32, c.muted);
    for (widget, fill) in [
        (&mut v.widgets.inactive, c.face),
        (&mut v.widgets.hovered, mix(c.face, c.selected, 0.43)),
        (&mut v.widgets.active, c.selected),
        (&mut v.widgets.open, c.selected),
    ] {
        widget.bg_fill = fill;
        widget.weak_bg_fill = fill;
        widget.bg_stroke = Stroke::new(1_f32, c.edge);
        widget.fg_stroke = Stroke::new(1_f32, c.ink);
        widget.corner_radius = 9.into();
    }
    v.widgets.inactive.weak_bg_fill = field;
    v.widgets.inactive.bg_stroke = Stroke::new(
        1_f32,
        if dark { Color32::from_white_alpha(26) } else { gray_alpha(c.edge, 0.68) },
    );
    v.window_corner_radius = 19.into();
    v.menu_corner_radius = 14.into();
    v.window_shadow = egui::epaint::Shadow {
        offset: [0, 8], blur: 25, spread: 0, color: Color32::from_black_alpha(if dark { 76 } else { 42 }),
    };
    v.popup_shadow = egui::epaint::Shadow {
        offset: [0, 5], blur: 17, spread: 0, color: Color32::from_black_alpha(if dark { 66 } else { 35 }),
    };
    v.handle_shape = egui::style::HandleShape::Circle;
    action75_manager::popup_style::menu_visuals(&mut v);
    v.slider_trailing_fill = true;
    ctx.style_mut(|s| {
        s.visuals = v;
        s.spacing.item_spacing = vec2(9., 8.);
        s.spacing.button_padding = vec2(12., 7.);
        s.spacing.slider_rail_height = 4.;
        s.spacing.scroll.bar_width = 5.;
        s.spacing.scroll.dormant_handle_opacity = 0.13;
        s.spacing.scroll.active_handle_opacity = 0.34;
        s.spacing.scroll.interact_handle_opacity = 0.70;
        s.spacing.scroll.active_background_opacity = 0.;
        s.spacing.scroll.interact_background_opacity = 0.12;
        s.text_styles
            .insert(egui::TextStyle::Heading, display_font(23.));
        s.text_styles
            .insert(egui::TextStyle::Body, FontId::proportional(14.));
        s.text_styles
            .insert(egui::TextStyle::Button, FontId::proportional(14.));
        s.text_styles
            .insert(egui::TextStyle::Small, FontId::proportional(12.));
    });
}

fn case_surface(rect: Rect, colors: Colors, acrylic: bool, wash: f32) -> Mesh {
    let mut mesh = Mesh::default();
    const COLS: u32 = 74;
    const ROWS: u32 = 50;
    for row in 0..=ROWS {
        let y = row as f32 / ROWS as f32;
        for col in 0..=COLS {
            let x = col as f32 / COLS as f32;
            // Continuous bands behind the glass. No artwork is captured at
            // runtime and the mesh is reused until the size or tint changes.
            let glow = |dx: f32, dy: f32| smooth((1. - vec2(dx, dy).length()).max(0.));
            let west = glow((x - 0.09) / 0.61, (y - 0.61 + x * 0.12) / 0.52);
            let east = glow((x - 0.99) / 0.43, (y - 0.48 + (x-0.99) * 0.56) / 0.42);
            let dusk = glow((x - 0.78) / 0.57, (y - 0.33 + (x-0.78)*0.85) / 0.38);
            let band = glow((x-0.45) / 0.67, (y-0.63 + (x-0.23).powi(2)*0.94) / 0.09);
            let floor = glow((x-0.69)/0.39, (y-1.09)/0.30);
            // Keep the case neutral below the artwork. Only the light that
            // spills off the preview carries the full wallpaper chroma.
            let top = 1. - smooth((y / 0.24).min(1.));
            let edge = 0.11 + 0.61 * wash;
            let base = mix(colors.ground, colors.bright, edge * west.max(east));
            let spill = (0.11 + 0.57 * wash) * dusk + wash * (0.16 * band + 0.17 * floor);
            let base = mix(base, colors.cast, spill);
            let shaded = mix(base, colors.trace, 0.10 * top + 0.095 * wash * band);
            let fill = if acrylic {
                shaded.gamma_multiply(0.94 + wash * 0.06)
            } else {
                shaded
            };
            mesh.colored_vertex(rect.min + rect.size() * vec2(x, y), fill);
            if col < COLS && row < ROWS {
                let i = row * (COLS + 1) + col;
                let j = i + COLS + 1;
                mesh.add_triangle(i, i + 1, j);
                mesh.add_triangle(i + 1, j + 1, j);
            }
        }
    }
    if wash < 1. {
        // Fade engraving with the artwork, including when motion reverses.
        add_case_traces(&mut mesh, rect, gray_alpha(colors.trace, 0.15 * (1. - wash)));
    }
    mesh
}

/// Geometry of the approved case lip. Points are in the 1600 × 1000 design space.
fn add_case_traces(mesh: &mut Mesh, rect: Rect, color: Color32) {
    let point = |xy: [f32; 2]| pos2(xy[0], xy[1]);
    let scale = rect.size() / vec2(1600., 1000.);
    let map = |p: Pos2| rect.min + p.to_vec2() * scale;
    let mut line = Vec::with_capacity(64);
    let mut draw =
        |start: [f32; 2], curves: &[[[f32; 2]; 3]], end: [f32; 2], offset: f32, width: f32| {
            line.clear();
            line.push(point(start));
            for &[a, b, c] in curves {
                let from = *line.last().unwrap();
                let [a, b, c] = [point(a), point(b), point(c)];
                for index in 1..=16 {
                    let t = index as f32 / 16.;
                    let s = 1. - t;
                    line.push(pos2(
                        s.powi(3) * from.x
                            + 3. * s * s * t * a.x
                            + 3. * s * t * t * b.x
                            + t.powi(3) * c.x,
                        s.powi(3) * from.y
                            + 3. * s * s * t * a.y
                            + 3. * s * t * t * b.y
                            + t.powi(3) * c.y,
                    ));
                }
            }
            line.push(point(end));
            for p in &mut line {
                *p = map(*p + vec2(0., offset));
            }
            trace(mesh, &line, width * scale.min_elem(), color, rect);
        };
    for (offset, width) in [(0., 1.65), (10., 1.1), (19., 0.9)] {
        draw(
            [-36., 74.],
            &[
                [[302., 74.], [679., 74.], [1018., 74.]],
                [[1099., 74.], [1112., 29.], [1163., 29.]],
            ],
            [1644., 29.],
            offset,
            width,
        );
        draw(
            [-40., 891.],
            &[
                [[17., 891.], [65., 891.], [119., 891.]],
                [[203., 891.], [236., 929.], [306., 929.]],
                [[630., 929.], [1010., 929.], [1239., 929.]],
                [[1302., 929.], [1368., 875.], [1424., 820.]],
                [[1453., 794.], [1470., 794.], [1496., 794.]],
            ],
            [1640., 794.],
            offset * 1.2,
            width,
        );
    }
    for (offset, width) in [(0., 1.35), (10., 0.86)] {
        draw(
            [-22., 463.],
            &[
                [[24., 463.], [42., 463.], [61., 463.]],
                [[116., 463.], [128., 522.], [174., 522.]],
            ],
            [253., 522.],
            offset,
            width,
        );
        draw(
            [1626., 548.],
            &[
                [[1590., 548.], [1550., 548.], [1529., 548.]],
                [[1470., 548.], [1463., 620.], [1402., 620.]],
            ],
            [1255., 620.],
            offset,
            width,
        );
    }
    for (x, y, count, spacing) in [
        (765., 929., 6, 14.),
        (826., 74., 6, 14.),
        (44., 463., 3, 11.),
        (1551., 548., 3, 11.),
    ] {
        for index in 0..count {
            let x = x + index as f32 * spacing;
            trace(
                mesh,
                &[map(pos2(x, y - 9.)), map(pos2(x, y))],
                scale.min_elem(),
                color,
                rect,
            );
        }
    }
}

fn trace(mesh: &mut Mesh, points: &[Pos2], width: f32, color: Color32, rect: Rect) {
    let start = mesh.vertices.len() as u32;
    let outer = (width * 0.5 + 0.62).max(0.65);
    let inner = (width * 0.5 - 0.28).max(0.);
    for (i, &point) in points.iter().enumerate() {
        let before = points[i.saturating_sub(1)];
        let after = points[(i + 1).min(points.len() - 1)];
        let tangent: Vec2 = (after - before).normalized();
        let n = vec2(-tangent.y, tangent.x);
        let x = ((point.x - rect.min.x) / rect.width()).clamp(0., 1.);
        let edge_strength = ((x - 0.4).abs() / 0.6).min(1.);
        let ink = color.gamma_multiply(0.037 + 0.12 * edge_strength);
        for (distance, c) in [
            (-outer, Color32::TRANSPARENT),
            (-inner, ink),
            (inner, ink),
            (outer, Color32::TRANSPARENT),
        ] {
            mesh.colored_vertex(point + n * distance, c);
        }
        if i + 1 < points.len() {
            let base = start + 4 * i as u32;
            for stripe in 0..3 {
                let vertex = base + stripe;
                mesh.add_triangle(vertex, vertex + 1, vertex + 4);
                mesh.add_triangle(vertex + 1, vertex + 5, vertex + 4);
            }
        }
    }
}

pub fn nav_wash(ui: &egui::Ui, rect: Rect, opacity: f32) {
    if opacity > 0. {
        ui.painter().rect_filled(rect, (rect.height()*0.275) as u8, ui.visuals().text_color().gamma_multiply(0.08 * opacity));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn shell_follows_wallpaper_in_both_saved_modes_and_restores_when_disabled() {
        let night = Color32::from_rgb(8, 15, 34);
        let day = Color32::from_rgb(231, 214, 189);
        for theme in [InterfaceTheme::Paper, InterfaceTheme::Graphite] {
            let ctx = egui::Context::default();
            let mut shell = Shell::default();
            let _ = ctx.run(Default::default(), |ctx| {
                shell.paint(ctx, theme, false, None);
                let saved = ctx.style().visuals.clone();
                for (base, dark) in [(night, true), (day, false), (night, true)] {
                    crate::frost::set_light(ctx, Some(base), 1.);
                    shell.paint(ctx, theme, false, Some((base, 1.)));
                    let style = ctx.style();
                    assert_eq!(style.visuals.dark_mode, dark);
                    assert_eq!(style.visuals.panel_fill, base);
                }
                crate::frost::set_light(ctx, None, 0.);
                shell.paint(ctx, theme, false, None);
                let restored = &ctx.style().visuals;
                assert_eq!(restored.panel_fill, saved.panel_fill);
                assert_eq!(restored.text_color(), saved.text_color());
                assert_eq!(restored.dark_mode, saved.dark_mode);
            });
        }
    }

    #[test]
    fn preview_light_tracks_the_art_and_fixed_mode_restores_the_saved_theme() {
        for tone in [0., 1.] {
            let saved = Colors::at(tone);
            for (edge, glow) in [(Color32::RED, Color32::BLUE), (Color32::BLUE, Color32::RED)] {
                let (open, dark) = saved.preview(edge, glow, 1.);
                let reddish = |c: Color32| c.r() > c.b();
                assert_eq!(reddish(open.ground), reddish(edge));
                assert_eq!(reddish(open.bright), reddish(edge));
                assert_eq!(reddish(open.cast), reddish(glow));
                assert_eq!(dark, edge == Color32::BLUE);
                let (fg, bg) = (luminance(open.ink), luminance(open.ground));
                assert!((fg.max(bg) + 0.05) / (fg.min(bg) + 0.05) >= 4.5);
                let (shut, _) = saved.preview(edge, glow, 0.);
                assert_eq!(shut.ground, saved.ground);
                assert_eq!(shut.bright, saved.bright);
                assert_eq!(shut.cast, saved.cast);
                assert_eq!(shut.selected, saved.selected);
            }
        }
    }

    #[test]
    fn expanded_preview_uses_one_opaque_ground_in_both_themes() {
        for theme in [0., 1.] {
            for (base, dark) in [
                (Color32::from_rgb(8, 15, 34), true),
                (Color32::from_rgb(231, 214, 189), false),
            ] {
                let (colors, is_dark) = Colors::at(theme).wallpaper(base, 1.);
                assert_eq!([colors.bright, colors.ground, colors.cast], [base; 3]);
                assert_eq!(is_dark, dark);
            }
        }
    }

    #[test]
    fn page_reveal_settles_the_controls_without_changing_scroll_extent() {
        let ctx = egui::Context::default();
        let mut reveal = Reveal::default();
        let mut sample = |time, changed| {
            let mut bounds = Rect::NOTHING;
            let mut extent = Vec2::ZERO;
            let _ = ctx.run(
                egui::RawInput {
                    time: Some(time),
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(510., 360.))),
                    ..Default::default()
                },
                |ctx| {
                    let progress = reveal.progress(ctx, changed);
                    egui::CentralPanel::default().show(ctx, |ui| {
                        extent = egui::ScrollArea::vertical()
                            .show(ui, |ui| {
                                reveal_page_content(ui, progress, |ui| {
                                    bounds = ui.button("Apply").rect;
                                    ui.add_space(480.);
                                });
                            })
                            .content_size;
                    });
                },
            );
            (bounds, extent)
        };

        let (start, start_extent) = sample(1., true);
        let (middle, middle_extent) = sample(1.04, false);
        let (settled, settled_extent) = sample(1.2, false);
        assert!(start.top() > middle.top() && middle.top() > settled.top());
        assert_eq!(start.left(), settled.left());
        assert_eq!(start.size(), settled.size());
        assert!((start_extent - settled_extent).length() < 0.02);
        assert!((middle_extent - settled_extent).length() < 0.02);

        let (next_page, _) = sample(1.21, true);
        assert_eq!(next_page, start);

        ctx.style_mut(|style| style.animation_time = 0.);
        let (reduced_motion, _) = sample(1.22, true);
        assert_eq!(reduced_motion, settled);
    }
}

/// Brief highlight on the first engraved lip. The bend is the same cubic
/// as the one in add_case_traces, in the original 1600 × 1000 design space.
pub fn trace_light(painter: &egui::Painter, rect: Rect, color: Color32, t: f32) {
    let head = t * 1960. - 40.;
    let map = |v: Vec2| rect.min + v * (rect.size() / vec2(1600., 1000.));
    let bend = |f: f32| {
        let s = 1. - f;
        vec2(1018., 74.) * s.powi(3)
            + vec2(1099., 74.) * (3. * s * s * f)
            + vec2(1112., 29.) * (3. * s * f * f)
            + vec2(1163., 29.) * f.powi(3)
    };
    let segment = |a: Vec2, b: Vec2| {
        let d = (head - a.x) / 300.;
        if (0.0..1.0).contains(&d) {
            let gain = (1. - d).powi(2);
            painter.line_segment(
                [map(a), map(b)],
                Stroke::new(1.4_f32, color.gamma_multiply(gain * 0.91)),
            );
        }
    };
    for i in 0..126 {
        let x = i as f32 * 8.;
        if x + 8. > head - 300. && x < head {
            segment(vec2(x, 74.), vec2(x + 8., 74.));
        }
    }
    segment(vec2(1008., 74.), bend(0.));
    for i in 0..16 {
        segment(bend(i as f32 / 16.), bend((i + 1) as f32 / 16.));
    }
    for i in 0..55 {
        let x = 1163. + i as f32 * 8.;
        if x + 8. > head - 300. && x < head {
            segment(vec2(x, 29.), vec2(x + 8., 29.));
        }
    }
}
