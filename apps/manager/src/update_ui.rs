use action75_manager::{
    software_update::{self, DownloadProgress, Release},
    update_install,
};
use eframe::egui;
use std::{
    path::{Path, PathBuf},
    sync::mpsc::{self, Receiver},
    time::{Duration, Instant},
};

mod release_notes;

enum Notice {
    Checked(Result<Option<Release>, String>),
    Progress(DownloadProgress),
    Downloaded(Result<PathBuf, String>),
    InstallerBusy(PathBuf, String),
    Started(Result<(), String>),
}

struct Transfer {
    sample: DownloadProgress,
    received: Instant,
    active_source: &'static str,
    switched: bool,
}

impl Transfer {
    fn status(&self) -> String {
        let p = self.sample;
        if p.probing {
            return format!("正在测试 {} 下载速度…", p.source);
        }
        if p.total > 0 && p.downloaded >= p.total {
            return "校验通过".into();
        }
        if self.received.elapsed() >= Duration::from_secs(3) {
            return "等待数据…".into();
        }
        let speed = p.bytes_per_second;
        if speed == 0 {
            return "正在连接…".into();
        }
        let rate = if speed >= 1024 * 1024 {
            format!("{:.1} MB/s", speed as f64 / (1024. * 1024.))
        } else if speed >= 1024 {
            format!("{:.0} KB/s", speed as f64 / 1024.)
        } else {
            format!("{speed} B/s")
        };
        if p.total == 0 {
            return rate;
        }
        let seconds = (p.total - p.downloaded).div_ceil(speed);
        let eta = match seconds {
            0..60 => format!("{seconds} 秒"),
            60..3600 => format!("{} 分 {} 秒", seconds / 60, seconds % 60),
            _ => format!("{:.1} 小时", seconds as f64 / 3600.),
        };
        format!("{rate}  ·  剩余约 {eta}")
    }

