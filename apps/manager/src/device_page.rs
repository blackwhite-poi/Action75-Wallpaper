use crate::{
    Manager, core, exclusive_ui, game_compat,
    monitor_ui::{
        self, guide,
        layout::{self, Layout},
    },
    ui_style,
};
use core::Job;
use eframe::egui::{self, Align, Color32, RichText, Stroke, Ui, vec2};
use serde_json::{Value, json};

const RECTANGLE_ERROR: &str = "Remaining displays cannot be represented by one safe rectangle";

// Game input depends on the keyboard and the relay. Display geometry is
// deliberately absent here; it only matters to the mouse restriction.
fn input_problem(status: &Value) -> Option<&'static str> {
    if status["running"] == false {
        return Some("请先连接播放器");
    }
    if status["inputElevated"] == true {
        return Some("请以普通权限启动播放器");
    }
    if status["gameInputSupported"] == false {
        return Some("请选择 Action75 键盘");
    }
    if status["gameInputSupported"] != true {
        return Some("正在确认键盘状态");
    }
    if status["gameInputActive"] == true {
        return None;
    }
    if status["gameInputAvailable"] == false {
        return Some("缺少游戏输入组件，请更新软件");
    }
    if status["selectedKeyboardDevices"] == 0 {
        return Some("请连接 Action75 键盘");
    }
    None
}

fn open_display_settings() -> bool {
    use windows::{
        Win32::UI::{Shell::ShellExecuteW, WindowsAndMessaging::SW_SHOWNORMAL},
        core::w,
    };
    // This only opens the Windows page. Placement is always changed by the user.
    let result = unsafe {
        ShellExecuteW(
            None,
            w!("open"),
            w!("ms-settings:display"),
            None,
            None,
            SW_SHOWNORMAL,
        )
    };
    result.0 as usize > 32
}

fn divide(ui: &mut Ui) {
    let pad = if ui.ctx().content_rect().height() < 760. {
        9.
    } else {
        17.
    };
    ui.add_space(pad);
    let (line, _) = ui.allocate_exact_size(vec2(ui.available_width(), 1.), egui::Sense::hover());
    ui.painter().hline(
        line.x_range(),
        line.center().y,
        Stroke::new(1_f32, ui.visuals().text_color().gamma_multiply(0.20)),
    );
    ui.add_space(pad);
}

impl Manager {
    pub(crate) fn can_game_compat(&self) -> bool {
        self.compat.is_none()
            && self.status["gameInputPending"] != true
            && input_problem(&self.status).is_none()
    }

    pub(crate) fn devices_page(&mut self, ui: &mut Ui) {
        let compact = ui.ctx().content_rect().height() < 760.;
        let connected = self
            .monitors
            .iter()
            .any(|m| m["selected"] == true || monitor_ui::keyboard_resolution(m));
        let layout = match layout::analyze(&self.monitors) {
            // Don't show a green check next to a conflicting live guard report
            // while Windows is publishing the updated display positions.
            Layout::Ready if self.status["displayGuardError"] == RECTANGLE_ERROR => Layout::Unknown,
            _ if self.status["monitorConnected"] == false || self.status["running"] == false => {
                Layout::Unknown
            }
            other => other,
        };
        ui.label(RichText::new("设备与输出").font(ui_style::display_font(32.)));
        ui.add_space(if compact { 16. } else { 32. });
        let width = ui.available_width();
        if width < 710. {
            self.device_keyboard(ui);
            divide(ui);
            self.device_options(ui, layout);
            divide(ui);
            self.device_displays(ui, connected, layout);
        } else {
            let gap = if width < 960. { 36. } else { 54. };
            let left = ((width - gap) * 0.39).clamp(292., 455.).round();
            let top = ui.cursor().top();
            let middle = ui.cursor().left() + left + gap * 0.5;
            let row = ui.horizontal_top(|ui| {
                let spacing = ui.spacing().item_spacing;
                ui.spacing_mut().item_spacing.x = gap;
                for (controls, w) in [(true, left), (false, width - left - gap)] {
                    ui.allocate_ui_with_layout(
                        vec2(w, 0.),
                        egui::Layout::top_down(Align::Min),
                        |ui| {
                            ui.spacing_mut().item_spacing = spacing;
                            ui.set_width(w);
                            if controls {
                                self.device_keyboard(ui);
                                divide(ui);
                                self.device_options(ui, layout);
                            } else {
                                self.device_displays(ui, connected, layout);
                            }
                        },
                    );
                }
            });
            ui.painter().vline(
                middle,
                top..=row.response.rect.bottom(),
                Stroke::new(1_f32, ui.visuals().text_color().gamma_multiply(0.16)),
            );
        }
    }

