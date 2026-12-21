use super::*;
use serde_json::json;

fn scratch() -> tempfile::TempDir {
    let root = tempfile::tempdir().unwrap();
    fs::create_dir(root.path().join("data")).unwrap();
    root
}

#[test]
fn each_successful_upgrade_once_even_after_rollback_or_reinstall() {
    let tmp = scratch();
    let root = tmp.path();
    let start = |v: &str, failed: bool| {
        let state = Startup::inspect(root, v, failed).unwrap();
        let show = state.pending;
        state.remember(root);
        show
    };
    assert!(!start("0.5.3", false));
    assert!(!start("0.5.3", false));
    assert!(!start("0.5.3", true));
    assert!(start("0.5.10", false));
    assert!(!start("0.5.10", false));
    assert!(!start("0.5.2", false));
    assert!(!start("0.5.10", false));
    assert!(start("0.6.0", false));
    fs::write(root.join(INSTALLED), "|1.0.0").unwrap();
    assert!(!start("1.0.0", false));
    assert!(start("1.0.1", false));
}

#[test]
fn manual_upgrade_from_legacy_requires_matching_completed_transition() {
    for (marker, failed, show) in [
        ("0.5.2|0.5.3", false, true),
        ("0.5.2|0.5.3", true, false),
        ("0.5.2|0.5.4", false, false),
        ("0.5.4|0.5.3", false, false),
        ("0.5.3|0.5.3", false, false),
        ("|0.5.3", false, false),
        ("broken", false, false),
    ] {
        let tmp = scratch();
        let root = tmp.path();
        fs::write(root.join(INSTALLED), marker).unwrap();
        let read = || Startup::inspect(root, "0.5.3", failed).unwrap();
        assert_eq!(read().pending, show, "{marker}");
        // A tray probe / launch without ever painting cannot consume the notice.
        assert_eq!(read().pending, show);
        read().remember(root);
        assert!(!Startup::inspect(root, "0.5.3", false).unwrap().pending);
    }
}

#[test]
fn exact_release_survives_offline_and_never_trusts_remote_urls() {
    let tmp = scratch();
    let root = tmp.path();
    let body = "## 更新\r\n- **性能** [click](file:///something)\n<script>alert()</script>";
    let value = json!({"tag_name":format!("v{CURRENT}"),"name":"Build","published_at":"2026-12-20T08:56:30Z",
                       "body":body,"draft":false,"prerelease":false,"html_url":"file:///bad"});
    cache_response(root, CURRENT, value.to_string().as_bytes());
    let n = cached(root, CURRENT).unwrap();
    assert_eq!(n.body.as_deref(), Some(body));
    assert_eq!(n.date(), Some("2026-12-20"));
    assert_eq!(n.title(), Some("Build"));
    assert_eq!(
        original(Some(&n)).unwrap(),
        format!(
            "https://github.com/{}/releases/tag/v{CURRENT}",
            repository().unwrap()
        )
    );
    assert!(cached(root, "999.1.2").is_none());
    fs::write(root.join(CACHE), json!(["other/repo", value]).to_string()).unwrap();
    assert!(cached(root, CURRENT).is_none());
    for (key, bad) in [
        ("draft", json!(true)),
        ("prerelease", json!(true)),
        ("tag_name", json!("v999.1.2")),
        ("tag_name", json!("../../bad")),
        ("body", json!("x".repeat(256 * 1024 + 1))),
    ] {
        let mut v = value.clone();
        v[key] = bad;
        assert!(Notes::decode(v.to_string().as_bytes(), CURRENT).is_none());
    }
    assert!(Notes::decode(b"{}", CURRENT).is_none());
    assert!(stable("1.2.3+dev").is_none());
    assert!(stable("1.2.3-beta").is_none());
}
