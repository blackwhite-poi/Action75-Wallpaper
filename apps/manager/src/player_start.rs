use serde_json::{Value, json};
#[cfg(windows)]
use std::os::windows::process::CommandExt;
use std::{
    path::Path,
    process::{Child, Command, Stdio},
    thread,
    time::{Duration, Instant},
};

const START_TIMEOUT: Duration = Duration::from_secs(6);
const OFFLINE: &str = "播放器未启动";

pub(crate) fn start(root: &Path) -> Result<(), String> {
    let root = std::path::absolute(root).map_err(|error| error.to_string())?;
    start_with(
        |timeout| {
            crate::player_control::command_timeout(&root, json!({"action":"status"}), timeout)
        },
        || {
            let mut command = Command::new(crate::player(&root));
            command
                .arg("--root")
                .arg(&root)
                .current_dir(&root)
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null());
            #[cfg(windows)]
            command.creation_flags(0x08000000);
            command
                .spawn()
                .map_err(|error| format!("无法启动播放器：{error}"))
        },
        START_TIMEOUT,
    )
}

// Only an explicit offline response permits launch or another probe.
fn ready_pid(response: Result<Value, String>) -> Result<Option<u32>, String> {
    let status = match response {
        Ok(status) => status,
        Err(error) if error == OFFLINE => return Ok(None),
        Err(error) => return Err(error),
    };
    let pid = status["playerPid"]
        .as_u64()
        .and_then(|pid| u32::try_from(pid).ok());
    if status["running"] != true || pid.is_none_or(|pid| pid == 0) {
        return Err("播放器未提供有效的就绪状态".into());
    }
    Ok(pid)
}

fn start_with(
    mut status: impl FnMut(Duration) -> Result<Value, String>,
    spawn: impl FnOnce() -> Result<Child, String>,
    timeout: Duration,
) -> Result<(), String> {
    if ready_pid(status(timeout))?.is_some() {
        return Ok(());
    }
    let mut child = spawn()?;
    ChildProbe::Start(&mut status).confirm(&mut child, timeout)
}

pub(crate) enum ChildProbe<'a> {
    Start(&'a mut dyn FnMut(Duration) -> Result<Value, String>),
    Restore(&'a mut dyn FnMut(Duration) -> Result<Option<u32>, String>),
}

impl ChildProbe<'_> {
    // Only a timely answer for this live child releases the cleanup guard.
    pub(crate) fn confirm(mut self, child: &mut Child, timeout: Duration) -> Result<(), String> {
        let mut pending = PendingStart {
            child,
            ready: false,
        };
        let deadline = Instant::now() + timeout;
        let (expired, replaced) = match self {
            Self::Start(_) => (
                "播放器没有就绪，请检查副屏和运行目录",
                "启动期间播放器实例已变化，请重新连接",
            ),
            Self::Restore(_) => ("恢复播放器超时", "恢复期间播放器实例已发生变化"),
        };
        loop {
            if let Some(exit) = pending.child.try_wait().map_err(|e| e.to_string())? {
                return Err(match self {
                    Self::Start(_) => format!("播放器在就绪前退出（{exit}）"),
                    Self::Restore(_) => format!("恢复播放器失败（{exit}）"),
                });
            }
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() {
                return Err(expired.into());
            }
            // Startup bounds the whole reply. Restore preserves probe errors
            // (including playback validation failures) even if they arrive late.
            let pid = match &mut self {
                Self::Start(status) => {
                    let response = status(remaining);
                    if Instant::now() >= deadline {
                        return Err(expired.into());
                    }
                    ready_pid(response)?
                }
                Self::Restore(status) => {
                    let observed = status(remaining)?;
                    if Instant::now() >= deadline {
                        return Err(expired.into());
                    }
                    observed
                }
            };
            if let Some(pid) = pid {
                if pid != pending.child.id() {
                    return Err(replaced.into());
                }
                if let Some(exit) = pending.child.try_wait().map_err(|e| e.to_string())? {
                    return Err(match self {
                        Self::Start(_) => "播放器在就绪前退出".into(),
                        Self::Restore(_) => format!("恢复播放器失败（{exit}）"),
                    });
                }
                pending.ready = true;
                return Ok(());
            }
            thread::sleep(
                deadline
                    .saturating_duration_since(Instant::now())
                    .min(Duration::from_millis(100)),
            );
        }
    }
}

struct PendingStart<'a> {
    child: &'a mut Child,
    ready: bool,
}