    fn device_displays(&mut self, ui: &mut Ui, connected: bool, layout: Layout) {
        let wide = ui.available_width() >= 440.;
        ui.horizontal(|ui| {
            ui.label(RichText::new("显示器布局").size(18.).strong());
            if !self.monitors.is_empty() {
                ui.weak(format!("{} 台", self.monitors.len()));
            }
            ui.with_layout(egui::Layout::right_to_left(Align::Center), |ui| {
                ui.spacing_mut().item_spacing.x = 16.;
                let color = ui.visuals().weak_text_color();
                let refresh = if self.refreshing_devices {
                    "正在刷新…"
                } else {
                    "刷新设备 ↗"
                };
                if ui
                    .add_enabled(
                        !self.refreshing_devices && !self.selecting,
                        egui::Link::new(RichText::new(refresh).color(color)),
                    )
                    .clicked()
                {
                    self.error.clear();
                    self.request_devices(Job::RefreshDevices);
                }
                let label = if wide {
                    "打开 Windows 显示设置 ↗"
                } else {
                    "显示设置 ↗"
                };
                if ui
                    .link(RichText::new(label).color(color))
                    .on_hover_text("打开 Windows 显示设置")
                    .clicked()
                    && !open_display_settings()
                {
                    self.error = "请在 Windows 设置中选择「系统」→「显示」。".into();
                }
            });
        });
        ui.add_space(10.);
        if !connected {
            self.monitor_guide(ui);
        }
        if let Some(error) = self.status["monitorError"]
            .as_str()
            .filter(|s| !s.trim().is_empty())
        {
            ui.colored_label(ui.visuals().error_fg_color, error);
        }
        if let Some(m) = monitor_ui::topology(ui, &self.monitors, layout) {
            self.select_monitor(m);
        }
        ui.add_space(12.);
        guide::explain(ui, layout, &self.monitors);
    }

    fn device_keyboard(&mut self, ui: &mut Ui) {
        ui.label(RichText::new("键盘输入").size(18.).strong())
            .on_hover_text("按键没有特效时，请确认已选中 Action75 键盘。");
        ui.add_space(10.);
        let mut choice = None;
        let current = self
            .devices
            .iter()
            .find(|d| d["selected"] == true)
            .and_then(|d| d["label"].as_str())
            .unwrap_or(if self.devices.is_empty() {
                "未检测到键盘，请刷新设备"
            } else {
                "请选择键盘"
            });
        ui.add_enabled_ui(!self.devices.is_empty(), |ui| {
            ui.spacing_mut().interact_size.y = 32.;
            egui::ComboBox::from_id_salt("input_devices")
                .width(ui.available_width())
                .height(220.)
                .truncate()
                .selected_text(current)
                .show_ui(ui, |ui| {
                    for d in &self.devices {
                        let selected = d["selected"] == true;
                        let label = d["label"].as_str().unwrap_or("键盘");
                        if ui.selectable_label(selected, label).clicked() && !selected {
                            choice = Some(d["id"].clone());
                        }
                    }
                });
        });
        if let Some(id) = choice {
            self.send(json!({"action":"setSettings","settings":{"deviceGroup":id}}));
            self.request_devices(Job::ReadDevices);
        }
    }

