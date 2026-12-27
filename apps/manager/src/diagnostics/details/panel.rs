use super::*;
use crate::folder_picker;
use eframe::egui::{self, RichText};
use std::sync::mpsc::{self, Receiver, TryRecvError};

#[derive(Default)]
pub struct Panel {
    pub requested: bool,
    opened: bool,
    preview: bool,
    sections: Sections,
    snapshot: String,
    log: String,
    loading: Option<Receiver<(String, String)>>,
    picker: Option<Receiver<folder_picker::SelectionReply>>,
    saving: Option<Receiver<std::io::Result<PathBuf>>>,
    message: String,
    last_failure: Option<(u64, String)>,
    observed: Option<u64>,
    waiting: bool,
    initial: PathBuf,
}

fn collect(dir: &Path, luid: Option<u64>) -> (String, String) {
    let hardware = hardware(luid);
    let player = tail(&dir.join("player.log"));
    let manager = tail(&dir.join("manager.log"));
    let mut log = events(
        player.as_deref().unwrap_or(""),
        manager.as_deref().unwrap_or(""),
        now_ms(),
    );
    if log.is_empty() {
        log = lang(
            "最近 10 分钟内未发现相关事件。",
            "No relevant events in the last 10 minutes.",
        )
        .into()
    }
    for (missing, name) in [
        (player.is_err(), "player.log"),
        (manager.is_err(), "manager.log"),
    ] {
        if missing {
            let _ = write!(
                log,
                "\n{name} · {}",
                lang("无法读取日志", "Log unavailable")
            );
        }
    }

    (hardware, log)
}

impl Panel {
    pub fn active(&self) -> bool {
        self.opened || self.requested
    }
    pub fn observe(&mut self, s: &Value) {
        let now = now_ms();
        self.observed = Some(now);
        self.waiting = false;
        if matches!(
            summary(s),
            "画面提交失败" | "画面提交结果未知" | "键盘屏未连接" | "正在恢复显卡设备"
        ) || s["error"].as_str().is_some_and(|e| !e.is_empty())
        {
            self.last_failure = Some((now, snapshot(s)));
        }
    }
    fn capture(&mut self, s: &Value, dir: PathBuf, ctx: &egui::Context, errors: [(&str, &str); 2]) {
        self.snapshot = snapshot(s);
        for (source, error) in errors {
            if !error.is_empty() {
                let _ = writeln!(
                    self.snapshot,
                    "{source}={}",
                    failure_code(error).unwrap_or_else(|| "reported".into())
                );
            }
        }
        if let Some((at, fault)) = &self.last_failure {
            let age = now_ms().saturating_sub(*at);
            if age <= 600000 && self.snapshot != *fault {
                let _ = write!(
                    self.snapshot,
                    "\n{} (-{age} ms)\n{fault}",
                    lang("上次检测到异常时的状态", "Last recorded issue")
                );
            }
        }
        self.log.clear();
        let luid = (s["running"] == true)
            .then(|| s["gpuAdapterLuid"].as_u64())
            .flatten();
        let (tx, rx) = mpsc::channel();
        let ctx = ctx.clone();
        self.loading = Some(rx);
        let _ = std::thread::Builder::new()
            .name("diagnostics-summary".into())
            .spawn(move || {
                let _ = tx.send(collect(&dir, luid));
                ctx.request_repaint();
            });
    }
    fn poll(&mut self, ctx: &egui::Context) {
        let failed = lang(
            "报告导出失败。请检查文件夹的写入权限，或选择其他位置。",
            "Could not export the report. Check write permissions or choose another folder.",
        );
        if let Some(rx) = &self.loading {
            match rx.try_recv() {
                Ok((hw, log)) => {
                    self.snapshot.push_str(&hw);
                    self.log = log;
                    self.loading = None;
                }
                Err(TryRecvError::Disconnected) => {
                    self.log = lang(
                        "无法读取运行日志，报告中未附加事件记录。",
                        "Could not read the logs. No events were included.",
                    )
                    .into();
                    self.loading = None;
                }
                _ => {}
            }
        }
        if let Some(rx) = &self.picker {
            match rx.try_recv() {
                Ok(Ok(mut paths)) => {
                    self.picker = None;
                    if let Some(path) = paths.pop() {
                        self.initial = path.clone();
                        let text = self.sections.render(&self.snapshot, &self.log);
                        let (tx, rx) = mpsc::channel();
                        self.saving = Some(rx);
                        let ctx = ctx.clone();
                        let _ = std::thread::Builder::new()
                            .name("diagnostics-export".into())
                            .spawn(move || {
                                let _ = tx.send(export(&path, &text));
                                ctx.request_repaint();
                            });
                    }
                }
                Err(TryRecvError::Empty) => {}
                _ => {
                    self.picker = None;
                    self.message = failed.into();
                }
            }
        }
        if let Some(rx) = &self.saving {
            match rx.try_recv() {
                Ok(Ok(path)) => {
                    self.message = format!(
                        "{}  {}",
                        lang("报告已保存为", "Report saved as"),
                        path.file_name().unwrap_or_default().to_string_lossy()
                    );
                    self.saving = None;
                }
                Err(TryRecvError::Empty) => {}
                _ => {
                    self.saving = None;
                    self.message = failed.into();
                }
            }
        }
        if self.loading.is_some() || self.saving.is_some() || self.picker.is_some() {
            ctx.request_repaint_after(std::time::Duration::from_millis(160));
        }
    }