impl Drop for PendingStart<'_> {
    fn drop(&mut self) {
        if !self.ready
            && self.child.try_wait().ok().flatten().is_none()
            && self.child.kill().is_ok()
        {
            let _ = self.child.wait();
        }
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    pub(crate) struct Fixture(pub(crate) Child);
    impl Fixture {
        pub(crate) fn start() -> Self {
            let mut command = Command::new(std::env::current_exe().unwrap());
            command
                .args(["--ignored", "--nocapture", "player_start_child_fixture"])
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null());
            #[cfg(windows)]
            command.creation_flags(0x08000000);
            Self(command.spawn().unwrap())
        }
    }
    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = self.0.kill();
            let _ = self.0.wait();
        }
    }

    #[test]
    #[ignore = "owned child fixture; never starts a player or opens a window"]
    fn player_start_child_fixture() {
        thread::sleep(Duration::from_secs(30));
    }

    #[test]
    fn ambiguous_connection_failures_never_spawn_another_player() {
        for error in [
            "读取超时",
            "播放器运行目录与当前项目不一致",
            "播放器权限不匹配（5）",
            "无效协议",
        ] {
            assert_eq!(
                start_with(
                    |_| Err(error.into()),
                    || panic!("must not spawn"),
                    START_TIMEOUT
                ),
                Err(error.into())
            );
        }
        for invalid in [
            json!({"running":false,"playerPid":42}),
            json!({"running":true,"playerPid":0}),
            json!({"running":true,"playerPid":4294967296_u64}),
            json!({"running":true}),
        ] {
            let result = start_with(
                |_| Ok(invalid.clone()),
                || panic!("must not spawn"),
                START_TIMEOUT,
            );
            assert_eq!(result.unwrap_err(), "播放器未提供有效的就绪状态");
        }
        assert!(
            start_with(
                |_| Ok(json!({"running":true,"playerPid":42})),
                || panic!("must not spawn"),
                START_TIMEOUT
            )
            .is_ok()
        );
    }

    #[test]
    fn only_confirmed_absence_attempts_launch_and_reports_spawn_failure() {
        assert_eq!(
            start_with(
                |_| Err(OFFLINE.into()),
                || Err("无法启动播放器：missing fixture".into()),
                START_TIMEOUT
            ),
            Err("无法启动播放器：missing fixture".into())
        );
    }

    #[test]
    fn failed_or_replaced_start_reaps_only_its_owned_child() {
        for replaced in [false, true] {
            let mut child = Fixture::start();
            let mut unrelated = Fixture::start();
            let other = unrelated.0.id();
            let result = ChildProbe::Start(&mut |_| {
                if replaced {
                    Ok(json!({"running":true,"playerPid":other}))
                } else {
                    Err("读取超时".into())
                }
            })
            .confirm(&mut child.0, Duration::from_secs(1));
            let expected = if replaced {
                "启动期间播放器实例已变化，请重新连接"
            } else {
                "读取超时"
            };
            assert_eq!(result.unwrap_err(), expected);
            assert!(child.0.try_wait().unwrap().is_some());
            assert!(unrelated.0.try_wait().unwrap().is_none());
        }
    }

    #[test]
    fn startup_deadline_bounds_the_probe_and_rejects_late_success() {
        let mut child = Fixture::start();
        let pid = child.0.id();
        let start = Instant::now();
        let mut calls = 0;
        let result = ChildProbe::Start(&mut |remaining| {
            calls += 1;
            assert!(remaining <= Duration::from_millis(15));
            thread::sleep(remaining + Duration::from_millis(5));
            Ok(json!({"running":true,"playerPid":pid}))
        })
        .confirm(&mut child.0, Duration::from_millis(15));
        assert_eq!(result.unwrap_err(), "播放器没有就绪，请检查副屏和运行目录");
        assert_eq!(calls, 1);
        assert!(start.elapsed() < Duration::from_secs(1));
        assert!(child.0.try_wait().unwrap().is_some());
    }

    #[test]
    fn startup_deadline_takes_priority_over_a_late_probe_error() {
        let mut child = Fixture::start();
        let result = ChildProbe::Start(&mut |remaining| {
            thread::sleep(remaining + Duration::from_millis(5));
            Err("读取超时".into())
        })
        .confirm(&mut child.0, Duration::from_millis(30));
        assert_eq!(result.unwrap_err(), "播放器没有就绪，请检查副屏和运行目录");
        assert!(child.0.try_wait().unwrap().is_some());
    }

    #[test]
    fn exact_ready_child_remains_running() {
        let mut child = Fixture::start();
        let pid = child.0.id();
        let mut responses = [
            Err(OFFLINE.into()),
            Ok(json!({"running":true,"playerPid":pid})),
        ]
        .into_iter();
        ChildProbe::Start(&mut |_| responses.next().unwrap())
            .confirm(&mut child.0, Duration::from_secs(1))
            .unwrap();
        assert_eq!(responses.len(), 0);
        assert!(child.0.try_wait().unwrap().is_none());
    }
}