    fn device_options(&mut self, ui: &mut Ui, layout: Layout) {
        ui.label(RichText::new("游戏输入").size(18.).strong());
        ui.add_space(10.);
        ui.spacing_mut().item_spacing.y = 5.;
        let active = self.status["gameInputActive"] == true;
        let pending = self.compat.is_some() || self.status["gameInputPending"] == true;
        let problem = input_problem(&self.status);
        let enabled = self.can_game_compat();
        let label = if active {
            "关闭游戏输入兼容"
        } else {
            "开启游戏输入兼容"
        };
        let game = ui.horizontal_wrapped(|ui| {
            let mut button = egui::Button::new(label);
            if !enabled {
                let gray = if ui.visuals().dark_mode { 74 } else { 181 };
                button = button.fill(Color32::from_gray(gray)).stroke(Stroke::NONE);
            }
            if ui.add_enabled(enabled, button).clicked() {
                self.error.clear();
                self.compat = Some(game_compat::begin(
                    self.root.clone(),
                    ui.ctx().clone(),
                    !active,
                ));
            }
            if pending || self.compat.is_some() {
                ui.spinner();
                ui.weak("正在处理…");
            } else if let Some(reason) = problem {
                ui.colored_label(guide::accent(ui, true), reason);
            } else if active {
                ui.colored_label(guide::accent(ui, false), "已开启");
            }
        });
        let detail = if active {
            "管理员游戏中的 Action75 按键可触发特效。"
        } else if problem.is_some() {
            "用于响应以管理员权限运行的游戏中的按键。"
        } else {
            "游戏中没有按键特效时，可开启并确认 Windows 授权。"
        };
        if problem.is_some() || pending {
            ui.label(RichText::new(detail).small().weak());
        } else {
            game.response.on_hover_text(detail);
        }
        if !pending
            && problem.is_none()
            && let Some(error) = game_compat::input_error(&self.status)
        {
            ui.weak(error);
        }
        if self.status["gameInputSaveFailed"] == true {
            ui.colored_label(guide::accent(ui, true), "游戏输入偏好保存失败，请检查配置目录后重试。");
        } else if self.status["gameInputEnabled"] == true && !pending {
            ui.horizontal_wrapped(|ui| {
                ui.weak("下次启动自动开启，Windows 可能要求授权。");
                if !active && ui.small_button("取消自动开启").clicked() {
                    self.error.clear();
                    self.compat = Some(game_compat::begin(self.root.clone(), ui.ctx().clone(), false));
                }
            });
        }
        divide(ui);
        ui.label(RichText::new("副屏设置").size(18.).strong());
        ui.add_space(10.);
        let guard_error = self.status["displayGuardError"]
            .as_str()
            .unwrap_or("")
            .trim();
        let blocked = matches!(layout, Layout::Overlap) || guard_error == RECTANGLE_ERROR;
        let requested = self.exclusive.acknowledged;
        let disconnected = self.status["monitorConnected"] == false;
        // Leave an already requested restriction clearable if the user moved
        // the displays. Never flip a persisted preference on their behalf.
        let may_toggle =
            self.status["running"] == true && (requested || (!blocked && !disconnected));
        let request = ui
            .horizontal_wrapped(|ui| {
                let (toggle, request) = ui
                    .add_enabled_ui(may_toggle, |ui| exclusive_ui::show(ui, &mut self.exclusive))
                    .inner;
                toggle.on_hover_text("校准时会临时解除鼠标限制。");
                request
            })
            .inner;
        if let Some(request) = request
            && self
                .tx
                .send(Job::SetExclusive {
                    generation: request.generation,
                    request: request.json(),
                })
                .is_err()
        {
            self.exclusive
                .fail(request.generation, "操作失败，请重新打开软件后重试".into());
        }
        let help = if disconnected {
            "请连接键盘副屏"
        } else if blocked && requested {
            "鼠标限制暂未生效。调整后，在 Windows 中点「应用」。"
        } else if blocked {
            "在 Windows 中应用新布局后，即可开启鼠标限制。"
        } else {
            "开启后，鼠标无法移入键盘副屏。校准时会临时解除。"
        };
        if blocked || disconnected {
            ui.label(RichText::new(help).small().weak());
        }
        if !self.exclusive.error.is_empty() {
            ui.colored_label(ui.visuals().error_fg_color, &self.exclusive.error);
        } else if !guard_error.is_empty() && guard_error != RECTANGLE_ERROR {
            ui.colored_label(ui.visuals().error_fg_color, guard_error);
        }
        ui.add_space(11.);
        let requested = self.status["hideKeyboardTaskbar"].as_bool();
        let mut hide_taskbar = requested.unwrap_or(false);
        if ui
            .add_enabled(
                requested.is_some() && self.status["running"] == true,
                egui::Checkbox::new(&mut hide_taskbar, "隐藏键盘副屏任务栏"),
            )
            .on_hover_text("壁纸运行时隐藏键盘副屏上的 Windows 任务栏。")
            .changed()
        {
            self.send(
                json!({"action":"setSettings","settings":{"hideKeyboardTaskbar":hide_taskbar}}),
            );
        }
        if self.status["keyboardTaskbarFailed"] == true {
            ui.colored_label(
                ui.visuals().error_fg_color,
                "暂时无法隐藏键盘副屏上的任务栏。",
            );
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keyboard_menu_selects_by_device_id() {
        use egui::{Event, Modifiers, PointerButton, Pos2, RawInput, Rect};
        use std::sync::mpsc;
        let (tx, jobs) = mpsc::channel();
        let (_, rx) = mpsc::channel();
        let mut m = Manager::with_channels(Default::default(), tx, rx);
        m.devices = vec![
            json!({"id":"a","label":"Action75","selected":true}),
            json!({"id":"b","label":"Other"}),
        ];
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        let mut frame = |events| {
            ctx.run(
                RawInput {
                    events,
                    screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(400., 400.))),
                    ..Default::default()
                },
                |ctx| {
                    egui::CentralPanel::default().show(ctx, |ui| m.device_keyboard(ui));
                },
            )
        };
        for label in ["Action75", "Other"] {
            frame(vec![]);
            let output = frame(vec![]);
            let pos = output
                .shapes
                .iter()
                .find_map(|s| match &s.shape {
                    egui::Shape::Text(t) if t.galley.job.text == label => {
                        Some(t.pos + t.galley.rect.center().to_vec2())
                    }
                    _ => None,
                })
                .expect(label);
            frame(vec![Event::PointerMoved(pos)]);
            for pressed in [true, false] {
                frame(vec![Event::PointerButton {
                    pos,
                    button: PointerButton::Primary,
                    pressed,
                    modifiers: Modifiers::NONE,
                }]);
            }
        }
        assert!(matches!(jobs.try_recv(),Ok(Job::Request(v)) if v["settings"]["deviceGroup"]=="b"));
    }