    fn row(&self, ui: &mut egui::Ui, version: &str) {
        let p = self.sample;
        ui.label(format!("下载 {version}"));
        if self.switched {
            ui.label(format!("已切至 {}", self.active_source));
        } else {
            ui.label(self.active_source);
        }
        if p.total > 0 {
            let downloaded = p.downloaded.min(p.total);
            ui.add(
                egui::ProgressBar::new(downloaded as f32 / p.total as f32)
                    .desired_width(128.)
                    .desired_height(5.)
                    .fill(ui.visuals().text_color().gamma_multiply(0.7)),
            )
            .on_hover_text(format!(
                "{:.1} / {:.1} MB",
                p.downloaded as f64 / (1024. * 1024.),
                p.total as f64 / (1024. * 1024.)
            ));
            ui.label(format!("{}%", downloaded.saturating_mul(100) / p.total));
        }
        ui.weak(self.status());
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample(source: &'static str, bytes_per_second: u64) -> DownloadProgress {
        DownloadProgress {
            source,
            probing: false,
            downloaded: 24 * 1024 * 1024,
            total: 52 * 1024 * 1024,
            bytes_per_second,
        }
    }

    #[test]
    fn status_reports_speed_and_time_without_showing_an_old_rate_during_a_stall() {
        let mut progress = Transfer {
            sample: sample("Gitee", 0),
            received: Instant::now(),
            active_source: "Gitee",
            switched: false,
        };
        assert_eq!(progress.status(), "正在连接…");
        progress.sample.bytes_per_second = 46 * 1024;
        assert_eq!(progress.status(), "46 KB/s  ·  剩余约 10 分 24 秒");
        progress.sample.bytes_per_second = 2 * 1024 * 1024;
        assert_eq!(progress.status(), "2.0 MB/s  ·  剩余约 14 秒");
        progress.received -= Duration::from_secs(4);
        assert_eq!(progress.status(), "等待数据…");
        progress.sample.downloaded = progress.sample.total;
        assert_eq!(progress.status(), "校验通过");
    }

    #[test]
    fn source_switch_preserves_running_job_and_terminal_result_clears_progress() {
        let root = tempfile::tempdir().unwrap();
        let ctx = egui::Context::default();
        let (send, receive) = mpsc::channel();
        let mut updates = Updates {
            installed: true,
            checked: Some(Instant::now()),
            job: Some(receive),
            ..Default::default()
        };
        send.send(Notice::Progress(sample("Gitee", 100))).unwrap();
        send.send(Notice::Progress(DownloadProgress {
            probing: true,
            ..sample("GitHub", 0)
        }))
        .unwrap();
        assert!(!updates.poll(root.path(), &ctx, false));
        let transfer = updates.transfer.as_ref().unwrap();
        assert!(!transfer.switched);
        assert_eq!(transfer.active_source, "Gitee");
        assert!(transfer.status().contains("正在测试 GitHub"));
        for (source, speed) in [("GitHub", 0), ("GitHub", 2048)] {
            send.send(Notice::Progress(sample(source, speed))).unwrap();
        }
        assert!(!updates.poll(root.path(), &ctx, false));
        let transfer = updates.transfer.as_ref().unwrap();
        assert!(transfer.switched && updates.job.is_some());
        assert_eq!(transfer.active_source, "GitHub");
        assert_eq!(transfer.sample.bytes_per_second, 2048);
        let path = root.path().join("installer.exe");
        send.send(Notice::Progress(sample("GitHub", 4096))).unwrap();
        send.send(Notice::Downloaded(Ok(path.clone()))).unwrap();
        drop(send);
        assert!(!updates.poll(root.path(), &ctx, false));
        assert!(updates.transfer.is_none() && updates.job.is_none());
        assert_eq!(updates.installer, Some(path));
        assert!(updates.failure.is_none());
    }

    #[test]
    fn worker_disconnect_clears_progress_and_allows_retry() {
        let root = tempfile::tempdir().unwrap();
        let (send, receive) = mpsc::channel();
        let mut updates = Updates {
            installed: true,
            job: Some(receive),
            ..Default::default()
        };
        send.send(Notice::Progress(sample("Gitee", 512))).unwrap();
        drop(send);
        assert!(!updates.poll(root.path(), &egui::Context::default(), false));
        assert!(updates.transfer.is_none() && updates.job.is_none());
        assert!(updates.failure.is_some());
    }

    #[test]
    fn progress_fits_settings_row_and_replaces_download_controls() {
        let ctx = egui::Context::default();
        crate::ui_style::install_fonts(&ctx);
        let mut updates = Updates {
            installed: true,
            expected_version: Some("0.5.3".into()),
            transfer: Some(Transfer {
                sample: sample("GitHub", 46 * 1024),
                received: Instant::now(),
                active_source: "GitHub",
                switched: true,
            }),
            ..Default::default()
        };
        let mut shell = crate::ui_style::Shell::default();
        let frame = ctx.run(egui::RawInput::default(), |ctx| {
            shell.paint(ctx, Default::default(), false, None);
            egui::CentralPanel::default().show(ctx, |ui| {
                ui.set_width(crate::SETTINGS_FORM_WIDTH);
                crate::setting_row(ui, "版本更新", |ui, _| {
                    let right = ui.max_rect().right();
                    updates.row(ui, true);
                    assert!(ui.min_rect().right() <= right + 1.);
                });
            });
        });
        let text: Vec<_> = frame
            .shapes
            .iter()
            .filter_map(|s| match &s.shape {
                egui::Shape::Text(t) => Some(t.galley.text()),
                _ => None,
            })
            .collect();
        for expected in [
            "下载 0.5.3",
            "已切至 GitHub",
            "46%",
            "46 KB/s  ·  剩余约 10 分 24 秒",
        ] {
            assert!(text.contains(&expected), "{text:?}");
        }
        assert!(!text.contains(&"检查更新"));
    }

    #[test]
    fn a_busy_installer_can_be_retried_without_automatic_relaunch_or_redownload() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("example.exe");
        let (tx, rx) = mpsc::channel();
        let mut updates = Updates {
            installed: true,
            handing_off: true,
            job: Some(rx),
            ..Default::default()
        };
        tx.send(Notice::InstallerBusy(path.clone(), software_update::INSTALLER_BUSY.into())).unwrap();
        let ctx = egui::Context::default();
        for _ in 0..2 {
            assert!(!updates.poll(root.path(), &ctx, true));
            assert!(!updates.handing_off && updates.job.is_none() && updates.installer.is_none());
        }
        assert!(updates.retry_saved_installer());
        assert_eq!(updates.installer, Some(path));
        assert!(updates.retry_installer.is_none());
    }

    #[test]
    fn an_installer_without_its_download_release_cannot_start() {
        let root = tempfile::tempdir().unwrap();
        let mut updates = Updates {
            installed: true,
            checked: Some(Instant::now()),
            installer: Some(root.path().join("unbound.exe")),
            ..Default::default()
        };
        assert!(!updates.poll(root.path(), &egui::Context::default(), true));
        assert!(updates.failure.is_some());
        assert!(updates.installer.is_none() && updates.job.is_none());
        assert!(!updates.handing_off);
    }

