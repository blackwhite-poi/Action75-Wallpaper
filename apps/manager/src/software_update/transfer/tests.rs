use super::*;
use std::{cell::Cell, fs, rc::Rc};

fn release(data: &[u8]) -> Release {
    let (gitee, github) = super::super::manual_links(Some("0.5.2"));
    Release {
        version: "0.5.2".into(),
        name: "Action75-Wallpaper-Setup-0.5.2-x64.exe".into(),
        url: github,
        mirror_url: Some(gitee),
        size: data.len() as u64,
        digest: Sha256::digest(data).into(),
    }
}

#[test]
fn both_metadata_routes_prefer_gitee_but_never_invent_a_mirror() {
    let mut r = release(b"abc");
    let [a, b] = sources(&r);
    assert_eq!((label(a), label(b)), ("Gitee", "GitHub"));
    std::mem::swap(&mut r.url, r.mirror_url.as_mut().unwrap());
    let [a, b] = sources(&r);
    assert_eq!((label(a), label(b)), ("Gitee", "GitHub"));
    r.url = "https://github.com/private/build".into();
    r.mirror_url = None;
    assert_eq!(sources(&r), [r.url.as_str(); 2]);
}

#[test]
fn only_exact_206_can_be_appended_and_200_means_restart() {
    assert_eq!(
        validate_range(206, Some("bytes 2-4/5"), Some(3), 2, 5),
        Ok(2)
    );
    assert_eq!(validate_range(200, None, Some(5), 2, 5), Ok(0));
    assert_eq!(validate_range(200, None, None, 2, 5), Ok(0));
    for range in [
        None,
        Some("bytes 1-4/5"),
        Some("bytes 2-3/5"),
        Some("bytes 2-4/7"),
        Some("bytes 2-4/*"),
    ] {
        assert!(validate_range(206, range, None, 2, 5).is_err());
    }
    assert!(validate_range(206, Some("bytes 2-4/5"), Some(5), 2, 5).is_err());
    assert!(validate_range(206, Some("bytes 0-4/5"), Some(5), 0, 5).is_err());
    assert!(validate_range(200, None, Some(3), 2, 5).is_err());
    assert!(validate_range(200, Some("bytes 2-4/5"), None, 2, 5).is_err());
}

fn body(start: u64, data: &[u8]) -> Stream {
    Stream {
        start,
        data: Box::new(Cursor::new(data.to_vec())),
    }
}

#[test]
fn switches_on_interruption_reusing_only_confirmed_ranges() {
    for supports_range in [true, false] {
        let dir = tempfile::tempdir().unwrap();
        let mut notices = Vec::new();
        let mut attempts = Vec::new();
        let path = transfer(
            &release(b"abcdef"),
            dir.path(),
            |p| notices.push(p),
            Instant::now,
            |url, offset| {
                attempts.push((label(url), offset));
                Ok(match label(url) {
                    "Gitee" => body(0, b"abc"),
                    _ if supports_range => body(3, b"def"),
                    _ => body(0, b"abcdef"),
                })
            },
        )
        .unwrap();
        assert_eq!(attempts, [("Gitee", 0), ("GitHub", 3)]);
        assert_eq!(fs::read(path).unwrap(), b"abcdef");
        assert_eq!(notices.last().unwrap().downloaded, 6);
        assert_eq!(notices.iter().filter(|p| p.downloaded == 6).count(), 1);
        assert_eq!(
            notices
                .iter()
                .any(|p| p.source == "GitHub" && p.downloaded == 0),
            !supports_range
        );
    }
}

