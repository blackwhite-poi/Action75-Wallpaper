use crate::{
    performance::{HISTORY, MAX_STEP, PlayerProcesses, SAMPLE_INTERVAL, Sample, Session},
    ui_style,
};
use action75_manager::graphics_adapters::AdapterModel;
use eframe::egui::{
    self, Align, Align2, Color32, FontId, Layout, Pos2, Rect, RichText, Sense, Shape, Stroke, Ui,
    pos2, vec2,
};
#[cfg(test)]
use std::time::Duration;
use std::{collections::VecDeque, time::Instant};

const GIB: f32 = 1024. * 1024. * 1024.;
const MIB: f32 = 1024. * 1024.;

#[derive(Clone, Copy, Default, PartialEq, Eq)]
enum Scope {
    System,
    #[default]
    Player,
}

#[derive(Default)]
pub struct PerformancePage {
    session: Option<Session>,
    samples: VecDeque<Sample>,
    processors: u32,
    adapters: Vec<AdapterModel>,
    scope: Scope,
    processes: PlayerProcesses,
    failed: bool,
}

impl PerformancePage {
    pub fn start(&mut self) {
        if self.session.is_none() {
            self.session = Session::start(self.processes).ok();
            self.failed = self.session.is_none();
        }
    }

    pub fn shutdown(&mut self) {
        self.session = None;
    }

    pub fn update(&mut self, ctx: &egui::Context, visible: bool, processes: PlayerProcesses) {
        let changed = self.processes != processes;
        self.processes = processes;
        let Some(session) = &self.session else {
            return;
        };
        if changed {
            session.set_player(processes);
        }
        if !visible {
            session.park(&mut self.samples);
            return;
        }
        if let Some(hardware) = session.refresh(&mut self.samples) {
            self.processors = hardware.processors;
            self.adapters = hardware.adapters;
        }
        // Only the visible chart owns a repaint timer. The sampler never
        // wakes egui, including when no minimized frame reaches the manager.
        ctx.request_repaint_after(SAMPLE_INTERVAL);
    }