    pub fn show(
        &mut self,
        ctx: &egui::Context,
        frame: &eframe::Frame,
        status: &Value,
        logs: PathBuf,
        errors: [(&str, &str); 2],
    ) -> bool {
        if std::mem::take(&mut self.requested) && !self.opened {
            self.opened = true;
            self.message.clear();
            self.preview = false;
        }
        if !self.opened {
            return false;
        }
        self.poll(ctx);
        let mut close = false;
        let mut refresh = false;
        let busy = self.picker.is_some() || self.saving.is_some();
        let dialog = action75_manager::popup_style::show(
            ctx,
            egui::Id::new("diagnostics-panel"),
            |ui| {
                let width = match (self.preview, english()) {
                    (true, true) => 568.,
                    (true, false) => 512.,
                    (false, true) => 480.,
                    (false, false) => 420.,
                };
                ui.set_width((ctx.content_rect().width() - 76.).clamp(280., width));
                ui.horizontal(|ui| {
                    ui.heading(if self.preview {
                        lang("诊断报告", "Diagnostic report")
                    } else {
                        lang("运行诊断", "Diagnostics")
                    });
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        ui.add_enabled_ui(!busy, |ui| {
                            close = crate::ui_chrome::icon_button(
                                ui,
                                crate::ui_chrome::Icon::CloseWindow,
                                lang("关闭", "Close"),
                                30.,
                            )
                            .clicked();
                        });
                    });
                });
                ui.add_enabled_ui(!busy, |ui| {
                    if self.preview {
                        self.report(ui, frame);
                        return;
                    }
                    overview(ui, status);
                    if let Some(at) = self.observed {
                        let age = now_ms().saturating_sub(at) / 1000;
                        ui.weak(match (english(), age) {
                            (false, 0) => "刚刚更新".to_owned(),
                            (false, _) => format!("{age} 秒前更新"),
                            (true, 0) => "Updated just now".to_owned(),
                            (true, 1) => "Updated 1 second ago".to_owned(),
                            (true, _) => format!("Updated {age} seconds ago"),
                        });
                    }
                    ui.separator();
                    ui.horizontal_wrapped(|ui| {
                        let button = egui::Button::new(lang("刷新状态", "Refresh status"));
                        if ui.add_enabled(!self.waiting, button).clicked() {
                            refresh = true;
                            self.waiting = true;
                            self.message.clear();
                        }
                        let report = primary(ui, lang("查看诊断报告", "View report"));
                        if ui.add(report).clicked() {
                            self.capture(status, logs, ctx, errors);
                            self.preview = true;
                            self.message.clear();
                        }
                        ui.weak(lang("仅在本机处理", "Processed locally"));
                    });
                });
                if !self.message.is_empty() {
                    ui.label(&self.message);
                }
            },
        );
        if !busy && (close || dialog.should_close()) {
            *self = Self {
                last_failure: self.last_failure.take(),
                observed: self.observed,
                ..Default::default()
            };
        }
        refresh
    }

    fn report(&mut self, ui: &mut egui::Ui, frame: &eframe::Frame) {
        ui.weak(lang(
            "报告仅在本机生成，不包含文件路径、具体按键或屏幕截图。",
            "Generated locally. File paths, individual keystrokes and screenshots are excluded.",
        ));
        ui.horizontal_wrapped(|ui| {
            let status = ui.checkbox(&mut self.sections.status, lang("运行状态", "Status"));
            let events = ui.checkbox(
                &mut self.sections.events,
                lang("最近 10 分钟的事件", "Events in the last 10 minutes"),
            );
            if status.changed() || events.changed() {
                self.message.clear();
            }
        });
        let pending = self.loading.is_some();
        let text = self.sections.render(&self.snapshot, &self.log);
        let ready = !pending && !text.is_empty();
        egui::Frame::new()
            .corner_radius(10)
            .fill(ui.visuals().faint_bg_color)
            .inner_margin(12)
            .show(ui, |ui| {
                let height = (ui.ctx().content_rect().height() - 320.).clamp(115., 300.);
                egui::ScrollArea::vertical()
                    .id_salt("diagnostics-text")
                    .max_height(height)
                    .auto_shrink([false, false])
                    .show(ui, |ui| {
                        if pending {
                            ui.spinner();
                        } else if text.is_empty() {
                            ui.weak(lang("请选择报告内容。", "Select a section to include."));
                        } else {
                            // A borrowed str is read-only. Bypass label translation so the
                            // text selected here matches the clipboard and file exactly.
                            let mut contents = text.as_str();
                            ui.add(
                                egui::TextEdit::multiline(&mut contents)
                                    .desired_width(f32::INFINITY)
                                    .frame(false)
                                    .layouter(&mut |ui, buf, width| {
                                        let job = egui::text::LayoutJob::simple(
                                            buf.as_str().to_owned(),
                                            egui::TextStyle::Body.resolve(ui.style()),
                                            ui.visuals().text_color(),
                                            width,
                                        );
                                        ui.fonts_mut(|f| f.layout_job_verbatim(job))
                                    }),
                            );
                        }
                    });
            });
        ui.horizontal_wrapped(|ui| {
            if ui.button(lang("返回", "Back")).clicked() {
                self.preview = false;
                self.message.clear();
            }
            let copy = egui::Button::new(lang("复制报告", "Copy report"));
            if ui.add_enabled(ready, copy).clicked() {
                ui.ctx().copy_text(text);
                self.message = lang("报告已复制。", "Report copied.").into();
            }
            let save = primary(ui, lang("导出报告…", "Export report…"));
            if ui.add_enabled(ready, save).clicked() {
                self.message.clear();
                match folder_picker::open_dialog(
                    frame,
                    ui.ctx(),
                    self.initial.clone(),
                    lang("选择诊断报告保存位置", "Choose a report folder"),
                    folder_picker::Selection::Folder,
                ) {
                    Ok(rx) => self.picker = Some(rx),
                    Err(_) => {
                        self.message = lang(
                            "无法打开文件夹选择窗口，请重试。",
                            "Could not open the folder picker. Try again.",
                        )
                        .into();
                    }
                }
            }
        });
    }
}

