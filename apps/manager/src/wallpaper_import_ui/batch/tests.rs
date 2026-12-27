use super::*;
use crate::{
    folder_picker::Selection,
    wallpaper_import_ui::{ImportFlow, Phase},
};
use std::{
    fs,
    io::Write,
    sync::mpsc,
    time::{Duration, Instant},
};

fn receipt(id: &str, updated: bool) -> Receipt {
    Receipt {
        id: id.into(),
        name: id.into(),
        updated,
    }
}

#[test]
fn mixed_results_keep_all_publications_even_when_last_zip_fails() {
    let mut batch = Batch::new(
        Path::new("C:/壁纸/甲.zip"),
        ["乙.zip", "丙.zip", "丁.zip", "戊.zip"]
            .map(PathBuf::from)
            .to_vec()
            .into_iter(),
    );
    assert_eq!(batch.label(), "1 / 5 · 甲.zip");
    for result in [
        Outcome::Published(receipt("a", false)),
        Outcome::Skipped,
        Outcome::AlreadyInstalled(receipt("a", false)),
        Outcome::Published(receipt("b", true)),
    ] {
        assert!(batch.advance(Ok(result)).is_some());
    }
    assert!(batch.advance(Err("损坏".into())).is_none());
    let r = batch.report;
    assert_eq!((r.added, r.updated, r.skipped, r.failed), (1, 1, 2, 1));
    assert_eq!(r.entries[4], ("戊.zip".into(), Err("损坏".into())));
    assert_eq!(batch.receipts.len(), 2);
    assert!(batch.receipts[1].updated);
}

#[test]
fn interrupted_zip_keeps_completed_receipts_and_resets_the_next_batch() {
    let root = tempfile::tempdir().unwrap();
    let ctx = egui::Context::default();
    let mut flow = ImportFlow::default();
    let mut batch = Batch::new(
        Path::new("first.zip"),
        vec!["second.zip".into(), "third.zip".into()].into_iter(),
    );
    batch.advance(Ok(Outcome::Published(receipt("saved", false))));
    batch.decision = Some(Decision::Update);
    batch.stopping = true;
    flow.batch = Some(batch);
    let (tx, rx) = mpsc::channel();
    flow.phase = Phase::Working(rx);
    drop(tx);

    let changes = flow.poll(root.path(), &ctx);
    assert_eq!(changes.len(), 1);
    assert_eq!(changes[0].id, "saved");
    let report = flow.report.as_ref().unwrap();
    assert_eq!((report.added, report.failed, report.stopped), (1, 1, 1));
    assert!(report.entries[1].1.is_err());
    assert_eq!(report.entries[2].0, "third.zip");
    assert!(flow.batch.is_none() && !flow.busy());
    assert!(flow.poll(root.path(), &ctx).is_empty());

    flow.choose(Selection::Zip);
    assert!(flow.report.is_none());
    let (tx, rx) = mpsc::channel();
    tx.send(Ok(vec![])).unwrap();
    flow.phase = Phase::Choosing(Selection::Zip, rx);
    assert!(flow.poll(root.path(), &ctx).is_empty());
    assert!(flow.batch.is_none() && flow.notice.is_none() && !flow.busy());
}

#[test]
fn stopping_preserves_completed_and_in_flight_publications() {
    for committed in [false, true] {
        let mut batch = Batch::new(
            Path::new("1.zip"),
            vec!["2.zip".into(), "3.zip".into()].into_iter(),
        );
        batch.advance(Ok(Outcome::Published(receipt("first", false))));
        batch.stopping = true;
        let result = if committed {
            Outcome::Published(receipt("second", true))
        } else {
            Outcome::Cancelled
        };
        assert!(batch.advance(Ok(result)).is_none());
        assert_eq!(batch.receipts.len(), if committed { 2 } else { 1 });
        assert_eq!(batch.report.stopped, if committed { 1 } else { 2 });
        assert_eq!(batch.report.entries[2].0, "3.zip");
    }
}

fn run_import(
    root: &Path,
    files: Vec<PathBuf>,
    mut prompt: impl FnMut(&mut Batch) -> Option<Decision>,
) -> (ImportFlow, Vec<Receipt>) {
    let ctx = egui::Context::default();
    let (tx, rx) = mpsc::channel();
    tx.send(Ok(files)).unwrap();
    let mut flow = ImportFlow::default();
    flow.phase = Phase::Choosing(Selection::Zip, rx);
    let start = Instant::now();
    loop {
        let changes = flow.poll(root, &ctx);
        if !flow.busy() {
            return (flow, changes);
        }
        assert!(
            changes.is_empty(),
            "gallery refreshed before the batch ended"
        );
        if matches!(flow.phase, Phase::Confirm(_)) {
            let decision = prompt(flow.batch.as_mut().unwrap());
            flow.resolve_update(&ctx, decision);
        }
        assert!(start.elapsed() < Duration::from_secs(120));
        std::thread::sleep(Duration::from_millis(5));
    }
}

