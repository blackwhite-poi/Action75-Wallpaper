"""Exercise both the legacy CLI and the manager's paginated catalog on a private player."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

binary, repo = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory(prefix="action75-catalog-") as folder:
    root = Path(folder)
    for src, dst in [("existing-resources/finalmouse/action75-ue-keymap.json",
                      "existing-resources/finalmouse/action75-ue-keymap.json"),
                     ("assets/defaults/fm-calibration.json", "data/fm-calibration.json")]:
        (root / dst).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(repo / src, root / dst)
    for i in range(140):
        name = f"catalog-{i:03d}"
        dest = root / "wallpapers-native" / name
        shutil.copytree(repo / "tools/fixtures/builtins-abi1/afterimage", dest)
        manifest = dest / "manifest.json"
        entry = json.loads(manifest.read_text(encoding="utf-8-sig"))
        entry.update(id=name, name=name, description="雪" * 100)
        if i == 1:
            entry.update(nameEn="Snow & Ice", descriptionEn="Soft snow")
        if i == 0:
            # The parent may be shorter than MAX_PATH even when both assets exceed it.
            nested = dest / ("nested-" + "x" * 180)
            nested.mkdir()
            for key in ("entry", "settings"):
                child = nested / entry[key]
                (dest / entry[key]).rename(child)
                entry[key] = child.relative_to(dest).as_posix()
        manifest.write_text(json.dumps(entry, ensure_ascii=False), encoding="utf-8")
    state = root / "state"
    state.mkdir()
    args = [binary, "--root", root, "--state-dir", state, "--pipe", "catalog-"+uuid.uuid4().hex,
            "--headless-test"]
    def command(action, **kw):
        payload = json.dumps(dict(action=action, **kw))
        return json.loads(subprocess.run([*args, "--command", payload], stdout=subprocess.PIPE, timeout=10).stdout)
    with subprocess.Popen(args, creationflags=subprocess.CREATE_NO_WINDOW) as process:
        try:
            for _ in range(60):
                status = command("status")
                if status["ok"]:
                    break
                time.sleep(.05)
            assert status["result"]["headless"]
            legacy = command("listPacks")
            assert legacy["ok"], legacy.get("error")
            assert len(legacy["result"]) == 140
            nested_entry = next(p for p in legacy["result"] if p["id"] == "catalog-000")
            assert nested_entry["supported"] and nested_entry["schemaAvailable"], nested_entry
            assert len(json.dumps(legacy, ensure_ascii=False, separators=(",",":")).encode()) > 65536
            pages = []
            more = dict(offset=0)
            while True:
                reply = command("listPacks", **more)
                assert reply["ok"], reply
                page = reply["result"]
                pages.extend(page["packs"])
                if page["nextOffset"] is None:
                    break
                assert len(pages) == page["nextOffset"] and page["packs"]
                more = dict(offset=len(pages), catalogRevision=page["catalogRevision"])
            assert pages == legacy["result"] and more["offset"] > 0
            english = next(pack for pack in pages if pack["id"] == "catalog-001")
            assert (english["name"], english["nameEn"]) == ("catalog-001", "Snow & Ice")
            assert (english["description"], english["descriptionEn"]) == ("雪" * 100, "Soft snow")

            # Abandon one completed manager-style scan before the caller polls.
            # The next refresh should include a subsequent disk edit immediately.
            def refresh():
                return command("listPacks", offset=0, asyncRefresh=True)["result"]["pendingCatalogRevision"]

            def await_scan():
                deadline = time.monotonic() + 10
                while not command("status")["result"]["catalogScanReady"]:
                    assert time.monotonic() < deadline, "catalog scan did not finish"
                    time.sleep(.05)

            abandoned = refresh()
            await_scan()
            first = root / "wallpapers-native" / pages[0]["id"] / "manifest.json"
            update = json.loads(first.read_text(encoding="utf-8"))
            update["name"] = "000 Changed title"
            first.write_text(json.dumps(update), encoding="utf-8")
            current = refresh()
            assert current > abandoned, (abandoned, current)
            await_scan()
            result = command("listPacks", offset=0, asyncRefresh=True, catalogRefreshRevision=current)["result"]
            assert result["catalogRevision"] == current, result
            assert next(pack["name"] for pack in result["packs"] if pack["id"] == update["id"]) == update["name"]
            update.update(nameEn="Large entry", descriptionEn="a" * 64000)
            first.write_text(json.dumps(update), encoding="utf-8")
            current = refresh()
            await_scan()
            large = command("listPacks", offset=0, asyncRefresh=True, catalogRefreshRevision=current)["result"]
            compact = next(pack for pack in large["packs"] if pack["id"] == update["id"])
            assert compact["nameEn"] == "Large entry" and compact["descriptionEn"] == ""
        finally:
            if process.poll() is None:
                try:
                    command("stop")
                    process.wait(timeout=5)
                finally:
                    if process.poll() is None:
                        process.terminate()