#[test]
fn stalled_http_response_resumes_or_restarts_after_416() {
    use std::{
        io::{BufRead, BufReader},
        net::TcpListener,
        thread,
    };
    // Only this test uses HTTP. Production clients require HTTPS and official paths.
    let client = reqwest::blocking::Client::builder()
        .redirect(reqwest::redirect::Policy::none())
        .no_proxy()
        .timeout(Duration::from_millis(500))
        .build()
        .unwrap();
    for ranged in [true, false] {
        let server = TcpListener::bind("127.0.0.1:0").unwrap();
        let local = format!("http://{}", server.local_addr().unwrap());
        let response = thread::spawn(move || {
            let respond = |path: &str, range: bool, body: &str| {
                let (mut socket, _) = server.accept().unwrap();
                socket
                    .set_read_timeout(Some(Duration::from_secs(3)))
                    .unwrap();
                let lines = BufReader::new(&socket)
                    .lines()
                    .map(Result::unwrap)
                    .take_while(|l| !l.is_empty())
                    .collect::<Vec<_>>();
                assert_eq!(lines[0], format!("GET /{path} HTTP/1.1"));
                assert_eq!(
                    lines
                        .iter()
                        .any(|l| l.eq_ignore_ascii_case("range: bytes=3-")),
                    range
                );
                socket.write_all(body.as_bytes()).unwrap();
                socket
            };
            let _stalled = respond(
                "Gitee",
                false,
                "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nabc",
            );
            if ranged {
                respond(
                    "GitHub",
                    true,
                    "HTTP/1.1 206 Partial Content\r\nContent-Length: 3\r\nContent-Range: bytes 3-5/6\r\n\r\ndef",
                );
            } else {
                respond(
                    "GitHub",
                    true,
                    "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                );
                respond(
                    "GitHub",
                    false,
                    "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nabcdef",
                );
            }
        });
        let dir = tempfile::tempdir().unwrap();
        let path = transfer(
            &release(b"abcdef"),
            dir.path(),
            |_| {},
            Instant::now,
            |url, offset| open_stream(&client, &format!("{local}/{}", label(url)), offset, 6),
        )
        .unwrap();
        response.join().unwrap();
        assert_eq!(fs::read(path).unwrap(), b"abcdef");
    }
}

#[test]
fn corrupted_prefix_never_authorizes_a_mixed_installer() {
    let dir = tempfile::tempdir().unwrap();
    let mut offsets = Vec::new();
    let path = transfer(
        &release(b"abcdef"),
        dir.path(),
        |_| {},
        Instant::now,
        |_, offset| {
            offsets.push(offset);
            Ok(match offsets.len() {
                1 => body(0, b"abcX"),
                2 => body(4, b"ef"),
                _ => body(0, b"abcdef"),
            })
        },
    )
    .unwrap();
    assert_eq!(offsets, [0, 4, 0]);
    assert_eq!(fs::read(path).unwrap(), b"abcdef");
}

#[test]
fn a_corrupt_interrupted_mirror_cannot_poison_the_healthy_source() {
    let dir = tempfile::tempdir().unwrap();
    let mut requests = Vec::new();
    let path = transfer(
        &release(b"abcdef"),
        dir.path(),
        |_| {},
        Instant::now,
        |url, offset| {
            requests.push((label(url), offset));
            if label(url) == "Gitee" {
                return Ok(body(0, b"bad"));
            }
            Ok(body(offset, &b"abcdef"[offset as usize..]))
        },
    )
    .unwrap();
    assert_eq!(requests, [("Gitee", 0), ("GitHub", 3), ("GitHub", 0)]);
    assert_eq!(fs::read(path).unwrap(), b"abcdef");
}

#[test]
fn bad_installers_leave_no_file_or_success_notice() {
    let dir = tempfile::tempdir().unwrap();
    for data in [b"abcX".as_slice(), b"xyz"] {
        let mut attempts = 0;
        let error = transfer(
            &release(b"abc"),
            dir.path(),
            |p| assert!(p.downloaded < p.total),
            Instant::now,
            |_, _| {
                attempts += 1;
                Ok(body(0, data))
            },
        )
        .unwrap_err();
        assert!(error.contains(INSTALLER_VERIFICATION_FAILED));
        assert_eq!(attempts, 3);
        assert_eq!(fs::read_dir(dir.path()).unwrap().count(), 0);
    }
}

struct FakeNetwork {
    clock: Rc<Cell<Instant>>,
    bytes_per_second: usize,
    left: usize,
}
impl Read for FakeNetwork {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        let n = buf.len().min(self.left).min(self.bytes_per_second);
        self.left -= n;
        buf[..n].fill(42);
        self.clock.set(
            self.clock.get() + Duration::from_secs_f64(n as f64 / self.bytes_per_second as f64),
        );
        Ok(n)
    }
}