#[test]
fn cancelled_picker_single_and_multiple_invalid_archives() {
    let dir = tempfile::tempdir().unwrap();
    let root = dir.path();
    let (flow, changes) = run_import(root, vec![], |_| panic!());
    assert!(flow.notice.is_none() && flow.report.is_none() && changes.is_empty());
    let bad = root.join("损坏 文件.zip");
    fs::write(&bad, b"bad zip").unwrap();
    let (flow, _) = run_import(root, vec![bad.clone()], |_| panic!());
    assert!(matches!(&flow.notice, Some(Err(e)) if e.contains("损坏")) && flow.report.is_none());
    let (flow, changes) = run_import(root, vec![bad, root.join("missing.zip")], |_| panic!());
    assert_eq!(flow.report.as_ref().unwrap().failed, 2);
    assert!(changes.is_empty());
}

fn wallpaper_zip(root: &Path, id: &str, version: &str) -> PathBuf {
    let source = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../../docs/wallpaper-import-evidence/author-glow");
    let path = root.join(format!("{id} {version}.zip"));
    let mut writer = zip::ZipWriter::new(fs::File::create(&path).unwrap());
    for file in fs::read_dir(source).unwrap() {
        let file = file.unwrap().path();
        let name = file.file_name().unwrap().to_str().unwrap();
        let mut bytes = fs::read(&file).unwrap();
        if name == "manifest.json" {
            let mut manifest: serde_json::Value = serde_json::from_slice(&bytes).unwrap();
            manifest["id"] = id.into();
            manifest["name"] = format!("{id} {version}").into();
            bytes = serde_json::to_vec(&manifest).unwrap();
        }
        writer
            .start_file(name, zip::write::SimpleFileOptions::default())
            .unwrap();
        writer.write_all(&bytes).unwrap();
    }
    writer.finish().unwrap();
    path
}

#[test]
#[ignore = "requires ACTION75_TEST_PLAYER pointing to a release player with its sibling worker"]
fn real_zip_trials_duplicates_and_update_choices() {
    let tmp = tempfile::tempdir().unwrap();
    let root = tmp.path();
    let player = PathBuf::from(std::env::var_os("ACTION75_TEST_PLAYER").unwrap());
    let dist = root.join("dist/Action75Native");
    fs::create_dir_all(&dist).unwrap();
    for file in ["Action75Native.exe", "Action75WallpaperWorker.exe", "Action75DataWorker.exe"] {
        fs::copy(player.with_file_name(file), dist.join(file)).unwrap();
    }
    let bad = root.join("损坏.zip");
    fs::write(&bad, b"corrupt").unwrap();
    let inputs = vec![
        wallpaper_zip(root, "batch-a", "原版"),
        bad,
        wallpaper_zip(root, "batch-b", "原版"),
    ];
    let updates = vec![
        wallpaper_zip(root, "batch-a", "新版"),
        wallpaper_zip(root, "batch-b", "新版"),
    ];
    let (flow, changes) = run_import(root, inputs.clone(), |_| panic!());
    let r = flow.report.as_ref().unwrap();
    assert_eq!(
        (r.added, r.failed, changes.len()),
        (2, 1, 2),
        "{:?}",
        r.entries
    );
    let (flow, changes) = run_import(root, inputs.clone(), |_| panic!());
    assert_eq!(flow.report.as_ref().unwrap().skipped, 2);
    assert!(changes.is_empty());
    let (flow, changes) = run_import(root, updates.clone(), |_| None);
    assert_eq!(flow.report.as_ref().unwrap().stopped, 2);
    assert!(changes.is_empty());
    for decision in [Decision::Skip, Decision::Update] {
        let mut prompts = 0;
        let (flow, changes) = run_import(root, updates.clone(), |batch| {
            prompts += 1;
            batch.remember = true;
            Some(decision)
        });
        let r = flow.report.as_ref().unwrap();
        assert_eq!(prompts, 1);
        match decision {
            Decision::Skip => assert_eq!((r.skipped, changes.len()), (2, 0)),
            Decision::Update => assert_eq!((r.updated, changes.len()), (2, 2)),
        }
    }

    let mut decisions = [Decision::Skip, Decision::Update].into_iter();
    let (flow, changes) = run_import(root, inputs, |_| decisions.next());
    let r = flow.report.as_ref().unwrap();
    assert_eq!((r.skipped, r.updated, r.failed), (1, 1, 1));
    assert_eq!(changes.len(), 1);
    assert_eq!(changes[0].id, "batch-b");
}