    #[test]
    fn input_uses_keyboard_and_relay_even_when_layout_is_blocked() {
        let mut s = json!({"gameInputSupported":true,"gameInputAvailable":true,
            "selectedKeyboardDevices":1,"displayGuardMode":"unsupported",
            "displayGuardError":RECTANGLE_ERROR});
        assert_eq!(input_problem(&s), None);
        s["selectedKeyboardDevices"] = json!(0);
        assert_eq!(input_problem(&s), Some("请连接 Action75 键盘"));
        s["gameInputAvailable"] = json!(false);
        assert_eq!(input_problem(&s), Some("缺少游戏输入组件，请更新软件"));
        s["gameInputActive"] = json!(true);
        assert_eq!(input_problem(&s), None);
    }

    #[test]
    fn offset_layouts_allow_enabling_and_overlap_allows_clearing() {
        use egui::{Event, Modifiers, PointerButton, Pos2, RawInput, Rect};
        use std::sync::mpsc;
        for (layout, requested, expected) in [
            (Layout::Gap, false, Some(true)),
            (Layout::Intrusion, false, Some(true)),
            (Layout::Overlap, false, None),
            (Layout::Overlap, true, Some(false)),
            (Layout::Gap, true, Some(false)),
            (Layout::Ready, false, Some(true)),
        ] {
            let (tx, jobs) = mpsc::channel();
            let (_, rx) = mpsc::channel();
            let mut m = Manager::with_channels(Default::default(), tx, rx);
            m.status = json!({"running":true,"monitorConnected":true,"exclusiveDisplay":requested,
                "gameInputSupported":true,"gameInputAvailable":true});
            m.exclusive.observe(&m.status);
            assert!(m.can_game_compat());
            let ctx = egui::Context::default();
            ui_style::install_fonts(&ctx);
            let mut frame = |events| {
                ctx.run(
                    RawInput {
                        events,
                        screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(520., 400.))),
                        ..Default::default()
                    },
                    |ctx| {
                        egui::CentralPanel::default().show(ctx, |ui| m.device_options(ui, layout));
                    },
                )
            };
            let first = frame(vec![]);
            let pos = first
                .shapes
                .iter()
                .find_map(|s| match &s.shape {
                    egui::Shape::Text(t) if t.galley.job.text == "防止鼠标移入键盘副屏" => {
                        Some(t.pos + t.galley.rect.center().to_vec2())
                    }
                    _ => None,
                })
                .unwrap();
            frame(vec![Event::PointerMoved(pos)]);
            for pressed in [true, false] {
                frame(vec![Event::PointerButton {
                    pos,
                    button: PointerButton::Primary,
                    pressed,
                    modifiers: Modifiers::NONE,
                }]);
            }
            let sent = jobs.try_recv().ok().map(|job| match job {
                Job::SetExclusive { request, .. } => {
                    request["settings"]["exclusiveDisplay"].as_bool().unwrap()
                }
                _ => panic!("unexpected job"),
            });
            assert_eq!(sent, expected);
        }
    }

    #[test]
    fn disconnected_and_elevated_players_do_not_report_a_monitor_issue() {
        let mut s = json!({"gameInputSupported":false, "running":false});
        assert_eq!(input_problem(&s), Some("请先连接播放器"));
        s["running"] = json!(true);
        assert_eq!(input_problem(&s), Some("请选择 Action75 键盘"));
        s["inputElevated"] = json!(true);
        assert_eq!(input_problem(&s), Some("请以普通权限启动播放器"));
    }
}