    pub fn show(&mut self, ui: &mut Ui, adapter_name: Option<&str>, adapter_luid: Option<u64>) {
        ui.set_max_width(ui.available_width().min(1240.));
        ui.horizontal_top(|ui| {
            ui.label(RichText::new("性能监控").font(ui_style::display_font(25.)));
            ui.allocate_ui_with_layout(
                vec2(ui.available_width(), 36.),
                Layout::right_to_left(Align::Center),
                |ui| {
                    for (scope, title) in [(Scope::System, "整机"), (Scope::Player, "壁纸播放器")]
                    {
                        let selected = self.scope == scope;
                        let accent = crate::frost::accent(ui);
                        let color = if selected {
                            accent
                        } else {
                            ui.visuals().text_color()
                        };
                        let response = ui.add(
                            egui::Button::new(RichText::new(title).size(13.).color(color))
                                .frame(false)
                                .selected(selected),
                        );
                        if response.clicked() {
                            self.scope = scope;
                        }
                        if selected || response.hovered() || response.has_focus() {
                            let rect = response.rect.shrink2(vec2(8., 0.));
                            ui.painter().hline(
                                rect.x_range(),
                                rect.bottom() - 1.,
                                Stroke::new(
                                    2_f32,
                                    accent.gamma_multiply(if selected { 1. } else { 0.5 }),
                                ),
                            );
                        }
                    }
                },
            );
        });
        ui.add_space(4.);
        let player = self.scope == Scope::Player;
        let offline = player && self.processes.player_pid() == 0;
        let now = Instant::now();
        let latest = self
            .samples
            .back()
            .filter(|sample| now.duration_since(sample.at) < SAMPLE_INTERVAL * 3);
        let current =
            latest.filter(|sample| !offline && (!player || sample.processes == self.processes));
        ui.label(
            RichText::new(if self.failed {
                "无法启动性能采样"
            } else if offline {
                "壁纸播放器未连接"
            } else if player && current.and_then(|sample| sample.player).is_none() {
                "正在等待播放器数据…"
            } else {
                "最近 60 秒  ·  每秒采样"
            })
            .size(13.)
            .weak(),
        );
        ui.separator();
        ui.add_space(if ui.ctx().content_rect().height() < 760. {
            4.
        } else {
            12.
        });

        let timeline = Timeline {
            samples: &self.samples,
            end: latest.map_or(now, |sample| sample.at),
            scope: self.scope,
            height: if ui.ctx().content_rect().height() < 760. {
                100.
            } else {
                126.
            },
        };
        let cpu = |sample: &Sample| {
            if player {
                sample.player?.cpu
            } else {
                sample.cpu
            }
        };
        let memory = |sample: &Sample| {
            if player {
                Some(sample.player?.working_set? as f32 / MIB)
            } else {
                Some(sample.memory?.used as f32 / GIB)
            }
        };
        let adapter_name =
            adapter_name.filter(|name| self.processes.player_pid() != 0 && !name.is_empty());
        let luid = adapter_name.and_then(|name| {
            adapter_luid.or_else(|| {
                // Older players only report the model name. A unique match is safe.
                let model = self.adapters.iter().find(|model| model.name == name)?;
                match model.luids.as_slice() {
                    [id] => Some(*id),
                    _ => None,
                }
            })
        });
        let gpu = |sample: &Sample| {
            if player && sample.player.is_none() {
                return None;
            }
            let load = sample.gpu.adapters.get(&luid?)?;
            Some(if player { load.player } else { load.system })
        };

        let [memory_ink, gpu_ink] = if ui.visuals().dark_mode {
            [
                Color32::from_rgb(131, 165, 222),
                Color32::from_rgb(80, 192, 175),
            ]
        } else {
            [
                Color32::from_rgb(61, 99, 159),
                Color32::from_rgb(21, 118, 109),
            ]
        };
        let cpu_ink = crate::frost::accent(ui);
        let system_capacity = latest.and_then(|sample| sample.memory.map(|v| v.total as f32 / GIB));
        let system_memory =
            if let Some((total, used)) = system_capacity.zip(current.and_then(memory)) {
                format!("共 {total:.1} GiB · {:.1}%", used * 100. / total)
            } else {
                "物理内存".into()
            };
        timeline.row(
            ui,
            Metric {
                title: "CPU",
                value: current.and_then(cpu),
                unit: Unit::Percent,
                ceiling: timeline.percent_ceiling(player, cpu),
                color: cpu_ink,
            },
            cpu,
            |ui| {
                let label = if player {
                    "整机 CPU 时间占比".to_owned()
                } else if self.processors > 0 {
                    format!("{} 个逻辑处理器", self.processors)
                } else {
                    "总利用率".to_owned()
                };
                ui.label(RichText::new(label).size(13.).weak());
            },
        );
        timeline.separator(ui);
        timeline.row(
            ui,
            Metric {
                title: "内存",
                value: current.and_then(memory),
                unit: if player { Unit::MiB } else { Unit::GiB },
                ceiling: if player {
                    (timeline.peak(memory) / 128.).ceil().max(1.) * 128.
                } else {
                    system_capacity.unwrap_or(1.)
                },
                color: memory_ink,
            },
            memory,
            |ui| {
                if player {
                    ui.label(RichText::new("播放器内存占用").size(13.).weak())
                        .on_hover_text("统计壁纸播放器及其渲染进程当前占用的物理内存，不含控制台。共享内存可能重复计算。");
                } else {
                    ui.label(RichText::new(&system_memory).size(13.).weak());
                }
            },
        );
        timeline.separator(ui);
        let last_chart = timeline.row(
            ui,
            Metric {
                title: "显卡",
                value: current.and_then(gpu),
                unit: Unit::Percent,
                ceiling: timeline.percent_ceiling(player, gpu),
                color: gpu_ink,
            },
            gpu,
            |ui| {
                let name = adapter_name.unwrap_or("等待播放器连接");
                ui.add(egui::Label::new(RichText::new(name).size(13.).weak()).truncate())
                    .on_hover_text(name);
            },
        );
        timeline.time_axis(ui, last_chart);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::performance::{GpuReadings, PhysicalMemory, PlayerLoad};

    fn draw(
        ctx: &egui::Context,
        page: &mut PerformancePage,
        events: Vec<egui::Event>,
    ) -> egui::FullOutput {
        ctx.run(
            egui::RawInput {
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, vec2(1080., 680.))),
                events,
                ..Default::default()
            },
            |ctx| {
                egui::TopBottomPanel::top("chrome")
                    .exact_height(50.)
                    .show(ctx, |_| {});
                egui::SidePanel::left("rail")
                    .exact_width(122.)
                    .show(ctx, |_| {});
                egui::CentralPanel::default()
                    .frame(egui::Frame::new().inner_margin(26))
                    .show(ctx, |ui| {
                        egui::ScrollArea::vertical().show(ui, |ui| page.show(ui, None, None));
                    });
            },
        )
    }

    fn visible_text(frame: &egui::FullOutput, label: &str) -> Option<Rect> {
        frame.shapes.iter().find_map(|shape| {
            let Shape::Text(text) = &shape.shape else {
                return None;
            };
            let bounds = text.galley.rect.translate(text.pos.to_vec2());
            (text.galley.job.text == label && shape.clip_rect.contains_rect(bounds))
                .then_some(bounds)
        })
    }

    fn processes(player_pid: u32, worker_pid: u32) -> PlayerProcesses {
        PlayerProcesses::from_status(&serde_json::json!({
            "running": player_pid != 0,
            "playerPid": player_pid,
            "nativeWorkerPid": worker_pid,
        }))
    }

    fn sample(processes: PlayerProcesses, player: Option<PlayerLoad>) -> Sample {
        Sample {
            at: Instant::now(),
            processes,
            cpu: Some(18.2),
            memory: Some(PhysicalMemory {
                used: 12 << 30,
                total: 32 << 30,
            }),
            player,
            gpu: GpuReadings::default(),
        }
    }

    fn refresh_frame(ctx: &egui::Context, page: &mut PerformancePage, visible: bool) -> Duration {
        let player = page.processes;
        let output = ctx.run(egui::RawInput::default(), |ctx| {
            page.update(ctx, visible, player);
        });
        output.viewport_output[&egui::ViewportId::ROOT].repaint_delay
    }

    #[test]
    fn hidden_page_schedules_no_frames_and_first_visible_frame_reads_recent_history() {
        let ctx = egui::Context::default();
        let player = processes(12, 23);
        let now = Instant::now();
        let samples = (0..=125).rev().map(|age| Sample {
            at: now - Duration::from_secs(age),
            ..sample(player, None)
        });
        let mut page = PerformancePage {
            session: Some(Session::replay(samples)),
            processes: player,
            ..Default::default()
        };
        // Let the initial egui frame settle, without relying on a Window.
        for _ in 0..3 {
            refresh_frame(&ctx, &mut page, false);
        }
        for _ in 0..3 {
            assert_eq!(refresh_frame(&ctx, &mut page, false), Duration::MAX);
        }
        assert!(page.samples.is_empty());
        let delay = refresh_frame(&ctx, &mut page, true);
        assert!(delay > Duration::ZERO && delay <= SAMPLE_INTERVAL);
        assert!(page.samples.len() >= 59);
        assert_eq!(page.samples.back().unwrap().at, now);
        for pair in page.samples.iter().zip(page.samples.iter().skip(1)) {
            assert_eq!(pair.1.at - pair.0.at, SAMPLE_INTERVAL);
        }
        assert_eq!(refresh_frame(&ctx, &mut page, false), Duration::MAX);
        assert!(page.samples.is_empty());
        refresh_frame(&ctx, &mut page, true);
        assert_eq!(page.samples.back().unwrap().at, now);
    }

    #[test]
    fn process_changes_break_player_lines_only_and_missed_ticks_break_both() {
        let player = processes(12, 23);
        let first = sample(player, None);
        let history = VecDeque::new();
        let mut timeline = Timeline {
            samples: &history,
            end: first.at,
            scope: Scope::Player,
            height: 100.,
        };
        for new in [
            player,
            processes(13, 23),
            processes(12, 24),
            processes(12, 0),
        ] {
            let mut next = sample(new, None);
            next.at = first.at + SAMPLE_INTERVAL;
            timeline.scope = Scope::Player;
            assert_eq!(timeline.continuous(&first, &next), new == player);
            timeline.scope = Scope::System;
            assert!(timeline.continuous(&first, &next));
            next.at += SAMPLE_INTERVAL;
            assert!(!timeline.continuous(&first, &next));
            timeline.scope = Scope::Player;
            assert!(!timeline.continuous(&first, &next));
        }
    }

    #[test]
    #[ignore = "collect Windows PDH readings for six seconds while no UI frames run"]
    fn live_sampler_preserves_hidden_history() {
        use std::sync::{
            Arc,
            atomic::{AtomicUsize, Ordering},
        };
        use std::thread;

        let ctx = egui::Context::default();
        let mut page = PerformancePage {
            processes: processes(std::process::id(), 0),
            ..Default::default()
        };
        page.start();
        assert!(!page.failed);
        let started = Instant::now();
        while page.samples.is_empty() {
            assert!(
                started.elapsed() < Duration::from_secs(15),
                "sampler startup"
            );
            thread::sleep(Duration::from_millis(50));
            refresh_frame(&ctx, &mut page, true);
        }
        assert!(page.processors > 0);
        let first = page.samples.back().unwrap().at;
        refresh_frame(&ctx, &mut page, false);
        assert_eq!(refresh_frame(&ctx, &mut page, false), Duration::MAX);
        let requests = Arc::new(AtomicUsize::new(0));
        let observed = requests.clone();
        ctx.set_request_repaint_callback(move |_| {
            observed.fetch_add(1, Ordering::Relaxed);
        });
        thread::sleep(Duration::from_millis(6250));
        assert_eq!(requests.load(Ordering::Relaxed), 0);
        refresh_frame(&ctx, &mut page, true);
        let count = page.samples.iter().filter(|s| s.at > first).count();
        assert!(count >= 5, "only {count} new samples");
        let last = page.samples.back().unwrap();
        assert!(last.at - first >= Duration::from_secs(5));
        assert!(last.at.elapsed() < SAMPLE_INTERVAL * 2);
        assert!(last.memory.is_some() && last.player.is_some());
        assert!(
            page.samples
                .iter()
                .any(|s| s.player.and_then(|p| p.cpu).is_some())
        );
        page.shutdown();
        assert!(page.session.is_none());
    }

    #[test]
    fn chart_statistics_count_visible_samples_only_and_ignore_gaps() {
        let processes = processes(11, 22);
        let mut samples = VecDeque::new();
        let end = Instant::now();
        for (age, cpu) in [(61, Some(90.)), (60, Some(4.)), (2, None), (0, Some(0.))] {
            let mut value = sample(processes, None);
            value.at = end - Duration::from_secs(age);
            value.cpu = cpu;
            samples.push_back(value);
        }
        let timeline = Timeline {
            samples: &samples,
            end,
            scope: Scope::System,
            height: 100.,
        };
        assert_eq!(timeline.statistics(|sample| sample.cpu), Some([2., 4.]));
        assert_eq!(timeline.statistics(|sample| sample.player?.cpu), None);
    }

    #[test]
    fn total_working_set_and_scope_explanation_fit_the_minimum_window() {
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        ctx.style_mut(|style| style.interaction.tooltip_delay = 0.);
        let processes = processes(11, 22);
        let mut page = PerformancePage {
            processes,
            samples: VecDeque::from([sample(
                processes,
                Some(PlayerLoad {
                    cpu: Some(1.5),
                    // The sampler supplies the sum of a 40 MiB player and 72 MiB worker.
                    working_set: Some((40 + 72) << 20),
                }),
            )]),
            ..Default::default()
        };
        let frame = draw(&ctx, &mut page, vec![]);
        for label in [
            "内存",
            "112",
            "MiB",
            "播放器内存占用",
            "平均",
            "峰值",
            "112 MiB",
            "现在",
        ] {
            assert!(
                visible_text(&frame, label).is_some(),
                "{label} must be visible"
            );
        }
        let position = visible_text(&frame, "播放器内存占用").unwrap().center();
        draw(&ctx, &mut page, vec![egui::Event::PointerMoved(position)]);
        let hovered = draw(&ctx, &mut page, vec![]);
        let explanation =
            "统计壁纸播放器及其渲染进程当前占用的物理内存，不含控制台。共享内存可能重复计算。";
        assert!(hovered.shapes.iter().any(|shape| matches!(&shape.shape,
            Shape::Text(text) if text.galley.text() == explanation)));
    }

    #[test]
    fn missing_player_reading_is_unavailable_instead_of_zero() {
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        let processes = processes(11, 22);
        let mut page = PerformancePage {
            processes,
            samples: VecDeque::from([sample(processes, None)]),
            ..Default::default()
        };
        let frame = draw(&ctx, &mut page, vec![]);
        assert!(visible_text(&frame, "正在等待播放器数据…").is_some());
        let missing = frame
            .shapes
            .iter()
            .filter(|shape| matches!(&shape.shape, Shape::Text(text) if text.galley.text() == "—"))
            .count();
        assert_eq!(missing, 3, "CPU, memory, and GPU must all be unavailable");
        assert!(visible_text(&frame, "MiB").is_none());
    }

    #[test]
    fn changed_host_or_worker_never_reuses_the_previous_current_reading() {
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        let original = processes(11, 22);
        for current in [
            processes(33, 22),
            processes(11, 44),
            processes(11, 0),
            processes(0, 0),
        ] {
            let mut page = PerformancePage {
                processes: original,
                samples: VecDeque::from([sample(
                    original,
                    Some(PlayerLoad {
                        cpu: Some(1.5),
                        working_set: Some(112 << 20),
                    }),
                )]),
                ..Default::default()
            };
            page.update(&ctx, false, current);
            let frame = draw(&ctx, &mut page, vec![]);
            assert!(visible_text(&frame, "112").is_none());
            assert!(visible_text(&frame, "MiB").is_none());
            let missing = frame
                .shapes
                .iter()
                .filter(
                    |shape| matches!(&shape.shape, Shape::Text(text) if text.galley.text() == "—"),
                )
                .count();
            assert_eq!(
                missing, 3,
                "old CPU, memory and GPU values must not be current"
            );
            assert_eq!(
                page.samples.len(),
                1,
                "real historical readings are retained"
            );
            let subtitle = if current.player_pid() == 0 {
                "壁纸播放器未连接"
            } else {
                "正在等待播放器数据…"
            };
            assert!(visible_text(&frame, subtitle).is_some());
            if current.player_pid() != 0 {
                page.samples.push_back(sample(
                    current,
                    Some(PlayerLoad {
                        cpu: Some(2.5),
                        working_set: Some(95 << 20),
                    }),
                ));
                assert!(visible_text(&draw(&ctx, &mut page, vec![]), "95").is_some());
            }
        }
    }

    #[test]
    fn player_is_default_and_system_can_be_selected_in_the_minimum_window() {
        let ctx = egui::Context::default();
        ui_style::install_fonts(&ctx);
        let now = Instant::now();
        let mut page = PerformancePage {
            samples: (0..3)
                .rev()
                .map(|second| Sample {
                    at: now - Duration::from_secs(second),
                    processes: PlayerProcesses::default(),
                    cpu: Some(18.2),
                    memory: Some(PhysicalMemory {
                        used: 12 << 30,
                        total: 32 << 30,
                    }),
                    player: None,
                    gpu: GpuReadings::default(),
                })
                .collect(),
            ..Default::default()
        };
        let frame = draw(&ctx, &mut page, vec![]);
        assert!(page.scope == Scope::Player);
        for label in [
            "整机",
            "壁纸播放器",
            "壁纸播放器未连接",
            "CPU",
            "内存",
            "显卡",
            "现在",
        ] {
            assert!(
                visible_text(&frame, label).is_some(),
                "{label} must be visible without scrolling"
            );
        }

        let pos = visible_text(&frame, "整机").unwrap().center();
        draw(&ctx, &mut page, vec![egui::Event::PointerMoved(pos)]);
        for pressed in [true, false] {
            draw(
                &ctx,
                &mut page,
                vec![egui::Event::PointerButton {
                    pos,
                    button: egui::PointerButton::Primary,
                    pressed,
                    modifiers: egui::Modifiers::NONE,
                }],
            );
        }
        assert!(page.scope == Scope::System);
        assert!(visible_text(&draw(&ctx, &mut page, vec![]), "32.0 GiB").is_some());
    }
}