    #[test]
    fn restored_controller_distinguishes_installation_from_playback_errors() {
        for failed in [false, true] {
            for restore_failed in [false, true] {
                let mut updates = Updates::default();
                updates.report_handoff(failed, restore_failed);
                assert_eq!(updates.failure.is_some(), failed);
                assert_eq!(updates.restore_warning.is_some(), !failed && restore_failed);
            }
        }
    }

    #[test]
    fn a_download_failure_keeps_the_requested_version_for_manual_download() {
        let root = tempfile::tempdir().unwrap();
        let mut updates = Updates {
            installed: true,
            checked: Some(Instant::now()),
            ..Default::default()
        };
        updates.expected_version = Some("0.4.4".into());
        let (send, receive) = mpsc::channel();
        send.send(Notice::Progress(sample("GitHub", 2048))).unwrap();
        send.send(Notice::Downloaded(Err("无法连接更新源".into())))
            .unwrap();
        updates.job = Some(receive);
        assert!(!updates.poll(root.path(), &egui::Context::default(), true));
        assert!(updates.transfer.is_none() && updates.job.is_none());
        assert_eq!(updates.failure.as_deref(), Some("无法连接更新源"));
        assert_eq!(updates.expected_version.as_deref(), Some("0.4.4"));
    }
}

#[derive(Default)]
pub struct Updates {
    root: PathBuf,
    notes: Option<release_notes::Dialog>,
    installed: bool,
    blocked: Option<String>,
    preserved_wallpapers: String,
    checked: Option<Instant>,
    release: Option<Release>,
    job: Option<Receiver<Notice>>,
    transfer: Option<Transfer>,
    // The sole download job owns this exact release snapshot until handoff
    // succeeds, fails, or a fresh check deliberately discards the candidate.
    download_release: Option<Release>,
    installer: Option<PathBuf>,
    retry_installer: Option<PathBuf>,
    restore_warning: Option<&'static str>,
    handing_off: bool,
    finished: bool,
    text: String,
    manual_check: bool,
    failure: Option<String>,
    expected_version: Option<String>,
}

impl Updates {
    pub fn enable(&mut self, root: &Path) {
        self.root = root.to_owned();
        self.installed = update_install::installed(root);
        if self.installed {
            self.blocked = update_install::check_download_permission().err();
            let path = root.join("data/preserved-wallpapers.txt");
            if let Ok(packs) = std::fs::read_to_string(&path) {
                self.preserved_wallpapers = packs;
                let _ = std::fs::remove_file(path);
            }
        }
    }

    pub fn start_notes(&mut self, ctx: &egui::Context, failed: bool) {
        if self.installed {
            self.notes = release_notes::Dialog::start(&self.root, ctx, failed);
        }
    }

    pub fn show_notes(&mut self, ctx: &egui::Context) {
        if self.failure.is_none()
            && self.restore_warning.is_none()
            && !self.handing_off
            && let Some(dialog) = &mut self.notes
            && dialog.show(&self.root, ctx)
        {
            self.notes = None;
        }
    }

    fn run(
        &mut self,
        ctx: &egui::Context,
        task: impl FnOnce(&mpsc::Sender<Notice>, &egui::Context) -> Notice + Send + 'static,
    ) {
        let (tx, rx) = mpsc::channel();
        let ctx = ctx.clone();
        self.transfer = None;
        self.job = Some(rx);
        std::thread::spawn(move || {
            let _ = tx.send(task(&tx, &ctx));
            ctx.request_repaint();
        });
    }

    fn check(&mut self, ctx: &egui::Context) {
        self.checked = Some(Instant::now());
        self.release = None;
        // A fresh catalog lookup may point at an entirely different binary.
        self.retry_installer = None;
        self.download_release = None;
        self.text = "正在检查更新…".into();
        let root = self.root.clone();
        self.run(ctx, move |_, _| {
            Notice::Checked(software_update::check_with_cache(&root))
        });
    }

    pub fn report_handoff(&mut self, install_failed: bool, restore_failed: bool) {
        if install_failed {
            self.fail(if restore_failed {
                "更新安装失败，原来的播放状态也未能恢复。请先检查设备与壁纸。".into()
            } else {
                "更新安装失败，已重新打开控制台。".into()
            });
        } else if restore_failed {
            self.restore_warning = Some("更新已安装，但未能确认原来的播放状态。请检查键盘屏连接和所选壁纸。");
        }
    }

    fn fail(&mut self, error: String) {
        self.text = error.clone();
        self.failure = Some(error);
    }

