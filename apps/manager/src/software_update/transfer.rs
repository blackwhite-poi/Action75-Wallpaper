//! A single download owns its temporary file and pinned release digest. Only
//! in-flight retries may reuse bytes. Never reopen an untrusted partial file.
use super::{
    DownloadProgress, INSTALLER_VERIFICATION_FAILED, Release, TEMP_PREFIX, client, request_asset,
};
use reqwest::header::CONTENT_RANGE;
use sha2::{Digest, Sha256};
use std::{
    io::{Cursor, Read, Seek, Write},
    path::{Path, PathBuf},
    time::{Duration, Instant},
};

const READ_TIMEOUT: Duration = Duration::from_secs(8);
const SPEED_WINDOW: Duration = Duration::from_secs(6);
const UI_INTERVAL: Duration = Duration::from_millis(250);

#[cfg(test)]
mod tests;

pub(super) fn download(
    release: &Release,
    progress: impl FnMut(DownloadProgress),
) -> Result<PathBuf, String> {
    // reqwest blocking applies this deadline to each blocking read, not the
    // whole installer. A live but slow stream is handled by the speed window.
    let client = client(READ_TIMEOUT)?;
    transfer(
        release,
        &std::env::temp_dir(),
        progress,
        Instant::now,
        |url, offset| open_stream(&client, url, offset, release.size),
    )
}

fn open_stream(
    client: &reqwest::blocking::Client,
    url: &str,
    mut offset: u64,
    total: u64,
) -> Result<Stream, String> {
    let mut response = request_asset(client, url, offset)?;
    if offset > 0 && response.status().as_u16() == 416 {
        offset = 0;
        response = request_asset(client, url, 0)?;
    }
    let start = validate_range(
        response.status().as_u16(),
        response
            .headers()
            .get(CONTENT_RANGE)
            .and_then(|v| v.to_str().ok()),
        response.content_length(),
        offset,
        total,
    )?;
    Ok(Stream {
        start,
        data: Box::new(response),
    })
}

fn validate_range(
    status: u16,
    range: Option<&str>,
    length: Option<u64>,
    offset: u64,
    total: u64,
) -> Result<u64, String> {
    let start = match status {
        // A CDN is allowed to ignore Range. Never append a 200 to our prefix.
        200 if range.is_none() => 0,
        206 if offset > 0
            && offset < total
            && range == Some(format!("bytes {offset}-{}/{total}", total - 1).as_str()) =>
        {
            offset
        }
        _ => return Err("安装包续传范围与官方信息不符".into()),
    };
    if length.is_some_and(|n| n != total - start) {
        return Err("安装包下载长度与官方信息不符".into());
    }
    Ok(start)
}

struct Stream {
    start: u64,
    data: Box<dyn Read>,
}

fn sources(release: &Release) -> [&str; 2] {
    let url = release.url.as_str();
    let other = release.mirror_url.as_deref().unwrap_or(url);
    if other.starts_with("https://gitee.com/") {
        [other, url]
    } else {
        [url, other]
    }
}

fn label(url: &str) -> &'static str {
    if url.starts_with("https://gitee.com/") {
        "Gitee"
    } else {
        "GitHub"
    }
}

fn rate(bytes: u64, elapsed: Duration) -> u64 {
    (bytes as f64 / elapsed.as_secs_f64().max(0.001)).max(1.0) as u64
}

// Keep the working stream and at most 256 KiB from the alternate until it
// proves faster, accounting for CDNs that require starting over.
fn faster(
    mut candidate: Stream,
    now: &impl Fn() -> Instant,
    remaining: u64,
    speed: u64,
    total: u64,
) -> Option<Stream> {
    let mut sample = Vec::new();
    let start = now();
    let mut chunk = [0; 32 * 1024];
    while sample.len() < 256 * 1024 && now() - start < Duration::from_secs(1) {
        let count = chunk.len().min(256 * 1024 - sample.len());
        let n = candidate.data.read(&mut chunk[..count]).ok()?;
        if n == 0 {
            if sample.len() as u64 != total - candidate.start {
                return None;
            }
            break;
        }
        sample.extend_from_slice(&chunk[..n]);
    }
    let bytes = sample.len() as u64;
    let full = total - candidate.start;
    if bytes == 0 || bytes > full {
        return None;
    }
    let alt = rate(bytes, now() - start);
    // The probe pauses reading the original response. An equal or slower
    // mirror must not win just because its sample is already in memory.
    if alt <= speed || (full - bytes) as f64 / alt as f64 >= remaining as f64 / speed as f64 {
        return None;
    }
    Some(Stream {
        start: candidate.start,
        data: Box::new(Cursor::new(sample).chain(candidate.data)),
    })
}