fn primary(ui: &egui::Ui, label: &str) -> egui::Button<'static> {
    egui::Button::new(RichText::new(label).color(ui.visuals().window_fill()))
        .fill(crate::frost::accent(ui))
        .stroke(egui::Stroke::NONE)
}

fn overview(ui: &mut egui::Ui, s: &Value) {
    let online = s["running"] == true;
    let label = summary(s);
    ui.label(RichText::new(tr(label)).size(14.).strong());
    let unknown = lang("暂无数据", "Unavailable");
    let flag = |key: &str, a: &'static str, b: &'static str| {
        if !online {
            unknown
        } else {
            match s[key].as_bool() {
                Some(true) => a,
                Some(false) => b,
                _ => unknown,
            }
        }
    };
    let display = if online && s["monitorConnected"] == true && s["outputReady"] == true {
        match (s["outputWidth"].as_u64(), s["outputHeight"].as_u64()) {
            (Some(w), Some(h)) => format!("{w} × {h}"),
            _ => unknown.into(),
        }
    } else {
        flag(
            "monitorConnected",
            lang("输出未就绪", "Output not ready"),
            lang("未连接", "Disconnected"),
        )
        .to_string()
    };
    let keys = if online && s["selectedKeyboardDevices"] == 0 {
        lang("未找到匹配的键盘", "No matching keyboard")
    } else {
        flag(
            "rawInputRegistered",
            lang("已启用", "Enabled"),
            lang("未启用", "Disabled"),
        )
    };
    let render = if online {
        match s["dx12Presentation"].as_str() {
            Some("host-composition") => {
                lang("DirectX 12 · 宿主合成", "DirectX 12 · Host composition")
            }
            Some("shared-copy") => lang(
                "DirectX 12 · 共享纹理复制",
                "DirectX 12 · Shared texture copy",
            ),
            _ => unknown,
        }
    } else {
        unknown
    };
    let result = if online && s["monitorConnected"] != false {
        match result_code(s) {
            _ if s["presentation"] == "unknown" => lang("尚未确认", "Unconfirmed").to_owned(),
            _ if s["presentPending"] == true => lang("等待提交", "Pending").to_owned(),
            Some(0) if s["presentation"] == "submitted" => lang("提交成功", "Submitted").to_owned(),
            Some(0x087a0001) => lang("窗口被遮挡", "Window occluded").to_owned(),
            Some(0x887a000a) => lang("显卡正忙", "GPU busy").to_owned(),
            Some(v) if v & 0x80000000 != 0 => format!("{} (0x{v:08X})", lang("提交失败", "Failed")),
            Some(v) if v != 0 => format!("0x{v:08X}"),
            _ => unknown.to_owned(),
        }
    } else {
        unknown.into()
    };
    for (title, value) in [
        (lang("键盘屏幕", "Keyboard display"), display.as_str()),
        (lang("键盘输入", "Keyboard input"), keys),
        (lang("渲染路径", "Render path"), render),
        (
            lang("最近一次画面提交结果", "Last frame submission"),
            result.as_str(),
        ),
    ] {
        ui.separator();
        ui.horizontal(|ui| {
            ui.label(title);
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                ui.label(value);
            });
        });
    }
}