    fn download(&mut self, ctx: &egui::Context, release: Release) {
        if self.retry_saved_installer() {
            ctx.request_repaint();
            return;
        }
        self.expected_version = Some(release.version.clone());
        self.download_release = Some(release.clone());
        self.text = "正在下载更新…".into();
        let root = self.root.clone();
        self.run(ctx, move |tx, ctx| {
            // Gitee has no GitHub body. Fetch concurrently with the installer,
            // then finish caching before handing off to setup.
            std::thread::scope(|scope| {
                scope.spawn(|| software_update::notes::load(&root, &release.version));
                Notice::Downloaded(software_update::download_with_progress(&release, |sample| {
                    if tx.send(Notice::Progress(sample)).is_ok() {
                        ctx.request_repaint();
                    }
                }))
            })
        });
    }

    fn retry_saved_installer(&mut self) -> bool {
        if let Some(path) = self.retry_installer.take() {
            self.installer = Some(path);
            self.text = "正在重新校验安装包…".into();
            return true;
        }
        false
    }

    pub fn poll(&mut self, root: &Path, ctx: &egui::Context, can_install: bool) -> bool {
        if self.finished {
            return true;
        }
        if !self.installed {
            return false;
        }
        // Minimized windows may have accumulated several samples. Consume all
        // of them before painting so a final result cannot sit behind stale data.
        while let Some(rx) = &self.job {
            let notice = match rx.try_recv() {
                Ok(result) => result,
                Err(mpsc::TryRecvError::Empty) => return false,
                Err(mpsc::TryRecvError::Disconnected) => {
                    self.transfer = None;
                    self.download_release = None;
                    self.handing_off = false;
                    self.fail("更新任务未完成，请重试".into());
                    self.job = None;
                    return false;
                }
            };
            match notice {
                Notice::Progress(sample) => {
                    let previous = self.transfer.as_ref();
                    let changed = !sample.probing
                        && previous.is_some_and(|p| p.active_source != sample.source);
                    if previous.is_none() || changed {
                        action75_manager::storage::log(
                            root,
                            "INFO",
                            &format!(
                                "更新下载源 {}，进度 {}/{} 字节",
                                sample.source, sample.downloaded, sample.total
                            ),
                        );
                    }
                    self.transfer = Some(Transfer {
                        sample,
                        received: Instant::now(),
                        active_source: previous
                            .filter(|_| sample.probing)
                            .map_or(sample.source, |p| p.active_source),
                        switched: changed || previous.is_some_and(|p| p.switched),
                    });
                    continue;
                }
                Notice::Checked(Ok(release)) => {
                    if let Some(found) = &release {
                        action75_manager::storage::log(
                            root,
                            "INFO",
                            &format!("发现新版本 {}", found.version),
                        );
                    }
                    self.release = release;
                    self.manual_check = false;
                    self.text = if self.release.is_some() {
                        String::new()
                    } else {
                        "已是最新版本".into()
                    };
                }
                Notice::Downloaded(Ok(path)) => {
                    self.installer = Some(path);
                    self.text = "下载完成，当前操作结束后将自动安装。".into();
                }
                Notice::InstallerBusy(path, error) => {
                    action75_manager::storage::log(root, "WARN", &format!("软件更新：{error}"));
                    self.handing_off = false;
                    self.retry_installer = Some(path);
                    self.text = "安装包仍被占用，已保留下载。请稍后重试安装。".into();
                }
                Notice::Started(Ok(())) => {
                    self.job = None;
                    self.download_release = None;
                    self.finished = true;
                    return true;
                }
                Notice::Checked(Err(e)) => {
                    action75_manager::storage::log(root, "WARN", &format!("软件更新：{e}"));
                    if self.manual_check {
                        self.fail(e);
                    } else {
                        self.text = e;
                    }
                    self.manual_check = false;
                }
                Notice::Downloaded(Err(e)) | Notice::Started(Err(e)) => {
                    action75_manager::storage::log(root, "WARN", &format!("软件更新：{e}"));
                    let message = if e.contains(software_update::INSTALLER_VERIFICATION_FAILED) {
                        "安装包验证失败，请重新下载。".into()
                    } else {
                        e
                    };
                    self.download_release = None;
                    self.fail(message);
                    self.handing_off = false;
                }
            }
            self.job = None;
            self.transfer = None;
        }
        if self.handing_off {
            return false;
        }
        if can_install
            && self.blocked.is_none()
            && let Some(path) = self.installer.take()
        {
            let Some(release) = self.download_release.clone() else {
                self.fail("安装包缺少下载时的版本信息，请重新下载。".into());
                return false;
            };
            let root = root.to_owned();
            self.text = "正在安装…".into();
            self.handing_off = true;
            self.run(ctx, move |_, _| {
                let started = match software_update::lock_verified(&path, &release) {
                    Ok(verified) => update_install::start(&root, verified),
                    Err(error) if error.starts_with(software_update::INSTALLER_BUSY) => {
                        return Notice::InstallerBusy(path, error);
                    }
                    Err(error) => Err(error),
                };
                if started.is_err() {
                    let _ = std::fs::remove_file(path);
                }
                Notice::Started(started)
            });
        } else if self.installer.is_none() && self.retry_installer.is_none()
            && self
                .checked
                .is_none_or(|t| t.elapsed() >= Duration::from_secs(24 * 3600))
        {
            self.check(ctx);
        }
        false
    }