fn transfer(
    release: &Release,
    directory: &Path,
    mut progress: impl FnMut(DownloadProgress),
    now: impl Fn() -> Instant,
    mut open: impl FnMut(&str, u64) -> Result<Stream, String>,
) -> Result<PathBuf, String> {
    let mut output = tempfile::Builder::new()
        .prefix(TEMP_PREFIX)
        .suffix(".exe")
        .rand_bytes(16)
        .tempfile_in(directory)
        .map_err(|_| "无法创建安装包临时文件")?;
    let total = release.size;
    let urls = sources(release);
    let mut active = 0;
    let mut written = 0;
    let mut hash = Sha256::new();
    let mut chunk = [0; 64 * 1024];
    let mut compared = urls[0] == urls[1];
    let mut errors = Vec::new();
    let mut notify = |idx: usize, downloaded, bytes_per_second, probing| {
        progress(DownloadProgress {
            source: label(urls[idx]),
            probing,
            downloaded,
            total,
            bytes_per_second,
        });
    };

    // Prefer Gitee, then GitHub. Allow one final reconnect if both failed.
    // A slow but functional stream is only replaced with a faster one once.
    for _ in 0..3 {
        notify(active, written, 0, false);
        let mut stream = match open(urls[active], written) {
            Ok(s) => s,
            Err(error) => {
                errors.push(format!("{}：{error}", label(urls[active])));
                active ^= 1;
                continue;
            }
        };
        let failure = 'source: loop {
            if stream.start == 0 && written != 0 {
                written = 0;
                hash = Sha256::new();
                notify(active, 0, 0, false);
            }
            if written == 0 {
                output
                    .as_file_mut()
                    .set_len(0)
                    .and_then(|_| output.rewind())
                    .map_err(|_| "无法重置临时安装包")?;
            }
            let mut since = now();
            let mut base = written;
            let mut last = since;
            let mut stalled_windows = 0;
            loop {
                let count = match stream.data.read(&mut chunk) {
                    Err(_) => break 'source "读取安装包失败，请重试",
                    Ok(0) if written < total => break 'source "安装包下载中断",
                    Ok(0) => {
                        if <[u8; 32]>::from(hash.clone().finalize()) != release.digest {
                            break 'source INSTALLER_VERIFICATION_FAILED;
                        }
                        output.as_file().sync_all().map_err(|_| "保存安装包失败")?;
                        let (_, path) = output.keep().map_err(|_| "无法保留已校验的安装包")?;
                        notify(active, total, rate(total - base, now() - since), false);
                        return Ok(path);
                    }
                    Ok(n) => n,
                };
                if written + count as u64 > total {
                    written = 0;
                    break 'source INSTALLER_VERIFICATION_FAILED;
                }
                output
                    .write_all(&chunk[..count])
                    .map_err(|_| "写入安装包失败，请检查剩余空间")?;
                hash.update(&chunk[..count]);
                written += count as u64;
                let current = now();
                if current - last < UI_INTERVAL || written == total {
                    continue;
                }
                let speed = rate(written - base, current - since);
                notify(active, written, speed, false);
                last = current;
                if current - since < SPEED_WINDOW {
                    continue;
                }
                let remaining = total - written;
                if !compared && speed < 128 * 1024 && remaining > speed * 30 {
                    compared = true;
                    let other = active ^ 1;
                    notify(other, written, 0, true);
                    if let Some(next) = open(urls[other], written)
                        .ok()
                        .and_then(|s| faster(s, &now, remaining, speed, total))
                    {
                        active = other;
                        stream = next;
                        if stream.start != 0 {
                            notify(active, written, 0, false);
                        }
                        continue 'source;
                    }
                    notify(active, written, speed, false);
                }
                // A few bytes per socket timeout avoid the HTTP read deadline
                // indefinitely. Bound sustained stalls, but leave a nearly
                // complete transfer and normal slow connections alone.
                if speed < 1024 && remaining > speed * 60 {
                    stalled_windows += 1;
                    if stalled_windows >= 3 {
                        break 'source "安装包下载长时间没有有效进度";
                    }
                } else {
                    stalled_windows = 0;
                }
                since = now();
                last = since;
                base = written;
            }
        };
        if written == total || written == 0 {
            // Retry a mixed-source digest mismatch from a clean file.
            written = 0;
            hash = Sha256::new();
        }
        errors.push(format!("{}：{failure}", label(urls[active])));
        // A failed mixed download cannot tell us which part was corrupt.
        // Give the mirror that actually reached EOF a clean full-file try
        // instead of always returning to the source that disconnected.
        if stream.start == 0 || failure != INSTALLER_VERIFICATION_FAILED {
            active ^= 1;
        }
    }
    Err(errors.join("；"))
}