#[derive(Clone, Copy)]
enum Unit {
    Percent,
    GiB,
    MiB,
}

impl Unit {
    fn text(self) -> &'static str {
        match self {
            Self::Percent => "%",
            Self::GiB => "GiB",
            Self::MiB => "MiB",
        }
    }

    fn number(self, value: f32) -> String {
        match self {
            Self::Percent if value > 0. && value < 1. => format!("{value:.2}"),
            Self::MiB => format!("{value:.0}"),
            _ => format!("{value:.1}"),
        }
    }

    fn tick(self, value: f32) -> String {
        match self {
            Self::GiB => format!("{value:.1} GiB"),
            _ => format!("{value:.0} {}", self.text()),
        }
    }
}

struct Metric {
    title: &'static str,
    value: Option<f32>,
    unit: Unit,
    ceiling: f32,
    color: Color32,
}

struct Timeline<'a> {
    samples: &'a VecDeque<Sample>,
    end: Instant,
    scope: Scope,
    height: f32,
}

impl Timeline<'_> {
    // Use only points visible in this chart. Missing samples are gaps, never zeroes.
    fn statistics(&self, read: impl Fn(&Sample) -> Option<f32>) -> Option<[f32; 2]> {
        let mut count = 0;
        let mut total = 0.;
        let mut peak = 0_f32;
        for value in self
            .samples
            .iter()
            .filter(|s| self.end.saturating_duration_since(s.at) <= HISTORY)
            .filter_map(read)
        {
            count += 1;
            total += value;
            peak = peak.max(value);
        }
        (count > 0).then(|| [total / count as f32, peak])
    }

    fn peak(&self, read: impl Fn(&Sample) -> Option<f32>) -> f32 {
        self.samples.iter().filter_map(read).fold(0., f32::max)
    }

    fn percent_ceiling(&self, for_player: bool, read: impl Fn(&Sample) -> Option<f32>) -> f32 {
        if for_player {
            let peak = self.peak(read);
            [2., 5., 10., 25., 50., 100.]
                .into_iter()
                .find(|&tick| tick >= peak * 1.08)
                .unwrap_or(100.)
        } else {
            100.
        }
    }

    fn row(
        &self,
        ui: &mut Ui,
        metric: Metric,
        read: impl Fn(&Sample) -> Option<f32>,
        details: impl FnOnce(&mut Ui),
    ) -> Rect {
        let width = ui.available_width();
        let stacked = width < 640.;
        let stats = self.statistics(&read);
        let chart = ui
            .horizontal_top(|ui| {
                let label_width = (width * 0.14).clamp(126., 158.);
                ui.allocate_ui_with_layout(
                    vec2(label_width, self.height),
                    Layout::top_down(Align::Min),
                    |ui| {
                        ui.set_width(label_width);
                        ui.spacing_mut().item_spacing.y = 3.;
                        ui.add_space(((self.height - 86.) * 0.5).max(0.));
                        ui.label(RichText::new(metric.title).size(15.).strong());
                        ui.horizontal(|ui| {
                            let number = metric
                                .value
                                .map_or_else(|| "—".to_owned(), |value| metric.unit.number(value));
                            ui.label(RichText::new(number).size(27.).strong());
                            if metric.value.is_some() {
                                ui.label(RichText::new(metric.unit.text()).size(13.).weak());
                            }
                        });
                        details(ui);
                    },
                );
                let stats_width = (width * 0.15).clamp(142., 176.);
                let chart_width = if stacked {
                    ui.available_width()
                } else {
                    ui.available_width() - stats_width - ui.spacing().item_spacing.x
                };
                let chart = self.plot(ui, &metric, read, chart_width);
                if !stacked {
                    let (bounds, _) =
                        ui.allocate_exact_size(vec2(stats_width, self.height), Sense::hover());
                    if let Some(values) = stats {
                        let p = ui.painter();
                        let cy = bounds.center().y;
                        let muted = ui.visuals().weak_text_color();
                        p.vline(
                            bounds.left(),
                            cy - 34. ..=cy + 34.,
                            Stroke::new(1_f32, muted.gamma_multiply(0.19)),
                        );
                        for (label, value, y) in
                            [("平均", values[0], cy - 16.), ("峰值", values[1], cy + 16.)]
                        {
                            p.text(
                                pos2(bounds.left() + 14., y),
                                Align2::LEFT_CENTER,
                                label,
                                FontId::proportional(13.),
                                muted,
                            );
                            p.text(
                                pos2(bounds.right(), y),
                                Align2::RIGHT_CENTER,
                                format!("{} {}", metric.unit.number(value), metric.unit.text()),
                                FontId::proportional(13.),
                                ui.visuals().text_color(),
                            );
                        }
                    }
                }
                chart
            })
            .inner;
        if stacked && let Some(values) = stats {
            ui.horizontal_wrapped(|ui| {
                for (label, value) in [("平均", values[0]), ("峰值", values[1])] {
                    ui.weak(label);
                    ui.label(format!(
                        "{} {}",
                        metric.unit.number(value),
                        metric.unit.text()
                    ));
                }
            });
        }
        chart
    }

    fn separator(&self, ui: &mut Ui) {
        ui.add_space(8.);
        ui.separator();
        ui.add_space(8.);
    }

    fn plot(
        &self,
        ui: &mut Ui,
        metric: &Metric,
        read: impl Fn(&Sample) -> Option<f32>,
        width: f32,
    ) -> Rect {
        let (bounds, response) = ui.allocate_exact_size(vec2(width, self.height), Sense::hover());
        let rect = Rect::from_min_max(bounds.min + vec2(0., 7.), bounds.max - vec2(76., 7.));
        if !ui.is_rect_visible(bounds.expand(2.)) {
            return rect;
        }
        let painter = ui.painter();
        let ink = ui.visuals().weak_text_color();
        let top = metric.color.gamma_multiply(0.18);
        let bottom = metric.color.gamma_multiply(0.015);
        let grid = Stroke::new(1_f32, top);
        for index in 0..=2 {
            let y = egui::lerp(rect.y_range(), index as f32 / 2.);
            painter.hline(rect.x_range(), y, grid);
        }
        for (y, value) in [
            (rect.top(), metric.unit.tick(metric.ceiling)),
            (rect.bottom(), "0".to_owned()),
        ] {
            painter.text(
                pos2(rect.right() + 8., y),
                Align2::LEFT_CENTER,
                value,
                FontId::proportional(11.5),
                ink,
            );
        }

        let painter = painter.with_clip_rect(painter.clip_rect().intersect(rect.expand(2.)));
        let stroke = Stroke::new(1.7_f32, metric.color);
        let draw = |points: &mut Vec<Pos2>| {
            if points.len() > 1 {
                let mut fill = egui::Mesh::default();
                fill.vertices.reserve(2 * points.len());
                fill.indices.reserve(6 * (points.len() - 1));
                for &point in points.iter() {
                    let i = fill.vertices.len() as u32;
                    fill.colored_vertex(point, top);
                    fill.colored_vertex(pos2(point.x, rect.bottom()), bottom);
                    if i > 0 {
                        fill.add_triangle(i - 2, i - 1, i);
                        fill.add_triangle(i - 1, i, i + 1);
                    }
                }
                painter.add(fill);
                painter.add(Shape::line(std::mem::take(points), stroke));
            } else if let Some(point) = points.pop() {
                painter.circle_filled(point, 2., metric.color);
            }
        };
        let hover = response.hover_pos().filter(|&point| rect.contains(point));
        let mut closest = None;
        let mut points = Vec::new();
        let mut previous: Option<&Sample> = None;
        let mut endpoint = None;
        for sample in self.samples {
            let age = self.end.saturating_duration_since(sample.at);
            let Some(value) = read(sample).filter(|_| age <= HISTORY) else {
                draw(&mut points);
                previous = None;
                continue;
            };
            if previous.is_some_and(|prev| !self.continuous(prev, sample)) {
                draw(&mut points);
            }
            let x = rect.right() - rect.width() * (age.as_secs_f32() / HISTORY.as_secs_f32());
            let y = rect.bottom() - rect.height() * (value / metric.ceiling).clamp(0., 1.);
            let point = pos2(x, y);
            if let Some(cursor) = hover {
                let distance = (cursor.x - x).abs();
                if distance < rect.width() / 45.
                    && closest.is_none_or(|(best, _, _, _)| distance < best)
                {
                    closest = Some((distance, point, age, value));
                }
            }
            points.push(point);
            previous = Some(sample);
            endpoint = Some(point);
        }
        draw(&mut points);
        if let Some(point) = endpoint.filter(|_| metric.value.is_some()) {
            painter.circle_filled(point, 2.2, metric.color);
        }
        if let Some((_, point, age, value)) = closest {
            painter.vline(
                point.x,
                rect.y_range(),
                Stroke::new(1_f32, ink.gamma_multiply(0.58)),
            );
            painter.circle_filled(point, 3.4, metric.color);
            response.on_hover_text(format!(
                "{}  {} {}\n{} 秒前",
                metric.title,
                metric.unit.number(value),
                metric.unit.text(),
                age.as_secs_f32().round() as u32
            ));
        }
        rect
    }

    fn continuous(&self, previous: &Sample, next: &Sample) -> bool {
        next.at.saturating_duration_since(previous.at) <= MAX_STEP
            && (self.scope == Scope::System || previous.processes == next.processes)
    }

    fn time_axis(&self, ui: &mut Ui, chart: Rect) {
        let (rect, _) = ui.allocate_exact_size(vec2(ui.available_width(), 22.), Sense::hover());
        let y = rect.top() + 3.;
        for (x, align, label) in [
            (chart.left(), Align2::LEFT_TOP, "60 秒前"),
            (chart.center().x, Align2::CENTER_TOP, "30 秒前"),
            (chart.right(), Align2::RIGHT_TOP, "现在"),
        ] {
            ui.painter().text(
                pos2(x, y),
                align,
                label,
                FontId::proportional(12.),
                ui.visuals().weak_text_color(),
            );
        }
    }
}
