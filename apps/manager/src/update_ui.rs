use action75_manager::{
    software_update::{self, Release},
    update_install,
};
use eframe::egui;
use std::{
    path::{Path, PathBuf},
    sync::mpsc::{self, Receiver},
    time::{Duration, Instant},
};

enum Notice {
    Checked(Result<Option<Release>, String>),
    Downloaded(Result<PathBuf, String>),
    Started(Result<(), String>),
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_resumed_check_failure_keeps_the_requested_version_for_manual_download() {
        let root = tempfile::tempdir().unwrap();
        let mut updates = Updates {
            installed: true,
            checked: Some(Instant::now()),
            ..Default::default()
        };
        updates.resume("0.4.4".into());
        let (send, receive) = mpsc::channel();
        send.send(Notice::Checked(Err("无法连接更新源".into())))
            .unwrap();
        updates.job = Some(receive);
        assert!(!updates.poll(root.path(), &egui::Context::default(), true));
        assert_eq!(updates.failure.as_deref(), Some("无法连接更新源"));
        assert_eq!(updates.expected_version.as_deref(), Some("0.4.4"));
        assert!(!updates.resume_requested);
    }
}

#[derive(Default)]
pub struct Updates {
    installed: bool,
    blocked: Option<String>,
    administrator: bool,
    preserved_wallpapers: String,
    checked: Option<Instant>,
    release: Option<Release>,
    job: Option<Receiver<Notice>>,
    installer: Option<PathBuf>,
    handing_off: bool,
    finished: bool,
    text: String,
    resume_requested: bool,
    manual_check: bool,
    failure: Option<String>,
    expected_version: Option<String>,
}

impl Updates {
    pub fn enable(&mut self, root: &Path, administrator: bool) {
        self.installed = update_install::installed(root);
        self.administrator = administrator;
        if self.installed {
            self.blocked = update_install::check_download_permission().err();
            let path = root.join("data/preserved-wallpapers.txt");
            if let Ok(packs) = std::fs::read_to_string(&path) {
                self.preserved_wallpapers = packs;
                let _ = std::fs::remove_file(path);
            }
        }
    }

    fn run(&mut self, ctx: &egui::Context, task: impl FnOnce() -> Notice + Send + 'static) {
        let (tx, rx) = mpsc::channel();
        let ctx = ctx.clone();
        self.job = Some(rx);
        std::thread::spawn(move || {
            let _ = tx.send(task());
            ctx.request_repaint();
        });
    }

    fn check(&mut self, ctx: &egui::Context) {
        self.checked = Some(Instant::now());
        self.release = None;
        self.text = "正在检查更新…".into();
        self.run(ctx, || Notice::Checked(software_update::check()));
    }

    pub fn resume(&mut self, version: String) {
        self.expected_version = Some(version);
        if self.installed && !self.administrator && self.blocked.is_none() {
            self.resume_requested = true;
        } else {
            self.fail("当前无法自动安装，请下载安装包后覆盖安装。".into());
        }
    }

    pub fn fail(&mut self, error: String) {
        self.resume_requested = false;
        self.text = error.clone();
        self.failure = Some(error);
    }

    pub fn permission_failure(&mut self, error: String, version: String) {
        self.expected_version = Some(version);
        self.fail(error);
    }

    fn download(&mut self, ctx: &egui::Context, release: Release) {
        self.resume_requested = false;
        self.text = "正在下载更新…".into();
        self.run(ctx, move || {
            Notice::Downloaded(software_update::download(&release))
        });
    }

    pub fn poll(&mut self, root: &Path, ctx: &egui::Context, can_install: bool) -> bool {
        if self.finished {
            return true;
        }
        if !self.installed {
            return false;
        }
        if let Some(rx) = &self.job {
            let notice = match rx.try_recv() {
                Ok(result) => result,
                Err(mpsc::TryRecvError::Empty) => return false,
                Err(mpsc::TryRecvError::Disconnected) => {
                    self.handing_off = false;
                    self.fail("更新任务未完成，请重试".into());
                    self.job = None;
                    return false;
                }
            };
            self.job = None;
            match notice {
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
                    if self.release.is_none() {
                        self.resume_requested = false;
                    }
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
                Notice::Started(Ok(())) => {
                    self.finished = true;
                    return true;
                }
                Notice::Checked(Err(e)) => {
                    action75_manager::storage::log(root, "WARN", &format!("软件更新：{e}"));
                    if self.manual_check || self.resume_requested {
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
                    self.fail(message);
                    self.handing_off = false;
                }
            }
        }
        if self.handing_off {
            return false;
        }
        if self.resume_requested
            && let Some(release) = self.release.clone()
        {
            if can_install {
                self.download(ctx, release);
            }
            return false;
        }
        if can_install
            && self.blocked.is_none()
            && let Some(release) = self.release.clone()
            && let Some(path) = self.installer.take()
        {
            let root = root.to_owned();
            self.text = "正在安装…".into();
            self.handing_off = true;
            self.run(ctx, move || {
                let started = software_update::lock_verified(&path, &release)
                    .and_then(|_locked_file| update_install::start(&root, &path));
                if started.is_err() {
                    let _ = std::fs::remove_file(path);
                }
                Notice::Started(started)
            });
        } else if self.installer.is_none()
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

    /// Returns the selected release when the operation requires ordinary privileges.
    pub fn row(&mut self, ui: &mut egui::Ui, can_install: bool) -> Option<String> {
        if !self.installed {
            ui.weak("此副本无法应用内更新。请安装正式版后再试。");
            return None;
        }
        let mut requires_ordinary = None;
        let busy = self.job.is_some() || self.handing_off || self.installer.is_some();
        if let Some(release) = self.release.clone() {
            ui.label(format!("发现新版本 {}", release.version));
            if ui
                .add_enabled(!busy && can_install, egui::Button::new("立即更新"))
                .clicked()
            {
                if self.administrator {
                    requires_ordinary = Some(release.version);
                } else if let Some(error) = self.blocked.clone() {
                    self.fail(error);
                } else {
                    self.download(ui.ctx(), release);
                }
            }
            if let Some(reason) = &self.blocked
                && !self.administrator
            {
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
        requires_ordinary
    }

    pub fn show_failure(&mut self, ctx: &egui::Context) {
        let Some(reason) = &self.failure else {
            return;
        };
        let version = self
            .release
            .as_ref()
            .map(|release| release.version.as_str())
            .or(self.expected_version.as_deref());
        let (gitee, github) = software_update::manual_links(version);
        let modal = egui::Modal::new("update-manual-download".into())
            .frame(egui::Frame::popup(&ctx.style()).inner_margin(20))
            .show(ctx, |ui| {
                ui.set_width(424.);
                ui.label(
                    egui::RichText::new("无法自动更新").font(crate::ui_style::display_font(22.)),
                );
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
            egui::Modal::new("update_handoff".into()).show(ctx, |ui| {
                ui.label("正在安装…");
            });
        }
    }
}