    pub fn has_update(&self) -> bool {
        self.release.is_some()
    }

    pub fn finished(&self) -> bool {
        self.finished
    }

    pub fn row(&mut self, ui: &mut egui::Ui, can_install: bool) {
        if !self.installed {
            ui.weak("此副本无法应用内更新。请安装正式版后再试。");
            return;
        }
        let busy = self.job.is_some() || self.handing_off || self.installer.is_some();
        if let Some(transfer) = &self.transfer {
            transfer.row(ui, self.expected_version.as_deref().unwrap_or_default());
            return;
        }
        if let Some(release) = self.release.clone() {
            ui.label(format!("发现新版本 {}", release.version));
            let action = if self.retry_installer.is_some() { "重试安装" } else { "立即更新" };
            if ui
                .add_enabled(!busy && can_install, egui::Button::new(action))
                .clicked()
            {
                if let Some(error) = self.blocked.clone() {
                    self.fail(error);
                } else {
                    self.download(ui.ctx(), release);
                }
            }
            if let Some(reason) = &self.blocked {
                ui.weak(reason);
            }
        }
        if ui
            .add_enabled(!busy, egui::Button::new("检查更新"))
            .clicked()
        {
            self.expected_version = None;
            self.manual_check = true;
            self.check(ui.ctx());
        }
        if !self.text.is_empty() {
            ui.weak(&self.text);
        }
        if !self.preserved_wallpapers.is_empty() {
            ui.weak(format!(
                "已保留你导入的同款壁纸：{}",
                self.preserved_wallpapers
            ));
        }
    }

    pub fn show_failure(&mut self, ctx: &egui::Context) {
        if let Some(reason) = self.restore_warning {
            let modal = action75_manager::popup_style::show(ctx, "update-playback-warning".into(), |ui| {
                ui.set_width(380.);
                ui.label(reason);
                ui.button("知道了").clicked()
            });
            if modal.inner || modal.should_close() {
                self.restore_warning = None;
            }
            return;
        }
        let Some(reason) = &self.failure else {
            return;
        };
        let version = self
            .release
            .as_ref()
            .map(|release| release.version.as_str())
            .or(self.expected_version.as_deref());
        let (gitee, github) = software_update::manual_links(version);
        let modal = action75_manager::popup_style::show(ctx, "update-manual-download".into(), |ui| {
                ui.set_width(424.);
                ui.heading("无法自动更新");
                ui.add_space(5.);
                ui.label(egui::RichText::new(reason).weak());
                ui.add_space(8.);
                ui.label("下载后双击覆盖安装，无需先卸载。");
                ui.add_space(12.);
                ui.separator();
                ui.add_space(8.);
                ui.horizontal_wrapped(|ui| {
                    if ui
                        .add(
                            egui::Button::new("从 Gitee 下载")
                                .min_size(egui::vec2(120., 34.))
                                .fill(ui.visuals().selection.bg_fill),
                        )
                        .clicked()
                    {
                        ctx.open_url(egui::OpenUrl::new_tab(gitee));
                    }
                    if ui.button("从 GitHub 下载").clicked() {
                        ctx.open_url(egui::OpenUrl::new_tab(github));
                    }
                    ui.button("关闭").clicked()
                })
                .inner
            });
        if modal.inner || modal.should_close() {
            self.failure = None;
        }
    }

    pub fn protect_handoff(&self, ctx: &egui::Context) {
        if self.handing_off {
            if ctx.input(|i| i.viewport().close_requested()) {
                ctx.send_viewport_cmd(egui::ViewportCommand::CancelClose);
            }
            action75_manager::popup_style::show(ctx, "update_handoff".into(), |ui| {
                ui.label("正在安装…");
            });
        }
    }
}