#[test]
fn a_trickle_cannot_hold_the_updater_forever_when_both_sources_stall() {
    let clock = Rc::new(Cell::new(Instant::now()));
    let dir = tempfile::tempdir().unwrap();
    let start = clock.get();
    let size = 64 * 1024;
    let error = transfer(
        &release(&vec![42; size]),
        dir.path(),
        |_| {},
        || clock.get(),
        |_, offset| {
            Ok(Stream {
                start: offset,
                data: Box::new(FakeNetwork {
                    clock: clock.clone(),
                    bytes_per_second: 1,
                    left: size - offset as usize,
                }),
            })
        },
    )
    .unwrap_err();
    assert!(error.contains("长时间没有有效进度"));
    assert!(clock.get() - start < Duration::from_secs(60));
    assert_eq!(fs::read_dir(dir.path()).unwrap().count(), 0);
}

#[test]
fn slow_bytes_trigger_comparison_without_discarding_the_faster_route() {
    const MIB: usize = 1024 * 1024;
    for (speed, other, expected) in [
        (46 * 1024, 2 * MIB, "GitHub"),
        (46 * 1024, 10 * 1024, "Gitee"),
        (46 * 1024, 46 * 1024, "Gitee"),
        (46 * 1024, 0, "Gitee"),
        (MIB, 2 * MIB, "Gitee"),
    ] {
        let clock = Rc::new(Cell::new(Instant::now()));
        let dir = tempfile::tempdir().unwrap();
        let mut notices = Vec::new();
        let size = 3 * MIB;
        let mut requests = Vec::new();
        let r = release(&vec![42; size]);
        let path = transfer(
            &r,
            dir.path(),
            |p| notices.push(p),
            || clock.get(),
            |url, offset| {
                requests.push((label(url), offset));
                let bytes_per_second = if label(url) == "Gitee" { speed } else { other };
                if bytes_per_second == 0 {
                    return Err("timeout".into());
                }
                Ok(Stream {
                    start: offset,
                    data: Box::new(FakeNetwork {
                        clock: clock.clone(),
                        bytes_per_second,
                        left: size - offset as usize,
                    }),
                })
            },
        )
        .unwrap();
        assert_eq!(fs::metadata(path).unwrap().len(), size as u64);
        assert_eq!(requests[0], ("Gitee", 0));
        assert_eq!(notices.last().unwrap().source, expected);
        if speed == MIB {
            assert_eq!(requests.len(), 1);
        } else {
            assert_eq!(requests, [("Gitee", 0), ("GitHub", 6 * speed as u64)]);
            assert_eq!(notices.iter().filter(|p| p.probing).count(), 1);
            assert!(notices.iter().any(|p| p.bytes_per_second == speed as u64));
        }
    }
}

#[test]
#[ignore = "uses the official network feed and downloads a complete installer without executing it"]
fn public_gitee_check_and_verified_download() {
    let client = client(READ_TIMEOUT).unwrap();
    let release = super::super::check_gitee(&client, "0.0.0")
        .unwrap()
        .unwrap();
    let started = Instant::now();
    let mut last = None;
    let path = download(&release, |p| {
        if last != Some(p.source) {
            eprintln!("source={}, offset={}", p.source, p.downloaded);
        }
        last = Some(p.source);
    })
    .unwrap();
    let result = super::super::lock_verified(&path, &release).map(drop);
    fs::remove_file(path).unwrap();
    result.unwrap();
    eprintln!(
        "Verified {} ({} bytes) in {:?}",
        release.version,
        release.size,
        started.elapsed()
    );
}
