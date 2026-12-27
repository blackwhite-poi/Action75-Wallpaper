"""Exercise the production scheduler and AppContainer workers on a private desktop."""
import ctypes
import io
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time
import uuid

from execution_choices import choose_fixture_mode

binary, fixture, repo = (Path(p).resolve() for p in sys.argv[1:4])
sys.path.insert(0, str(repo / "tools"))
import release_qa_gui as win


def check(ok, detail):
    if not ok:
        raise AssertionError(detail)


def read_test_pixels(path, positions):
    # Use the Windows PNG decoder already on the host, not an extra Python
    # dependency. Read only the isolated Player's testFrame artifact.
    class Startup(ctypes.Structure):
        _fields_ = [("version", ctypes.c_uint), ("callback", ctypes.c_void_p),
                    ("no_thread", ctypes.c_int), ("no_codecs", ctypes.c_int)]
    gdip = ctypes.windll.gdiplus
    token = ctypes.c_size_t()
    startup = Startup(1, None, 0, 0)
    check(gdip.GdiplusStartup(ctypes.byref(token), ctypes.byref(startup), None) == 0, "GDI+ startup")
    bitmap = ctypes.c_void_p()
    try:
        check(gdip.GdipCreateBitmapFromFile(ctypes.c_wchar_p(str(path)), ctypes.byref(bitmap)) == 0,
              "decode test frame")
        colors = []
        for x, y in positions:
            color = ctypes.c_uint32()
            check(gdip.GdipBitmapGetPixel(bitmap, x, y, ctypes.byref(color)) == 0, (x, y))
            colors.append(color.value)
        return tuple(colors)
    finally:
        if bitmap:
            gdip.GdipDisposeImage(bitmap)
        gdip.GdiplusShutdown(token)


def exercise_directory_reload(root, call, select):
    packs = root / "wallpapers-native"
    manual = packs / "manual"
    select("manual")
    original = call()["nativeWorkerPid"]
    check(original and call("reloadDirectories")["nativeWorkerPid"] == original, "idle reload replaced worker")
    other = packs / "previous/manifest.json"
    manifest = json.loads(other.read_text())
    manifest["name"] = "Updated previous"
    other.write_text(json.dumps(manifest))
    check(call("reloadDirectories")["nativeWorkerPid"] == original, "unrelated edit replaced worker")
    check(any(p["id"] == "previous" and p["name"] == manifest["name"] for p in call("listPacks")),
          "catalog missed unrelated edit")

    # Staging includes assets beside the DLL. Failure must leave the last working scene alive.
    broken = manual / "no-frame"
    broken.touch()
    # The changed tree must not execute the old authorization.
    denied = call("reloadDirectories", fail=True)
    check("decision" in denied["error"].lower() or "choice" in denied["error"].lower(), denied)
    check(call()["nativeWorkerPid"] == original, "unconsented edit discarded working scene")
    choose_fixture_mode(call, "manual")
    failed = call("reloadDirectories", fail=True)
    check("decision" not in failed["error"].lower() and "choice" not in failed["error"].lower(), failed)
    check(call()["nativeWorkerPid"] == original, "failed refresh discarded working scene")
    broken.unlink()
    asset = manual / "assets/palette.bin"
    asset.parent.mkdir()
    asset.write_bytes(b"first")
    choose_fixture_mode(call, "manual")
    updated = call("reloadDirectories")["nativeWorkerPid"]
    check(updated and updated != original, "new nested asset was ignored")
    asset.write_bytes(b"replacement")
    choose_fixture_mode(call, "manual")
    replaced = call("reloadDirectories")["nativeWorkerPid"]
    check(replaced and replaced != updated, "same-path asset edit was ignored")
    check(call("reloadDirectories")["nativeWorkerPid"] == replaced, "synchronous scene was not reused")

    # Migration copies the pack before the old library is removed.
    settings = root / "data/app-settings.json"
    settings.parent.mkdir(exist_ok=True)
    relocated = root / "relocated"
    settings.write_text(json.dumps(dict(wallpaperDir=str(relocated))))
    call("reloadDirectories", fail=True)
    check(call()["nativeWorkerPid"] == replaced, "missing destination discarded active worker")
    shutil.copytree(manual, relocated / "manual")
    choose_fixture_mode(call, "manual")
    moved = call("reloadDirectories")["nativeWorkerPid"]
    check(moved and moved != replaced, "migration kept the old source")
    settings.unlink()
    restored = call("reloadDirectories")["nativeWorkerPid"]
    check(restored and restored != moved, "migration rollback kept the relocated source")
    print("Directory refresh reused unchanged workers, loaded edits and handled migration and rollback", flush=True)


def exercise_versions(root, call, select, restart):
    name = "author-versioned"
    folder = root / "wallpapers-native" / name
    history = root / "state/wallpaper-versions" / (name + ".json")

    def publish(number, marker=None):
        revision = f"v-{number:040x}"
        prefix = ".action75-versions/" + revision + "/"
        package = folder / prefix
        package.mkdir(parents=True)
        manifest = dict(version=1, id=name, name=name, kind="native", abi=2, renderer="d3d12",
                        entry="wallpaper.dll", settings="settings.json")
        (package / "manifest.json").write_text(json.dumps(manifest))
        control = dict(id=f"gain{number}", label="Gain", type="slider", default=1, min=0, max=2, step=.1)
        schema = dict(version=1, presentation="layered",
                      groups=[dict(id="appearance", label="Appearance", controls=[control])])
        (package / "settings.json").write_text(json.dumps(schema))
        shutil.copyfile(fixture, package / "wallpaper.dll")
        if marker:
            (package / marker).touch()
        manifest.update(_action75Revision=revision, entry=prefix + "wallpaper.dll",
                        settings=prefix + "settings.json")
        wrapper = folder / "publish.json"
        wrapper.write_text(json.dumps(manifest))
        wrapper.replace(folder / "manifest.json")
        # Each published revision is a new explicit fixture choice. The live
        # previous revision stays loaded; this is not a process/mode bypass.
        choose_fixture_mode(call, name)
        return revision

    def refresh():
        entries = call("listPacks")
        return next(x for x in entries if x["id"] == name and x["supported"])

    def record():
        return json.loads(history.read_text(encoding="utf-8-sig"))

    def verify(revision):
        result = call()
        check(result["packId"] == name and result["nativeWorkerPid"] and result["importedRevision"] == revision,
              (result["packId"], result["importedRevision"], result["error"]))
        win.wait_for(lambda: history.exists() and record()["lastSuccessfulRevision"] == revision,
                     "confirm active imported revision", 8)
        return result["nativeWorkerPid"]

    def restored():
        s = call()
        return s if not s["restoringWallpaper"] and s["nativeWorkerPid"] else None

    exercise_directory_reload(root, call, select)
    old = call()["nativeWorkerPid"]
    one = publish(1, "slow-init")
    refresh()
    start = time.monotonic()
    ticket = call("beginWallpaperSelection", id=name, clientRequestId=uuid.uuid4().hex)
    check(ticket["state"] == "loading" and time.monotonic() - start < 2, ticket)
    check(call("reloadDirectories")["nativeWorkerPid"] == old, "refresh interrupted pending selection")
    delays = []
    while True:
        before = time.monotonic()
        current = call()
        delays.append(time.monotonic() - before)
        if current["packId"] == name:
            break
        check(current["nativeWorkerPid"] == old and before - start < 18, current["error"])
        time.sleep(.07)
    receipt = call("wallpaperSelection", requestId=ticket["requestId"])
    check(receipt["state"] == "ready" and receipt["playback"]["importedRevision"] == one, receipt)
    check(time.monotonic() - start >= 6 and max(delays) < 1, delays)
    first = verify(one)
    print(f"Cold import {time.monotonic()-start:.2f}s, max status {max(delays)*1000:.1f}ms", flush=True)
    # This fixture needs 6.5 s to initialize, longer than synchronous activation allows.
    before = time.monotonic()
    check(call("reloadDirectories")["nativeWorkerPid"] == first, "slow worker was restarted")
    check(time.monotonic() - before < 2, "unchanged reload blocked on initialization")

    two = publish(2, "no-frame")
    pending = refresh()
    check(pending["importUpdatePending"] and pending["importedRevision"] == two,
          "catalog must identify the pending update separately from playback")
    select(name, "failed")
    check(verify(one) == first and record()["attemptedRevision"] == two, record())
    check(call("getPackSettings", id=name)["values"] == {"gain1": 1}, "old schema lost")
    # Reconnect the live immutable revision while a broken update is published.
    # An uncommitted preview must survive in memory without changing the file.
    call("testMonitor", device="A")
    profile = root / "state/wallpaper-settings" / (name + ".json")
    stored = profile.read_bytes() if profile.exists() else None
    preview = call("previewPackSettings", id=name, values={"gain1": 1.5})
    check(call()["packSettingsRevision"] == preview["revision"], preview)
    call("testMonitor", device="")
    win.wait_for(lambda: call()["graphicsSuspended"], "release versioned wallpaper")
    pending = call("testMonitor", device="B")
    check(pending["restoringWallpaper"] and not pending["outputReady"], pending)
    current = win.wait_for(restored, "reattach retained revision", 19)
    check(current["outputReady"] and current["packSettingsRevision"] == preview["revision"], current)
    check(verify(one) != first and record()["attemptedRevision"] == two, record())
    check((profile.read_bytes() if profile.exists() else None) == stored, "preview was persisted")
    print("Reconnect retained preview, imported revision and failed update receipt", flush=True)
    restart()
    win.wait_for(restored, "restore last successful version", 19)
    first = verify(one)
    check(refresh()["importUpdatePending"], "rollback hid the published version")
    print("Failed update retained the worker, schema and restart fallback", flush=True)

    three = publish(3, "slow-init")
    refresh()
    ticket = call("beginWallpaperSelection", id=name, clientRequestId=uuid.uuid4().hex)
    check(ticket["state"] == "loading", ticket)
    check(call("getPackSettings", id=name)["values"] == {"gain1": 1}, "pending schema leaked")
    four = publish(4)
    refresh()
    protected = call("getProtectedImportRevisions", id=name)
    check(all(v in protected for v in (one, three, four)), protected)

    def completed():
        result = call("wallpaperSelection", requestId=ticket["requestId"])
        return result if result["state"] != "loading" else None

    stale = win.wait_for(completed, "superseded candidate", 20)
    check(stale["state"] == "failed" and verify(one) == first, stale)
    select(name)
    verify(four)
    check(not record()["attemptedRevision"], record())
    check(call("getPackSettings", id=name)["values"] == {"gain4": 1}, "new schema missing")
    print("Stale frame rejected, pending revision protected, replacement committed", flush=True)

    five = publish(5, "no-frame")
    restart()
    win.wait_for(restored, "first boot of broken version", 12)
    fallback = verify(four)
    check(record()["attemptedRevision"] == five, record())
    print("Untried broken version fell back on first boot", flush=True)

    call("reloadDirectories", fail=True)
    check(verify(four) == fallback and record()["attemptedRevision"] == five, record())
    check(call("getPackSettings", id=name)["values"] == {"gain4": 1}, "failed reload leaked schema")
    six = publish(6)
    check(refresh()["importUpdatePending"], "catalog did not publish the replacement")
    call("reloadDirectories")
    current = verify(six)
    check(current != fallback and not record()["attemptedRevision"], record())
    check(call("getPackSettings", id=name)["values"] == {"gain6": 1}, "reload missed new schema")
    preview = call("previewPackSettings", id=name, values={"gain6": 1.5})
    result = call("reloadDirectories")
    check(result["nativeWorkerPid"] == current and result["packSettingsRevision"] == preview["revision"],
          "idle reload discarded the worker or preview")
    print("Directory refresh loaded prelisted revisions and preserved fallback and preview", flush=True)
    # Selecting while disconnected is legal, but a temporary offscreen frame
    # is not evidence of successful playback on the keyboard display.
    call("testMonitor", device="")
    win.wait_for(lambda: call()["graphicsSuspended"], "release output before new revision")
    seven = publish(7)
    refresh()
    choose_fixture_mode(call, name)
    detached = call("selectPack", id=name)
    check(detached["importedRevision"] == seven and not detached["outputReady"], detached)
    check(record()["lastSuccessfulRevision"] == six, ("offscreen validation changed confirmed revision", record()))
    check(record()["attemptedRevision"] == seven, ("unconfirmed revision lost recovery receipt", record()))
    call("testMonitor", device="B")
    win.wait_for(lambda: call()["outputReady"] and record()["lastSuccessfulRevision"] == seven,
                 "confirm imported revision after reconnect", 19)
    verify(seven)
    check(not record()["attemptedRevision"], record())
    print("Offline selection preserved the confirmed revision until output returned", flush=True)

    # An attached but hidden output also cannot confirm presentation.
    call("hide")
    eight = publish(8)
    refresh()
    select(name)
    check(record()["lastSuccessfulRevision"] == seven and record()["attemptedRevision"] == eight,
          ("hidden selection changed confirmed revision", record()))
    call("show")
    win.wait_for(lambda: record()["lastSuccessfulRevision"] == eight, "confirm after show", 8)
    verify(eight)
    check(not record()["attemptedRevision"], record())
    print("Hidden selection preserved the confirmed revision until shown", flush=True)



def exercise_profile_failure(root, call, select):
    # Each new choice can retry. Replaying an async ticket (inside select)
    # or switching output after the failure must not create another profile.
    attempts = root / "profile-attempts"
    attempts.touch()
    counts = []
    for mode in ("sync", "async", "async", "sync"):
        choose_fixture_mode(call, "manual")
        result = (call("selectPack", id="manual", fail=True) if mode == "sync"
                  else select("manual", "failed"))
        if "No compatible Direct3D 12 graphics adapter" in result.get("error", ""):
            print("Skipping profile failure test, no Direct3D 12 hardware adapter")
            raise SystemExit(77)
        check(result.get("error") == "Create wallpaper AppContainer (HRESULT -2147023143)", result)
        counts.append(attempts.stat().st_size)
        print(f"{mode} profile failure, cumulative profile attempts={counts[-1]}", flush=True)
    check(counts == [1, 2, 3, 4], ("expected one profile attempt per selection", counts))
    # A shared-only adapter cannot exercise the composition fallback.
    log = (root / "logs/player.log").read_text(encoding="utf-8")
    if "activation=start route=dx12-shared" in log or "dx12-shared_init_ms=" in log:
        print("Skipping profile failure test, worker composition unavailable")
        raise SystemExit(77)
    check(log.count("dx12-composition_init_ms=") == 4,
          "Both direct and ticketed requests must prepare composition once per selection")


def exercise_first_frame_failure(root, call, select):
    attempts = root / "profile-attempts"
    attempts.touch()
    (root / "allow-profile").touch()
    log = root / "logs/player.log"
    for expected, mode in enumerate(("sync", "async"), 1):
        before = len(log.read_text(encoding="utf-8"))
        choose_fixture_mode(call, "bad")
        result = (call("selectPack", id="bad", fail=True) if mode == "sync"
                  else select("bad", "failed"))
        if "No compatible Direct3D 12 graphics adapter" in result.get("error", ""):
            print("Skipping first-frame failure test, no Direct3D 12 hardware adapter")
            raise SystemExit(77)
        trace = log.read_text(encoding="utf-8")[before:]
        composition = "dx12-composition_init_ms="
        if composition not in trace:
            print("Skipping first-frame failure test, worker composition unavailable")
            raise SystemExit(77)
        observed = attempts.stat().st_size
        print(f"{mode} failed plugin frame, cumulative real profile attempts={observed}", flush=True)
        check(observed == expected, ("unrelated plugin frame failure retried output", result, observed))
        check("last_phase=PluginRender" in result.get("error", "") and
              "retry_route=none" in result.get("error", ""), result)
        check(not call()["nativeWorkerPid"], "failed wallpaper retained a worker")
    # A new valid selection still has its own attempt and can render normally.
    select("manual")
    check(attempts.stat().st_size == 3 and call()["nativeWorkerPid"], "valid selection after failed frames")

def exercise_event_order(root, call, select):
    select("order")
    original = call()
    if original["dx12Presentation"] == "shared-copy" and "--order-only" in sys.argv[4:]:
        print("Skipping slow-frame test, host composition unavailable", flush=True)
        raise SystemExit(77)
    check(original["dx12Presentation"] == "host-composition", original)
    profile = root / "state/wallpaper-settings/order.json"
    previous = profile.read_bytes()
    revision = original["packSettingsRevision"]

    def slow_frame():
        call("testPluginEvent", type=1, code="KeyA")

        def pending():
            status = call()
            return status["nativeRenderPending"] and not status["nativeDeferredInputs"]

        win.wait_for(pending, "slow frame after key down", 1)

    slow_frame()
    call("pause")
    call("resume")
    # Reset, pause, resume and 125 releases fill the queue. Overflow
    # acknowledges a reset, not delivery of the stale release. Only the
    # reset and the latest mode survive while the slow frame is in flight.
    for _ in range(125):
        full = call("testPluginEvent", type=2, code="KeyB")
    check(full["nativeRenderPending"] and not full["inputResetQueued"] and full["nativeDeferredInputs"] == 128, full)
    overflow = call("testPluginEvent", type=2, code="KeyA")
    check(overflow["inputResetQueued"] and overflow["nativeDeferredInputs"] == 2, overflow)
    held = call("pause")
    check(held["paused"] and held["nativeRenderPending"], held)
    edit = dict(id="order", values={"gain": 2}, expectedRevision=revision)
    started = time.monotonic()
    busy = call("setPackSettings", fail=True, **edit)
    # The pipe retries briefly before returning busy. A client retry must
    # still use the original revision, with no partial write to disk.
    elapsed = time.monotonic() - started
    check(busy.get("frameBusy") and .20 <= elapsed < 1 and profile.read_bytes() == previous, (busy, elapsed))
    saved = win.wait_for(lambda: call("setPackSettings", retry_busy=True, **edit),
                         "save once the last frame returns", 5)
    check(saved["revision"] == revision + 1 and saved["values"] == {"gain": 2}, saved)
    persisted = json.loads(profile.read_text(encoding="utf-8-sig"))
    check(persisted["revision"] == revision + 1 and persisted["values"] == saved["values"], persisted)
    # This edit was requested after pause. Its settings acknowledgement
    # precedes the host's asynchronous copy of the one allowed repaint.
    def repaint_complete():
        status = call()
        check(status["paused"] and status["nativeWorkerPid"] == original["nativeWorkerPid"]
              and status["framesRendered"] <= held["framesRendered"] + 1, status)
        return (status["packSettingsRevision"] == saved["revision"]
                and status["framesRendered"] == held["framesRendered"] + 1
                and not status["nativeRenderPending"] and not status["nativeEventPending"]
                and not status["nativeDeferredInputs"])

    win.wait_for(repaint_complete, "single paused repaint of the saved revision", 3)
    time.sleep(.10)
    check(repaint_complete(), "paused edit replayed or kept rendering")
    resumed = call("resume")
    check(not resumed["paused"] and resumed["nativeWorkerPid"] == original["nativeWorkerPid"], resumed)
    # Ask the fixture to compare its actual callbacks, including the single
    # settings notification, without writing a second profile for the probe.
    call("testPluginEvent", type=5, code="down reset resume pause settings resume")

    slow_frame()
    queued = call("testPluginEvent", type=1, code="KeyB")
    check(queued["nativeRenderPending"] and queued["nativeDeferredInputs"], queued)
    select("crash")  # exits on *any* key down
    switched = call()
    check(switched["nativeWorkerPid"] and switched["nativeWorkerPid"] != original["nativeWorkerPid"], switched)
    win.wait_for(lambda: call()["framesRendered"] >= switched["framesRendered"] + 2, "new wallpaper frames", 3)
    done = call()
    check(done["packId"] == "crash" and done["nativeWorkerPid"] == switched["nativeWorkerPid"]
          and not done["nativeDeferredInputs"] and not done["paused"] and done["outputReady"], done)
    print("Slow frame overflow, pause/resume, single settings write and scene isolation passed", flush=True)

    # A patch belongs to the callback that produced it. It must complete
    # before the next queued release, even when external edits would wait.
    select("order")
    slow_frame()
    call("testPluginEvent", type=2, code="KeyP")
    queued = call("testPluginEvent", type=2, code="KeyA")
    check(queued["nativeDeferredInputs"] == 2, queued)
    win.wait_for(lambda: not call()["nativeDeferredInputs"], "input patch and release", 5)
    patched = call("getPackSettings", id="order")
    check(patched["values"] == {"gain": 1} and patched["revision"] == saved["revision"] + 1, patched)
    call("testPluginEvent", type=5, code="down up settings up")
    print("Input patch completed before the following queued release", flush=True)


def exercise(root, desktop, desktop_name):
    state = root / "state"
    state.mkdir()
    saved = state / "native-player.json"
    saved.write_text(json.dumps(dict(monitorDevice="A", monitorTargetPath="A",
                                     monitorTargetSerial="test-keyboard")), encoding="utf-8")
    for name in ("assets/defaults/fm-calibration.json", "existing-resources/finalmouse/action75-ue-keymap.json"):
        (root / name).parent.mkdir(parents=True)
        shutil.copyfile(repo / name, root / name)
    packs = root / "wallpapers-native"
    for name, marker in (("previous", ""), ("crash", "exit-on-key"), ("manual", ""), ("bad", "no-frame"),
                         ("legacy", ""), ("stall", "hang-on-key"), ("lazy", "lazy-on-key"),
                         ("idle", "delayed"), ("interactive", "delayed"), ("order", "lazy-on-key"), ("slow-event", "slow-event"), ("event-timeout", "event-timeout"), ("short-render", "short-render"), ("legacy-short", "legacy-short-render"),
                         ("legacy-stall", "legacy-stall-render"), ("legacy-slow-hit", "legacy-slow-hit"),
                         ("legacy-stall-hit", "legacy-stall-hit"), ("legacy-slow-settings", "legacy-slow-settings"),
                         ("legacy-stall-settings", "legacy-stall-settings")):
        folder = packs / name
        folder.mkdir(parents=True)
        abi, renderer = (1, "d3d11") if name.startswith("legacy") else (2, "d3d12")
        manifest = dict(version=1, id=name, name=name, kind="native", abi=abi, entry="wallpaper.dll", renderer=renderer)
        if name in ("interactive", "short-render", "legacy-short", "legacy-stall", "legacy-slow-hit", "legacy-stall-hit") or (name == "lazy" and "--shared-render-only" in sys.argv[4:]):
            manifest["wakeOnKey"] = True
        if name in ("order", "slow-event", "event-timeout", "short-render", "legacy-slow-settings", "legacy-stall-settings"):
            manifest["settings"] = "settings.json"
            control = dict(id="gain", label="Gain", type="slider", default=1, min=0, max=2, step=1)
            schema = dict(version=1, presentation="layered",
                          groups=[dict(id="appearance", label="Appearance", controls=[control])])
            (folder / "settings.json").write_text(json.dumps(schema))
            (folder / "event-order").touch()
        (folder / "manifest.json").write_text(json.dumps(manifest))
        shutil.copyfile(fixture, folder / "wallpaper.dll")
        if marker:
            (folder / marker).touch()
    slow = packs / "previous/slow-init"
    pipe = uuid.uuid4().hex
    endpoint = Path(r"\\.\pipe") / pipe
    hardware = ["--headless-hardware", "--headless-window", "native"] if "--hardware" in sys.argv[4:] else []
    if "--submission" in sys.argv[4:]:
        hardware.append("--dx12-present-stats")
    if "--profile-failure" in sys.argv[4:] or "--first-frame-failure" in sys.argv[4:]:
        # Limit the worker cleanup scan to this test's empty temporary tree.
        os.environ.update(TMP=str(root), TEMP=str(root))

    def launch():
        return win.spawn_on_desktop([binary, "--headless-test", *hardware, "--root", root,
                                     "--state-dir", state, "--pipe", pipe], root, desktop_name)

    proc = launch()

    def call(action="status", fail=False, retry_busy=False, write_delay=0, **fields):
        deadline = time.monotonic() + 8
        while True:
            try:
                stream = endpoint.open("r+b", buffering=0)
                break
            except OSError:
                if time.monotonic() >= deadline or not win.wait(proc.handle, 0):
                    raise
                time.sleep(.01)
        with stream:
            request = dict(action=action, expectedPlayerPid=proc.pid, expectedRuntimeRoot=str(root), **fields)
            if write_delay:
                # The read and dispatch share one deadline from connect.
                time.sleep(write_delay)
            stream.write(json.dumps(request).encode() + b"\n")
            # Read status in chunks so the burst can fill the queue within a slow frame.
            with io.BufferedReader(stream) as reader:
                reply = json.loads(reader.readline())
        if retry_busy and reply.get("frameBusy"):
            return None
        if fail is None:
            return reply
        check(reply["ok"] != fail, reply)
        return reply if fail else reply["result"]

    def select(name, expected="ready", check_setup=False):
        choose_fixture_mode(call, name)
        ticket = uuid.uuid4().hex

        def begin():
            result = call("beginWallpaperSelection", id=name, clientRequestId=ticket)
            return result if result["state"] != "busy" else None

        request = win.wait_for(begin, "accept " + name, 3)
        check(request["state"] == "loading", request)
        if check_setup:
            skipped = call("beginWallpaperSelection", id="manual", onlyIfEmpty=True,
                           clientRequestId=uuid.uuid4().hex)
            check(skipped["state"] == "skipped", skipped)
            check(call("selectPack", id="manual", onlyIfEmpty=True)["packId"] != "manual", skipped)

        def poll():
            result = call("wallpaperSelection", clientRequestId=ticket)
            check(result["requestId"] == request["requestId"], result)
            return result if result["state"] != "loading" else None

        done = win.wait_for(poll, name, 20)
        if (("--order-only" in sys.argv[4:] and name == "order" or
             "--submission" in sys.argv[4:] and name == "manual" or
             "--presentation-timeout" in sys.argv[4:] and name == "manual" or
             "--submission-revisions" in sys.argv[4:] and name == "author-submission") and done["state"] == "failed"
                and "No compatible Direct3D 12 graphics adapter" in done.get("error", "")):
            print("Skipping hardware test, no Direct3D 12 hardware adapter", flush=True)
            raise SystemExit(77)
        check(done["state"] == expected and done["packId"] == name, done)
        replay = begin()
        check(replay["state"] == expected and replay["requestId"] == done["requestId"], replay)
        return done

    def crash():
        select("crash")
        log = root / "logs/player.log"
        before = len(log.read_text(encoding="utf-8", errors="replace"))
        reply = call("testPluginEvent", fail=None, type=1, code="KeyA")
        # The actual input path may acknowledge the accepted callback before
        # its process exits. A fast failure can still be returned immediately.
        if reply["ok"]:
            accepted = reply["result"]
            # A legitimate DX12 GPU handoff can defer the callback.
            # Require exactly this queued event; the exit-83 diagnostic below
            # still proves that the crash callback actually ran.
            check(accepted["nativeEventPending"] or
                  (accepted["nativeRenderPending"] and accepted["nativeDeferredInputs"] == 1), reply)
        else:
            check("83" in reply["error"], reply)
        def reported():
            lines = log.read_text(encoding="utf-8", errors="replace")[before:].splitlines()
            return any("worker-failure pack=crash" in line and "exited (83)" in line for line in lines)
        win.wait_for(reported, "worker callback exit 83 diagnostic", 3)

    def recovering():
        status = call()
        return status if status["restoringWallpaper"] else None

    def restored():
        status = call()
        return status if (status["packId"] == "previous" and status["nativeWorkerPid"]
                          and status["outputReady"] and not status["restoringWallpaper"]) else None

    def check_saved(name):
        doc = json.loads(saved.read_text(encoding="utf-8"))
        check(doc["packId"] == name, doc)

    def restart(legacy_appearance=False):
        nonlocal proc
        call("stop")
        check(win.wait_for_process(proc, 5) == 0, "player shutdown failed")
        if legacy_appearance:
            config = json.loads(saved.read_text(encoding="utf-8"))
            config.update(effectBrightness=0.75, effectScale=0.5)
            saved.write_text(json.dumps(config), encoding="utf-8")
        prev = proc
        proc = launch()
        win.close(prev.thread)
        win.close(prev.handle)

    try:
        if "--versions" in sys.argv[4:]:
            exercise_versions(root, call, select, restart)
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "versioned player shutdown failed")
            return
        status = call("testMonitor", device="A", width=640, height=360)
        check(status["headless"] and status["monitorConnected"] and not status["rawInputRegistered"], status)
        if "--dispatch-timeout" in sys.argv[4:]:
            # Hold only our private child's otherwise idle window thread.
            # The pipe thread must retire the undelivered pause before the
            # normal six-second response deadline, without applying it later.
            import threading
            check(not status["paused"] and status["playerPid"] == proc.pid, status)
            primary = ctypes.c_void_p(proc.thread)
            release = threading.Event()
            def watchdog():
                release.wait(7)
                ctypes.windll.kernel32.ResumeThread(primary)
            timer = threading.Thread(target=watchdog)
            time.sleep(.1)
            check(ctypes.windll.kernel32.SuspendThread(primary) == 0, "hold private window")
            timer.start()
            try:
                reply = call("pause", fail=True, write_delay=1.15)
                check(reply.get("notDispatched") is True, reply)
            finally:
                release.set()
                timer.join()
            check(not call()["paused"], "expired command paused playback late")
            check(call("pause")["paused"] and not call("resume")["paused"], "subsequent command lost")
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "timeout player shutdown failed")
            return
        if "--profile-failure" in sys.argv[4:]:
            exercise_profile_failure(root, call, select)
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "profile failure player shutdown failed")
            return
        if "--settings-ticket-recovery" in sys.argv[4:]:
            name = "legacy-slow-settings"
            choose_fixture_mode(call, name)
            active = call("selectPack", id=name)
            pid = active["nativeWorkerPid"]
            profile_file = state / "wallpaper-settings" / (name + ".json")
            schema_file = packs / name / "settings.json"

            def terminal(ticket, expected):
                result = win.wait_for(lambda: (r if (r := call("packSettingsRequest",
                        clientSettingsRequestId=ticket))["state"] != "pending" else None), "recovery ticket", 4)
                check(result["state"] == expected, result)
                return result

            def set_gain_two():
                current = call("getPackSettings", id=name)
                ticket = uuid.uuid4().hex
                result = call("setPackSettings", id=name, values={"gain": 2}, expectedRevision=current["revision"],
                              clientSettingsRequestId=ticket)
                check(result["state"] == "pending", result)
                return terminal(ticket, "ready")

            def damage(marker, label):
                schema = json.loads(schema_file.read_text(encoding="utf-8"))
                schema["groups"][0]["controls"][0]["label"] = label
                schema_file.write_text(json.dumps(schema), encoding="utf-8")
                profile_file.write_bytes(marker)
                call("getPackSettings", id=name, fail=True)

            saved = set_gain_two()
            first = b"{damaged profile one"
            damage(first, "Gain recovery marker one")
            ticket = uuid.uuid4().hex
            receipt = call("resetPackSettings", id=name, clientSettingsRequestId=ticket)
            check(receipt["state"] == "pending", receipt)
            restored = terminal(ticket, "ready")
            check(restored["bundle"]["values"] == {"gain": 1} and call()["nativeWorkerPid"] == pid, restored)
            check(any(p.read_bytes() == first for p in profile_file.parent.glob(profile_file.name + ".before-recovery-*.json")),
                  "damaged profile backup lost")

            saved = set_gain_two()
            second = b"{damaged profile two"
            damage(second, "Gain recovery marker two different length")
            ticket = uuid.uuid4().hex
            receipt = call("resetPackSettings", id=name, clientSettingsRequestId=ticket)
            check(receipt["state"] == "pending", receipt)
            changed = b"{changed after recovery request"
            profile_file.write_bytes(changed)
            failed = terminal(ticket, "failed")
            check("changed after recovery" in failed["error"] and profile_file.read_bytes() == changed and
                  not failed.get("persisted", False) and call()["nativeWorkerPid"] == pid and
                  call()["packSettingsRevision"] == saved["bundle"]["revision"], failed)
            check(any(p.read_bytes() == second for p in profile_file.parent.glob(profile_file.name + ".before-recovery-*.json")),
                  "recovery backup was overwritten")
            # A schema change after accepting a damaged-profile reset must
            # invalidate the candidate even when the exact backup still matches.
            ticket = uuid.uuid4().hex
            check(call("resetPackSettings", id=name, clientSettingsRequestId=ticket)["state"] == "pending", call())
            schema = json.loads(schema_file.read_text(encoding="utf-8"))
            schema["groups"][0]["controls"][0]["label"] = "Gain schema changed after recovery began"
            schema_file.write_text(json.dumps(schema), encoding="utf-8")
            rejected = terminal(ticket, "failed")
            check("schema changed" in rejected["error"] and profile_file.read_bytes() == changed and
                  any(p.read_bytes() == changed for p in profile_file.parent.glob(profile_file.name + ".before-recovery-*.json")), rejected)
            check(call()["nativeWorkerPid"] == pid and call()["packSettingsRevision"] == saved["bundle"]["revision"], call())
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "recovery fixture shutdown failed")
            print("Ticketed active damaged-profile reset, backup integrity, changed-file rollback passed", flush=True)
            return
        if "--settings-ticket-negatives" in sys.argv[4:]:
            name = "legacy-slow-settings"
            choose_fixture_mode(call, name)
            active = call("selectPack", id=name)
            pid = active["nativeWorkerPid"]
            check(pid and not active["headlessHardware"] and not active["rawInputRegistered"], active)
            profile_file = state / "wallpaper-settings" / (name + ".json")
            initial = call("getPackSettings", id=name)
            initial_bytes = profile_file.read_bytes()

            def begin(action, ticket, **request):
                response = win.wait_for(lambda: (r if (r := call(action, clientSettingsRequestId=ticket,
                                  **request))["state"] != "busy" else None), "start settings ticket", 3)
                check(response["state"] in ("pending", "ready", "failed"), response)
                return response

            def receipt(ticket, expected):
                result = win.wait_for(lambda: (r if (r := call("packSettingsRequest",
                   clientSettingsRequestId=ticket))["state"] != "pending" else None), "terminal settings ticket", 4)
                check(result["state"] == expected and result["clientSettingsRequestId"] == ticket, result)
                return result

            def colors():
                call("testFrame")
                return read_test_pixels(state / "test-frame.png", ((160, 90), (480, 270)))

            check(call("packSettingsRequest", clientSettingsRequestId=uuid.uuid4().hex)["state"] == "unknown", call())
            call("packSettingsRequest", clientSettingsRequestId="invalid", fail=True)
            preview_ticket = uuid.uuid4().hex
            preview_request = dict(id=name, values={"gain": 2}, expectedRevision=initial["revision"], compactReply=True)
            pending = begin("previewPackSettings", preview_ticket, **preview_request)
            check(pending["state"] == "pending", pending)
            other_ticket = uuid.uuid4().hex
            busy = call("setPackSettings", id=name, values={"gain": 1}, expectedRevision=initial["revision"],
                        clientSettingsRequestId=other_ticket)
            check(busy["state"] == "busy" and call("packSettingsRequest", clientSettingsRequestId=other_ticket)["state"] == "unknown", busy)
            collision = call("previewPackSettings", id=name, values={"gain": 1}, expectedRevision=initial["revision"],
                             compactReply=True, clientSettingsRequestId=preview_ticket, fail=True)
            check("already assigned" in collision["error"], collision)
            done = receipt(preview_ticket, "ready")
            check(done["bundle"] == {"packId": name, "revision": initial["revision"] + 1} and profile_file.read_bytes() == initial_bytes, done)
            red = win.wait_for(lambda: next((c for c in (colors(),) if all((x & 0xFFFFFF) == 0xFF8000 for x in c)), None), "preview red pixels", 3)
            restore_ticket = uuid.uuid4().hex
            check(begin("getPackSettings", restore_ticket, id=name)["state"] == "pending", call())
            restored = receipt(restore_ticket, "ready")
            check(restored["bundle"]["values"] == {"gain": 1} and restored["bundle"]["revision"] == initial["revision"], restored)
            green = win.wait_for(lambda: next((c for c in (colors(),) if all((x & 0xFFFFFF) == 0x008000 for x in c)), None), "restored green pixels", 3)
            check(profile_file.read_bytes() == initial_bytes and red != green, "preview persisted or failed to restore")
            # Outlive both the 16 detailed receipts and the old 256-ID ring.
            for _ in range(273):
                check(begin("getPackSettings", uuid.uuid4().hex, id=name)["state"] == "ready", call())
            expired = call("previewPackSettings", clientSettingsRequestId=preview_ticket, **preview_request)
            check(expired["state"] == "unknown" and colors() == green, "expired receipt replay executed a preview")
            # The same ID is still fresh in the independent selection domain.
            skipped = call("beginWallpaperSelection", id=name, onlyIfEmpty=True, clientRequestId=preview_ticket)
            check(skipped["state"] == "skipped", skipped)
            check(call("packSettingsRequest", clientSettingsRequestId=preview_ticket) == expired, skipped)
            check(call("wallpaperSelection", clientRequestId=preview_ticket) == skipped, skipped)

            # Deny replacement of the existing profile file, not read access.
            # The worker will ACK gain=2, but host commit must fail and ACK the
            # reverse gain=1 callback before releasing the queued mailbox.
            kernel = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
                                           ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p]
            kernel.CreateFileW.restype = ctypes.c_void_p
            kernel.CloseHandle.argtypes = [ctypes.c_void_p]
            lock = kernel.CreateFileW(str(profile_file), 0x80000000, 1, None, 3, 0, None)
            check(lock not in (None, ctypes.c_void_p(-1).value), ctypes.get_last_error())
            try:
                failed_ticket = uuid.uuid4().hex
                check(begin("setPackSettings", failed_ticket, id=name, values={"gain": 2},
                            expectedRevision=initial["revision"])["state"] == "pending", call())
                failed = receipt(failed_ticket, "failed")
                check(not failed.get("persisted", False), failed)
            finally:
                kernel.CloseHandle(lock)
            check(profile_file.read_bytes() == initial_bytes and call()["nativeWorkerPid"] == pid, failed)
            check(colors() == green and call()["packSettingsRevision"] == initial["revision"], "settings rollback leaked candidate")

            # An acknowledged request with a lost client response still has one
            # terminal receipt: the client does not need to replay the write.
            save_ticket = uuid.uuid4().hex
            save = dict(action="setPackSettings", id=name, values={"gain": 2}, expectedRevision=initial["revision"],
                        clientSettingsRequestId=save_ticket, expectedPlayerPid=proc.pid, expectedRuntimeRoot=str(root))
            until = time.perf_counter() + 3
            while True:
                try:
                    lost = endpoint.open("r+b", buffering=0)
                    break
                except OSError:
                    if time.perf_counter() >= until:
                        raise
                    time.sleep(.005)
            lost.write(json.dumps(save).encode() + b"\n")
            # Let the private player accept the ticket, then close without reading ACK.
            time.sleep(.03)
            lost.close()
            check(call("packSettingsRequest", clientSettingsRequestId=save_ticket)["state"] == "pending", "fixture did not lose pending ACK")
            queued = call("testPluginEvent", type=1, code="KeyCheck")
            check(queued["nativeDeferredInputs"], queued)
            saved = receipt(save_ticket, "ready")
            check(saved["bundle"]["values"] == {"gain": 2} and saved["bundle"]["revision"] == initial["revision"] + 1, saved)
            win.wait_for(lambda: not call()["nativeDeferredInputs"], "ordered key after settings ACK", 2)
            check(call()["nativeWorkerPid"] == pid, "queued key overtook settings")
            win.wait_for(lambda: colors() == red, "settings frame after queued key", 3)
            reset_ticket = uuid.uuid4().hex
            check(begin("resetPackSettings", reset_ticket, id=name, expectedRevision=saved["bundle"]["revision"])["state"] == "pending", call())
            reset = receipt(reset_ticket, "ready")
            check(reset["bundle"]["values"] == {"gain": 1}, reset)
            # An external valid profile edit made while the worker is frozen
            # must not be overwritten by the old in-memory candidate.
            external_ticket = uuid.uuid4().hex
            check(begin("setPackSettings", external_ticket, id=name, values={"gain": 2},
                        expectedRevision=reset["bundle"]["revision"])["state"] == "pending", call())
            external = json.dumps(dict(version=1, revision=reset["bundle"]["revision"] + 5, values={"gain": 1})).encode()
            profile_file.write_bytes(external)
            changed = receipt(external_ticket, "failed")
            check("settings changed" in changed["error"] and profile_file.read_bytes() == external, changed)
            refreshed = begin("getPackSettings", uuid.uuid4().hex, id=name)
            check(refreshed["state"] == "ready" and refreshed["bundle"]["revision"] == json.loads(external)["revision"], refreshed)
            reset = refreshed
            baseline = profile_file.read_bytes()

            # A switch to another worker invalidates pending work, even if the
            # old worker's late response arrives while the replacement starts.
            retired_ticket = uuid.uuid4().hex
            check(begin("setPackSettings", retired_ticket, id=name, values={"gain": 2},
                        expectedRevision=reset["bundle"]["revision"])["state"] == "pending", call())
            choose_fixture_mode(call, "legacy")
            replacement = call("selectPack", id="legacy")
            check(replacement["packId"] == "legacy" and replacement["nativeWorkerPid"] not in (0, pid), replacement)
            receipt(retired_ticket, "cancelled")
            check(profile_file.read_bytes() == baseline, "retired ticket saved old scene")
            choose_fixture_mode(call, name)
            call("selectPack", id=name)
            check(call("getPackSettings", id=name)["values"] == {"gain": 1}, "retired candidate resurrected")

            stalled_name = "legacy-stall-settings"
            choose_fixture_mode(call, stalled_name)
            stalled = call("selectPack", id=stalled_name)
            stalled_file = state / "wallpaper-settings" / (stalled_name + ".json")
            stalled_bytes = stalled_file.read_bytes()
            stalled_profile = call("getPackSettings", id=stalled_name)
            stalled_ticket = uuid.uuid4().hex
            check(begin("setPackSettings", stalled_ticket, id=stalled_name, values={"gain": 2},
                        expectedRevision=stalled_profile["revision"])["state"] == "pending", call())
            started = time.perf_counter()
            check(call()["packSettingsPending"] and time.perf_counter() - started < .12, "timeout blocked status")
            failed = receipt(stalled_ticket, "failed")
            check("operation=Event" in failed["error"] and "last_phase=PluginEvent" in failed["error"] and
                  stalled_file.read_bytes() == stalled_bytes, failed)
            check(call()["nativeWorkerPid"] != stalled["nativeWorkerPid"], "timed-out worker remained active")
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "negative settings ticket shutdown failed")
            print("Settings preview/restore, busy/collision, disk rollback, lost ACK, ordered input, reset, retirement and timeout passed", flush=True)
            return
        if "--settings-ticket" in sys.argv[4:]:
            name = "legacy-slow-settings"
            choose_fixture_mode(call, name)
            active = call("selectPack", id=name)
            check(active["renderer"] == "D3D11/NativePlugin" and active["nativeWorkerPid"]
                  and not active["headlessHardware"] and not active["rawInputRegistered"], active)
            bundle = call("getPackSettings", id=name)
            ticket = uuid.uuid4().hex
            request = dict(id=name, values={"gain": 2}, expectedRevision=bundle["revision"],
                           clientSettingsRequestId=ticket)
            started = time.perf_counter()
            pending = call("setPackSettings", **request)
            elapsed = (time.perf_counter() - started) * 1000
            check(pending.get("state") == "pending" and elapsed < 120,
                  ("slow settings must accept a ticket without waiting for callback", elapsed, pending))
            check(pending.get("clientSettingsRequestId") == ticket, pending)
            status_started = time.perf_counter()
            current = call()
            status_ms = (time.perf_counter() - status_started) * 1000
            check(status_ms < 120 and current["packSettingsRevision"] == bundle["revision"], current)
            pause_started = time.perf_counter()
            paused = call("pause")
            pause_ms = (time.perf_counter() - pause_started) * 1000
            check(paused["paused"] and pause_ms < 120, paused)
            frames = paused["framesRendered"]

            def terminal():
                receipt = call("packSettingsRequest", clientSettingsRequestId=ticket)
                return receipt if receipt["state"] != "pending" else None

            ready = win.wait_for(terminal, "settings transaction ACK", 3)
            check(ready["state"] == "ready" and ready["bundle"]["values"] == {"gain": 2}
                  and ready["bundle"]["revision"] == bundle["revision"] + 1, ready)
            current = call()
            check(current["framesRendered"] == frames and current["nativeWorkerPid"] == active["nativeWorkerPid"], current)
            check(call("setPackSettings", **request) == ready, "ticket replay changed receipt")
            fresh = call("getPackSettings", id=name)
            check(fresh["values"] == {"gain": 2} and fresh["revision"] == ready["bundle"]["revision"], fresh)
            win.wait_for(lambda: not call()["nativeDeferredInputs"] and not call()["nativeEventPending"],
                         "paused settings callbacks", 3)
            time.sleep(.10)
            check(call()["framesRendered"] == frames, "late settings ACK advanced a paused scene")
            # A later, deliberate edit while paused must repaint exactly once.
            paused_edit = uuid.uuid4().hex
            edit = call("setPackSettings", id=name, values={"gain": 1}, expectedRevision=fresh["revision"],
                        clientSettingsRequestId=paused_edit)
            check(edit["state"] == "pending", edit)
            win.wait_for(lambda: call("packSettingsRequest", clientSettingsRequestId=paused_edit)["state"] == "ready",
                         "explicit paused edit", 3)
            win.wait_for(lambda: call()["framesRendered"] == frames + 1, "paused repaint", 3)
            time.sleep(.10)
            check(call()["framesRendered"] == frames + 1 and call()["paused"], "paused repaint kept animating")
            fresh = call("getPackSettings", id=name)
            call("resume")
            win.wait_for(lambda: not call()["nativeDeferredInputs"] and not call()["nativeEventPending"], "resume callbacks", 2)
            # A stop may retire a callback in flight. It must never persist that candidate.
            second = uuid.uuid4().hex
            start = time.perf_counter()
            reply = call("setPackSettings", id=name, values={"gain": 2}, expectedRevision=fresh["revision"],
                         clientSettingsRequestId=second)
            check(reply["state"] == "pending" and (time.perf_counter() - start) < .12, reply)
            stop_started = time.perf_counter()
            call("stop")
            stop_ms = (time.perf_counter() - stop_started) * 1000
            check(stop_ms < 120 and win.wait_for_process(proc, 5) == 0, stop_ms)
            saved = json.loads((state / "wallpaper-settings" / (name + ".json")).read_text(encoding="utf-8"))
            check(saved["values"] == {"gain": 1} and saved["revision"] == fresh["revision"], saved)
            print(f"Settings ticket accepted {elapsed:.2f}ms, status {status_ms:.2f}ms, pause {pause_ms:.2f}ms, stop {stop_ms:.2f}ms", flush=True)
            return
        if "--hit-test-only" in sys.argv[4:]:
            choose_fixture_mode(call, "legacy-slow-hit")
            check(call("selectPack", id="legacy-slow-hit")["packId"] == "legacy-slow-hit", call())
            original = call()
            check(original["renderer"] == "D3D11/NativePlugin" and original["nativeWorkerPid"]
                  and not original["headlessHardware"] and not original["rawInputRegistered"], original)

            def hit(x):
                return call("testPluginHitTest", x=x, y=.5)

            def fast_true():
                r = hit(.4)
                return r if r["hit"] else None

            def pixels():
                call("testFrame")
                return read_test_pixels(state / "test-frame.png", ((160, 90), (480, 270)))

            delays = []

            def slow_false():
                until = time.perf_counter() + 2
                while time.perf_counter() < until:
                    start = time.perf_counter()
                    result = hit(.2)
                    elapsed = time.perf_counter() - start
                    check(elapsed < .12, f"Slow HitTest blocked player for {elapsed * 1000:.2f}ms")
                    check(not result["hit"], "Slow positive HitTest captured the cursor")
                    if result.get("nativeHitTestPending"):
                        delays.append(elapsed)
                        print(f"Slow hit test failed open in {elapsed * 1000:.2f}ms", flush=True)
                        return result
                    time.sleep(.005)
                raise AssertionError("No delayed HitTest was accepted")

            win.wait_for(fast_true, "fast positive hit", 3)
            check(not hit(.75)["hit"], "Fast negative hit captured a point")
            idle_pixels = pixels()
            pending = slow_false()
            check(pending["nativeWorkerPid"] == original["nativeWorkerPid"], pending)
            for _ in range(5):
                before = time.perf_counter()
                status = call()
                delays.append(time.perf_counter() - before)
                check(status["nativeHitTestPending"] and delays[-1] < .12, status)
                check(not hit(.75)["hit"], "A pending positive hit captured the wrong point")
            deferred = call("testPluginEvent", type=1, code="KeyA")
            check(deferred["nativeHitTestPending"] and deferred["nativeDeferredInputs"], deferred)
            win.wait_for(lambda: not call()["nativeHitTestPending"] and not call()["nativeDeferredInputs"],
                         "hit-test reply discarded and queued key drained", 3)
            win.wait_for(lambda: pixels() != idle_pixels, "queued key changed output", 3)
            check(not hit(.75)["hit"], "Late positive hit escaped to another point")
            win.wait_for(fast_true, "fast positive after delayed hit", 3)
            call("testPluginEvent", type=2, code="KeyA")
            win.wait_for(lambda: pixels() == idle_pixels, "queued key release restored output", 3)

            win.wait_for(lambda: not call()["nativeRenderPending"], "ready for another hit", 2)
            slow_false()
            choose_fixture_mode(call, "legacy-stall-hit")
            check(call("selectPack", id="legacy-stall-hit")["packId"] == "legacy-stall-hit", call())
            stall = call()
            check(stall["nativeWorkerPid"] != original["nativeWorkerPid"] and not stall["nativeHitTestPending"], stall)
            check(not hit(.75)["hit"], "Retired hit leaked to replacement")
            win.wait_for(fast_true, "replacement hit works", 3)
            slow_false()
            fallback = win.wait_for(lambda: (s if (s := call())["packId"] == "legacy-slow-hit"
                                                and s["nativeWorkerPid"] not in (0, stall["nativeWorkerPid"])
                                                and s["outputReady"] else None),
                                     "HitTest timeout fallback", 5)
            check(not fallback["nativeHitTestPending"] and not fallback["nativeDeferredInputs"], fallback)
            win.wait_for(fast_true, "fallback responds to hit", 3)
            slow_false()
            start = time.perf_counter()
            call("stop")
            check(time.perf_counter() - start < .12, "Stop blocked on HitTest")
            check(win.wait_for_process(proc, 5) == 0, "HitTest player shutdown failed")
            observed = sorted(delays)
            p95 = observed[(95 * len(observed) + 99) // 100 - 1] * 1000
            check(p95 <= 60 and observed[-1] < .12, (p95, observed[-1]))
            print(f"HitTest {len(observed)} calls: p95 {p95:.2f}ms, max {observed[-1]*1000:.2f}ms", flush=True)
            print("HitTest fail-open, fast results, deferred key, stale reply isolation, timeout and stop passed", flush=True)
            return
        if "--dx11-render-only" in sys.argv[4:]:
            choose_fixture_mode(call, "legacy-short")
            check(call("selectPack", id="legacy-short")["packId"] == "legacy-short", call())
            original = call()
            check(original["renderer"] == "D3D11/NativePlugin" and original["nativeWorkerPid"], original)

            def pixels():
                call("testFrame")
                return read_test_pixels(state / "test-frame.png", ((160, 90), (480, 270)))

            status_delays = []

            def observe():
                before = time.perf_counter()
                status = call()
                elapsed = time.perf_counter() - before
                status_delays.append(elapsed)
                check(elapsed < .12, f"Slow DX11 Render blocked Status IPC for {elapsed * 1000:.2f}ms")
                return status

            def begin_slow():
                call("testPluginEvent", type=1, code="KeyA")
                time.sleep(.035)
                started = time.perf_counter()
                while True:
                    status = observe()
                    if status["nativeRenderPending"]:
                        for _ in range(5):
                            check(observe()["nativeRenderPending"], "Delayed frame ended prematurely")
                            time.sleep(.005)
                        print(f"Slow DX11 Render pending, last Status replied in {status_delays[-1] * 1000:.2f}ms", flush=True)
                        return status
                    check(time.perf_counter() - started < .4, status)
                    time.sleep(.015)

            idle_pixels = pixels()
            check(not original["headlessHardware"] and not original["rawInputRegistered"], original)
            check(all(color & 0xFFFFFF == 0x008000 for color in idle_pixels), idle_pixels)
            pending = begin_slow()
            check(pending["nativeWorkerPid"] == original["nativeWorkerPid"], pending)
            start = time.perf_counter()
            paused = call("pause")
            check(paused["paused"] and paused["nativeRenderPending"] and time.perf_counter() - start < .12, paused)
            frames = paused["framesRendered"]
            win.wait_for(lambda: not call()["nativeRenderPending"] and not call()["nativeDeferredInputs"],
                         "discard paused DX11 frame and drain input", 3)
            check(call()["framesRendered"] == frames and pixels() == idle_pixels, "Discard changed output")
            check(call()["nativeWorkerPid"] == original["nativeWorkerPid"], "Discard lost the worker")
            call("resume")
            win.wait_for(lambda: not call()["nativeDeferredInputs"], "resume same DX11 scene", 2)
            begin_slow()
            win.wait_for(lambda: pixels() != idle_pixels, "DX11 keyed pixels", 3)
            call("testPluginEvent", type=2, code="KeyA")
            win.wait_for(lambda: pixels() == idle_pixels, "DX11 release restored pixels", 3)

            begin_slow()
            choose_fixture_mode(call, "legacy-stall")
            check(call("selectPack", id="legacy-stall")["packId"] == "legacy-stall", call())
            first_stall = call()["nativeWorkerPid"]
            check(first_stall and first_stall != original["nativeWorkerPid"] and pixels() == idle_pixels, call())
            begin_slow()
            recovered = win.wait_for(lambda: (s if (s := call())["packId"] == "legacy-short" and s["outputReady"]
                                               and s["nativeWorkerPid"] not in (0, first_stall) else None),
                                     "DX11 Render timeout fallback to previous wallpaper", 8)
            check(not recovered["nativeDeferredInputs"], recovered)

            begin_slow()
            start = time.perf_counter()
            call("stop")
            check(time.perf_counter() - start < .12, "Stop blocked on DX11 Render")
            check(win.wait_for_process(proc, 5) == 0, "DX11 player shutdown failed")
            observed = sorted(status_delays)
            p95 = observed[(95 * len(observed) + 99) // 100 - 1] * 1000
            check(p95 <= 60, f"DX11 pending Status p95 {p95:.2f}ms exceeded 60ms")
            print(f"DX11 Status {len(observed)} samples: p95 {p95:.2f}ms, max {observed[-1]*1000:.2f}ms", flush=True)
            print("DX11 Render discard, resume, release, retirement, timeout and stop passed", flush=True)
            return
        if "--first-frame-failure" in sys.argv[4:]:
            exercise_first_frame_failure(root, call, select)
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "first-frame failure player shutdown failed")
            return
        if "--shared-render-only" in sys.argv[4:]:
            select("manual")
            select("lazy")
            original = call()
            check(original["dx12Presentation"] == "shared-copy" and not original["headlessHardware"], original)
            call("testPluginEvent", type=1, code="KeyA")
            time.sleep(.035)
            started = time.perf_counter()
            while True:
                before = time.perf_counter()
                status = call()
                elapsed = time.perf_counter() - before
                check(elapsed < .12, f"Slow shared Render blocked Status IPC for {elapsed * 1000:.2f}ms")
                if status["nativeRenderPending"] and not status["nativeDeferredInputs"]:
                    break
                check(time.perf_counter() - started < .4, status)
                time.sleep(.015)
            check(status["nativeWorkerPid"] == original["nativeWorkerPid"], status)
            print(f"Slow shared Render pending, Status replied in {elapsed * 1000:.2f}ms", flush=True)
            # Release belongs to the old frame until its reply or timeout;
            # a rebuilt worker must never receive it.
            released = call("testPluginEvent", type=2, code="KeyA")
            check(released["nativeDeferredInputs"] and released["nativeRenderPending"], released)
            recovered = win.wait_for(lambda: (s if (s := call())["packId"] == "lazy" and s["outputReady"]
                                               and s["nativeWorkerPid"] != original["nativeWorkerPid"] else None),
                                     "shared Render timeout recovery", 8)
            check(not recovered["nativeDeferredInputs"], recovered)
            # A slow but valid shared frame must return its handoff on pause
            # without presenting or advancing the visible image. Then the
            # same worker can render again, proving the handoff was returned.
            select("short-render")
            def pending_frame():
                status = call()
                # A normal GPU handoff can now be pending too. Do not
                # mistake that frame for the keyed frame whose callback is
                # still waiting in the input queue.
                return status if status["nativeRenderPending"] and not status["nativeDeferredInputs"] else None
            def pixels():
                call("testFrame")
                return read_test_pixels(state / "test-frame.png", ((160, 90), (480, 270)))
            idle_pixels = pixels()
            before = call()
            call("testPluginEvent", type=1, code="KeyA", x=.25, y=.25)
            win.wait_for(pending_frame, "valid slow shared frame", 1)
            started = time.monotonic()
            paused = call("pause")
            check(paused["nativeRenderPending"] and paused["paused"] and time.monotonic() - started < .12, paused)
            frames = paused["framesRendered"]
            win.wait_for(lambda: not call()["nativeRenderPending"] and not call()["nativeDeferredInputs"],
                         "discard paused shared frame and drain callbacks", 3)
            check(call()["framesRendered"] == frames and pixels() == idle_pixels, "Discard changed visible output")
            check(call()["nativeWorkerPid"] == before["nativeWorkerPid"], "Discard lost the worker")
            call("resume")
            win.wait_for(lambda: not call()["nativeDeferredInputs"], "resume shared scene", 2)
            call("testPluginEvent", type=1, code="KeyA", x=.25, y=.25)
            def changed():
                now = pixels()
                return now if now[0] != idle_pixels[0] and now[1] == idle_pixels[1] else None
            red = win.wait_for(changed, "shared frame key-local pixel", 3)
            check(red[0] & 0xFFFFFF == 0xFF0000, red)
            call("testPluginEvent", type=2, code="KeyA", x=.25, y=.25)
            win.wait_for(lambda: pixels() == idle_pixels, "shared key release restored pixels", 3)
            profile = call("getPackSettings", id="short-render")
            saved = call("setPackSettings", id="short-render", values={"gain": 2},
                         expectedRevision=profile["revision"])
            select("short-render")  # fresh fixture callback history, same profile
            call("testPluginEvent", type=1, code="KeyA", x=.25, y=.25)
            win.wait_for(pending_frame, "shared frame before settings patch", 1)
            call("testPluginEvent", type=2, code="KeyP")
            queued = call("testPluginEvent", type=2, code="KeyA")
            check(queued["nativeDeferredInputs"] == 2, queued)
            win.wait_for(lambda: not call()["nativeDeferredInputs"] and not call()["nativeRenderPending"],
                         "shared input patch and release", 3)
            patched = call("getPackSettings", id="short-render")
            check(patched["values"] == {"gain": 1} and patched["revision"] == saved["revision"] + 1, patched)
            call("testPluginEvent", type=5, code="down up settings up")
            win.wait_for(lambda: not call()["nativeDeferredInputs"], "shared callback order", 2)
            abandoned_worker = call()["nativeWorkerPid"]
            check(abandoned_worker and call()["packId"] == "short-render", call())
            # Replace an outstanding shared frame. The new scene is never
            # allowed to finish/copy or apply callbacks from the old owner.
            call("testPluginEvent", type=1, code="KeyA", x=.25, y=.25)
            win.wait_for(pending_frame, "shared frame before replacement", 1)
            choose_fixture_mode(call, "legacy")
            check(call("selectPack", id="legacy")["packId"] == "legacy", call())
            select("short-render")
            check(call()["nativeWorkerPid"] != abandoned_worker and pixels() == idle_pixels,
                  "Retired shared frame changed the new scene")
            call("testPluginEvent", type=1, code="KeyB", x=.25, y=.25)
            win.wait_for(pending_frame, "shared frame before stop", 1)
            started = time.monotonic()
            call("stop")
            check(time.monotonic() - started < .12, "Stop blocked on shared Render")
            check(win.wait_for_process(proc, 5) == 0, "shared-render player shutdown failed")
            print("Shared Render timeout, discard, key-local pixels, retirement and stop passed", flush=True)
            return
        if "--slow-event-only" in sys.argv[4:]:
            select("manual")
            select("event-timeout")
            old_worker = call()["nativeWorkerPid"]
            original_timeout = call("getPackSettings", id="event-timeout")
            started = time.monotonic()
            call("testPluginEvent", type=1, code="KeyA")
            check(time.monotonic() - started < .12, "Timed-out input blocked IPC")
            # An unacknowledged Event is never allowed to satisfy a later
            # operation or apply its patch to the recovered scene.
            recovered = win.wait_for(lambda: (s if (s := call())["packId"] == "manual"
                                               and s["nativeWorkerPid"] else None), "event timeout fallback", 5)
            check(recovered["nativeWorkerPid"] != old_worker, recovered)
            check(call("getPackSettings", id="event-timeout") == original_timeout, "Timed-out Event committed a patch")
            select("slow-event")
            original = call("getPackSettings", id="slow-event")
            # Retire a pending patch across A -> B -> A, with exactly the
            # same pack and profile IDs but a different worker instance.
            def wait_event_started(accepted):
                if not accepted["nativeEventPending"]:
                    check(accepted["nativeRenderPending"] and accepted["nativeDeferredInputs"] == 1, accepted)
                    accepted = win.wait_for(lambda: (s if (s := call())["nativeEventPending"] else None),
                                            "queued input dispatched after GPU handoff", 1)
                check(accepted["nativeEventPending"] and not accepted["nativeRenderPending"]
                      and accepted["nativeDeferredInputs"] == 1, accepted)
                return accepted

            old_worker = call()["nativeWorkerPid"]
            abandoned = wait_event_started(call("testPluginEvent", type=1, code="KeyA"))
            choose_fixture_mode(call, "legacy")
            check(call("selectPack", id="legacy")["packId"] == "legacy", call())
            select("slow-event")
            check(call()["nativeWorkerPid"] != old_worker, "Old event owner was reused")
            check(call("getPackSettings", id="slow-event") == original, "Retired event patch escaped its owner")
            started = time.monotonic()
            accepted = call("testPluginEvent", type=1, code="KeyA")
            elapsed = time.monotonic() - started
            check(elapsed < .12, f"Slow input blocked the player IPC for {elapsed:.3f}s")
            wait_event_started(accepted)
            # The key event is still in flight. Status and the following
            # release must be served without waiting 180 ms for the callback.
            check(call()["nativeEventPending"], "Status was not served while Event was pending")
            queued = call("testPluginEvent", type=2, code="KeyA")
            check(queued["nativeEventPending"] and queued["nativeDeferredInputs"] == 2, queued)
            check(time.monotonic() - started < .16, "IPC blocked by outstanding input callback")
            win.wait_for(lambda: not call()["nativeEventPending"] and not call()["nativeDeferredInputs"],
                         "slow input and release", 3)
            current = call("getPackSettings", id="slow-event")
            check(current["values"] == {"gain": 2} and current["revision"] == original["revision"] + 1, current)
            call("testPluginEvent", type=5, code="down settings up")
            win.wait_for(lambda: not call()["nativeEventPending"], "release order check", 3)
            check(call()["packId"] == "slow-event" and call()["nativeWorkerPid"], call())
            # The next event must visibly affect only its mapped position, not
            # just advance a frame counter. Measure visible latency separately.
            def pixels():
                call("testFrame")
                return read_test_pixels(state / "test-frame.png", ((160, 90), (480, 270)))
            idle_pixels = pixels()
            visible_start = time.monotonic()
            call("testPluginEvent", type=1, code="KeyB", x=.25, y=.25)
            def changed():
                now = pixels()
                return now if now[0] != idle_pixels[0] and now[1] == idle_pixels[1] else None
            key_pixels = win.wait_for(changed, "key-local rendered pixel", 3)
            visible_elapsed = time.monotonic() - visible_start
            check(key_pixels[0] & 0xFFFFFF == 0xFF0000, (idle_pixels, key_pixels))
            call("testPluginEvent", type=2, code="KeyB", x=.25, y=.25)
            win.wait_for(lambda: pixels() == idle_pixels, "key-local release restored pixels", 3)
            print(f"Slow input key-local pixel changed in {visible_elapsed:.3f}s", flush=True)
            # Pausing must not wait for an in-flight Event or present a new
            # frame merely to receive its reply.
            wait_event_started(call("testPluginEvent", type=1, code="KeyA"))
            started = time.monotonic()
            paused = call("pause")
            check(paused["paused"] and time.monotonic() - started < .12, paused)
            frames = paused["framesRendered"]
            win.wait_for(lambda: not call()["nativeEventPending"] and not call()["nativeDeferredInputs"],
                         "paused callbacks", 3)
            check(call()["framesRendered"] == frames, "Paused Event polling presented another frame")
            call("resume")
            win.wait_for(lambda: not call()["nativeEventPending"] and not call()["nativeDeferredInputs"],
                         "resume callback", 3)
            wait_event_started(call("testPluginEvent", type=1, code="KeyA"))
            started = time.monotonic()
            call("stop")
            check(time.monotonic() - started < .12, "Stop waited for pending Event")
            check(win.wait_for_process(proc, 5) == 0, "slow event player shutdown failed")
            print(f"Slow input acknowledged in {elapsed:.3f}s; order, pause and stop passed", flush=True)
            return
        if "--presentation-timeout" in sys.argv[4:]:
            from presentation_timeout import exercise_timeout
            try:
                exercise_timeout(call, select, saved, proc, desktop)
            except Exception:
                log = root / "logs/player.log"
                if log.is_file():
                    print("\n".join(log.read_text(encoding="utf-8", errors="replace").splitlines()[-20:]),
                          flush=True)
                raise
            return
        if "--submission-revisions" in sys.argv[4:]:
            from selection_revision import exercise_submission_revisions
            exercise_submission_revisions(root, call, select, restart)
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "submission revision player shutdown failed")
            return
        if "--submission" in sys.argv[4:]:
            # A worker can pass detached validation and still fail the first
            # real submission. Fault only the host output, leaving the device healthy.
            old = select("manual")
            win.wait_for(lambda: call()["framesRendered"] > 0, "initial accepted frame", 5)
            call("testFirstPresent", id="previous", result="fail")
            failed = select("previous", expected="failed")
            check("present failed" in failed["error"], failed)
            restored = win.wait_for(lambda: (s if (s := call())["packId"] == "manual"
                                           and s["outputReady"] else None), "previous output restored", 5)
            check(not restored["paused"], restored)
            check(json.loads(saved.read_text(encoding="utf-8"))["packId"] == "manual", "failed choice saved")
            prior = call("wallpaperSelection", clientRequestId=old["clientRequestId"])
            check(prior["state"] == "ready", prior)
            if old["playback"]["dx12Presentation"] == "host-composition":
                check(restored["nativeWorkerPid"] == old["playback"]["nativeWorkerPid"],
                      "healthy composition worker was restarted")
            # A different renderer has to bind a new output. The legacy
            # caller still needs an error, and A must come back on its own.
            choose_fixture_mode(call, "legacy")
            call("testFirstPresent", id="legacy", result="fail")
            failure = call("selectPack", id="legacy", fail=True)
            check("present failed" in failure["error"], failure)
            returned = win.wait_for(lambda: (s if (s := call())["packId"] == "manual" and s["outputReady"]
                                             and not s["restoringWallpaper"] else None),
                                    "DX12 restoration after DX11 failure", 8)
            check(returned["nativeWorkerPid"] and not returned["paused"], returned)
            check(json.loads(saved.read_text(encoding="utf-8"))["packId"] == "manual", "direct failure saved")
            check(call("wallpaperSelection", clientRequestId=old["clientRequestId"])["state"] == "ready", old)
            # Pausing is a deliberate choice. Allow preparation, but never
            # report a window submission on this isolated desktop.
            call("pause")
            paused = select("previous")
            check(paused["playback"]["paused"] and paused["playback"]["presentation"] == "offscreen", paused)
            check(call("wallpaperSelection", clientRequestId=old["clientRequestId"])["state"] == "cancelled", old)
            call("resume")
            before = call()["framesRendered"]
            call("testPluginEvent", type=1, code="KeyA")
            win.wait_for(lambda: call()["framesRendered"] > before, "actual resumed frame", 5)
            # The first real frame can be busy or occluded even after a
            # successful detached draw. Do not publish that choice to disk.
            def waiting_for_first(name, reason):
                call("testFirstPresent", id=name, result=reason)
                choose_fixture_mode(call, name)
                ticket = uuid.uuid4().hex
                requested = call("beginWallpaperSelection", id=name, clientRequestId=ticket)
                check(requested["state"] == "loading", requested)
                win.wait_for(lambda: call()["packId"] == name, "bound provisional surface", 5)
                for _ in range(3):
                    pending = call("wallpaperSelection", clientRequestId=ticket)
                    check(pending["state"] == "loading", pending)
                check(json.loads(saved.read_text(encoding="utf-8"))["packId"] == "previous", "saved too early")
                return ticket

            ticket = waiting_for_first("legacy", "busy")
            # Old clients without ticket support must not write either
            # provisional or rollback profiles behind the transaction.
            for target in ("legacy", "previous"):
                blocked = call("setPackSettings", id=target, values={}, fail=True)
                check(blocked.get("frameBusy"), blocked)
            cleared = call("selectPack", id="")
            check(not cleared["packId"] and not cleared["restoringWallpaper"], cleared)
            check(call("wallpaperSelection", clientRequestId=ticket)["state"] == "cancelled", ticket)
            select("previous")
            ticket = waiting_for_first("manual", "occluded")
            before = call()
            start = time.monotonic()
            time.sleep(.45)
            pending = call()
            elapsed = time.monotonic() - start
            attempts = pending["dx12PresentStats"]["occluded"] - before["dx12PresentStats"]["occluded"]
            check(pending["framesRendered"] == before["framesRendered"] and pending["restoringWallpaper"], pending)
            print(f"unaccepted occluded attempts={attempts} over {elapsed:.3f}s", flush=True)
            check(0 < attempts <= 2 + elapsed * 10, "Occluded selection spun or stopped checking visibility")
            call("testFirstPresent", result="release")
            win.wait_for(lambda: call("wallpaperSelection", clientRequestId=ticket)["state"] == "ready",
                         "first accepted after occlusion", 5)
            check(json.loads(saved.read_text(encoding="utf-8"))["packId"] == "manual", "accepted choice not saved")
            restart()
            call("testFirstPresent", id="manual", result="busy")
            call("testMonitor", device="A", width=640, height=360)
            win.wait_for(lambda: (s := call())["packId"] == "manual" and s["restoringWallpaper"],
                         "startup before first actual submission", 5)
            lost = call("testMonitor", device="")
            check(lost["deferredWallpaperId"] == "manual", lost)
            call("testFirstPresent", result="release")
            call("testMonitor", device="A", width=640, height=360)
            win.wait_for(lambda: (s := call())["packId"] == "manual" and not s["restoringWallpaper"]
                         and s["framesRendered"] > 0, "startup retried on reconnect", 8)
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "submission player shutdown failed")
            return
        if "--receipt-only" in sys.argv[4:]:
            done = select("manual")
            check(done["playback"].get("presentation") == "offscreen",
                  "An isolated render must be identified as offscreen")
            check(done["playback"]["settingsSaved"] and done["playback"]["revisionSaved"],
                  "Selection and storage outcomes must be reported separately")
            check(call("hide")["presentation"] == "hidden", "hidden frame reported as current")
            call("show")
            ticket = done["clientRequestId"]
            request_id = done["requestId"]
            # Failed direct selection must not revoke the live receipt.
            call("selectPack", id="absent", fail=True)
            check(call("wallpaperSelection", clientRequestId=ticket)["state"] == "ready", done)
            # A valid candidate may still fail inside its worker. The live
            # selection remains authoritative even after allocating a new ID.
            active_worker = call()["nativeWorkerPid"]
            choose_fixture_mode(call, "bad")
            rejected = call("selectPack", id="bad", fail=True)
            check("Render" in rejected["error"], rejected)
            after = call()
            check(after["packId"] == "manual" and after["nativeWorkerPid"] == active_worker, after)
            for receipt in (call("wallpaperSelection", clientRequestId=ticket),
                            call("beginWallpaperSelection", id="manual", clientRequestId=ticket)):
                check(receipt["state"] == "ready" and receipt["requestId"] == request_id, receipt)
                check(receipt["playback"]["nativeWorkerPid"] == active_worker, receipt)
            failed = select("bad", expected="failed")
            check(failed["requestId"] > request_id, failed)
            live = call("wallpaperSelection", clientRequestId=ticket)
            check(live["state"] == "ready" and live["playback"]["nativeWorkerPid"] == active_worker, live)
            # A successful direct switch away and back is a different selection,
            # even though the same pack ID is now displayed.
            choose_fixture_mode(call, "legacy")
            check(call("selectPack", id="legacy")["packId"] == "legacy", call())
            check(call("wallpaperSelection", clientRequestId=ticket)["state"] == "cancelled", ticket)
            choose_fixture_mode(call, "manual")
            check(call("selectPack", id="manual")["packId"] == "manual", call())
            worker = call()["nativeWorkerPid"]
            old = call("wallpaperSelection", clientRequestId=ticket)
            check(old["state"] == "cancelled" and old["requestId"] == request_id, old)
            replay = call("beginWallpaperSelection", id="manual", clientRequestId=ticket)
            check(replay["state"] == "cancelled" and replay["requestId"] == request_id, replay)
            check(call()["nativeWorkerPid"] == worker, "Replaying old receipt changed playback")
            # A fresh request for the same pack still obtains its own receipt.
            fresh = select("manual")
            check(fresh["requestId"] > failed["requestId"], fresh)
            # Clear is also a successful direct selection and a terminal
            # boundary for the ticket, even if the same pack is restored.
            check(call("selectPack", id="")["packId"] == "", call())
            choose_fixture_mode(call, "manual")
            check(call("selectPack", id="manual")["packId"] == "manual", call())
            cleared = call("wallpaperSelection", clientRequestId=fresh["clientRequestId"])
            check(cleared["state"] == "cancelled", cleared)
            # Running out of detailed receipt history must not turn an old
            # client request into a new selection, even for the same pack.
            worker = call()["nativeWorkerPid"]
            for _ in range(40):
                skipped = call("beginWallpaperSelection", id="manual", onlyIfEmpty=True,
                               clientRequestId=uuid.uuid4().hex)
                check(skipped["state"] == "skipped", skipped)
            evicted = call("wallpaperSelection", clientRequestId=ticket)
            check(evicted["state"] == "unknown", evicted)
            stale = call("beginWallpaperSelection", id="manual", clientRequestId=ticket)
            check(stale == evicted, stale)
            check(call()["nativeWorkerPid"] == worker, "Expired receipt changed playback")
            check(select("manual")["requestId"] != request_id, "Fresh ticket was blocked")
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "receipt player shutdown failed")
            print("Selection receipts cannot become ready again after direct switches", flush=True)
            return
        if "--order-only" in sys.argv[4:]:
            exercise_event_order(root, call, select)
            call("stop")
            check(win.wait_for_process(proc, 5) == 0, "event order player shutdown failed")
            return
        if hardware:
            host, = win.matching_windows(win.enum_desktop, desktop,
                                         lambda h: win.text_of(win.window_class, h) == "Action75NativeWindow")

        def lock(locked):
            result = ctypes.c_size_t()
            win.checked(win.send_timeout(host, 0x02B1, 7 if locked else 8, 0, 2, 2000, ctypes.byref(result)))

        # Opt-in key wake must leave other delayed plugins and the idle
        # cadence untouched. Observe the first post-selection frame first.
        for name in ("idle", "interactive"):
            previous = call()["framesRendered"]
            select(name)
            win.wait_for(lambda: call()["framesRendered"] > previous, "initial delayed frame", 3)
            time.sleep(.08)
            for event in (1, 2):
                start = time.monotonic()
                count = call("testPluginEvent", type=event, code="KeyA")["framesRendered"]
                if name in ("interactive", "short-render") or (name == "lazy" and "--shared-render-only" in sys.argv[4:]):
                    win.wait_for(lambda: call()["framesRendered"] > count, "early paced key frame", .6)
                    print(f"{name} type={event} wake={time.monotonic()-start:.3f}s", flush=True)
                    count += 1
                time.sleep(.1)
                check(call()["framesRendered"] == count, name + " ignored its idle delay")

        # Replacing an in-flight manual switch must not publish its old ticket,
        # even when slow staging, a lost reply and another click overlap.
        select("manual")
        original = call()["nativeWorkerPid"]
        slow.touch()
        # Freeze the benign choices before starting the timing/replacement
        # burst; no decision lookup is smuggled into the latency measurement.
        for name in ("previous", "bad", "crash"):
            choose_fixture_mode(call, name)
        def replace(name):
            token = uuid.uuid4().hex
            def attempt():
                r = call("beginWallpaperSelection", id=name, clientRequestId=token, replacePending=True)
                return r if r["state"] != "busy" else None
            check(win.wait_for(attempt, "accept replacement", 3)["state"] == "loading", name)
            return token

        started = time.monotonic()
        missing_old = replace("previous")
        call("beginWallpaperSelection", id="absent", clientRequestId=uuid.uuid4().hex,
             replacePending=True, fail=True)
        check(call("wallpaperSelection", clientRequestId=missing_old)["state"] == "cancelled", missing_old)
        retired = []
        for _ in range(8):
            retired.append(replace("previous"))
            time.sleep(.045)
        check(call("beginWallpaperSelection", id="manual", onlyIfEmpty=True, replacePending=True,
                   clientRequestId=uuid.uuid4().hex)["state"] == "skipped", call())
        last = replace("bad")
        win.wait_for(lambda: call("wallpaperSelection", clientRequestId=last)["state"] == "failed",
                     "failed replacement", 4)
        check(call()["nativeWorkerPid"] == original, call())
        for token in retired:
            check(call("beginWallpaperSelection", id="previous", clientRequestId=token,
                       replacePending=True)["state"] == "cancelled", token)
        check_saved("manual")
        check(time.monotonic() - started < 6, "replacement blocked on cancelled init")
        last = replace("crash")
        win.wait_for(lambda: call("wallpaperSelection", clientRequestId=last)["state"] == "ready",
                     "latest choice", 5)
        check_saved("crash")
        print("Rapid supersession, cancelled ticket replay, rollback and last choice passed", flush=True)

        if hardware:
            exercise_event_order(root, call, select)
            for mode in ("key-up", "pause", "lock"):
                select("manual")
                select("lazy")
                before = call()
                check(before["dx12Presentation"] == "host-composition", before)
                call("testPluginEvent", type=1, code="KeyA")
                def rendering():
                    s = call()
                    return s["nativeRenderPending"] and not s["nativeDeferredInputs"]
                win.wait_for(rendering, "interactive slow frame", 1)
                start = time.monotonic()
                if mode == "lock":
                    # Key-up can occur on the secure desktop. The pending
                    # plugin frame must be followed by an input reset.
                    lock(True)
                    held = call()
                elif mode == "pause":
                    call("pause")
                    held = call("hide")
                else:
                    held = call("testPluginEvent", type=2, code="KeyA")
                check(held["nativeDeferredInputs"] and time.monotonic() - start < 1, held)

                def drained():
                    s = call()
                    check(s["nativeWorkerPid"] == before["nativeWorkerPid"], s)
                    return s if not s["nativeRenderPending"] and not s["nativeDeferredInputs"] else None

                done = win.wait_for(drained, "drain outstanding render and callbacks", 5)
                if mode == "lock":
                    lock(False)
                elif mode == "pause":
                    check(done["paused"] and not done["visible"], done)
                    call("show")
                    call("resume")
                win.wait_for(lambda: call()["framesRendered"] > done["framesRendered"], "next live frame", 2)
                check(call()["nativeWorkerPid"] == before["nativeWorkerPid"], call())
            print("Slow frame, key release, pause/hide and lock/unlock reset passed", flush=True)

        # A hung render gets one reconnect with the same preference. Another
        # timeout within a minute must yield to the last good wallpaper.
        select("manual")
        select("stall")
        original = call()["nativeWorkerPid"]
        call("testPluginEvent", type=1, code="KeyA")
        def retried():
            s = call()
            return s if s["packId"] == "stall" and s["outputReady"] and s["nativeWorkerPid"] != original else None
        recovered = win.wait_for(retried, "rebuild slow renderer", 14)
        check(not recovered.get("error"), recovered)
        check_saved("stall")
        call("testPluginEvent", type=1, code="KeyA")
        win.wait_for(lambda: call()["packId"] == "manual" and call()["outputReady"], "bounded fallback", 14)
        check_saved("stall")
        print("Slow frame reconnect and bounded fallback passed", flush=True)

        check(not call("selectPack", id="")["packId"], "clear fixture before cold selection")
        select("previous", check_setup=True)
        # A resolution change without unplugging also uses the async path.
        # The fixture takes 6.5 seconds to initialize, above the old 5s limit.
        prior = call()
        started = time.monotonic()
        resized = call("testMonitor", device="A", width=800, height=400)
        latency = time.monotonic() - started
        check(latency < 1 and resized["restoringWallpaper"] and not resized["outputReady"], resized)
        current = win.wait_for(restored, "slow resize", 19)
        check(current["outputWidth"] == 800 and current["outputHeight"] == 400 and
              current["nativeWorkerPid"] != prior["nativeWorkerPid"] and not current["error"], current)
        check_saved("previous")
        print(f"Slow resize request {latency:.3f}s; restored the chosen wallpaper", flush=True)
        # Disconnect a healthy worker, keeping slow-init present for the rebuild.
        def reconnect():
            call("testMonitor", device="")
            win.wait_for(lambda: call()["graphicsSuspended"], "disconnect before slow rebuild")
            before = time.monotonic()
            reply = call("testMonitor", device="A", width=640, height=360)
            latency = time.monotonic() - before
            print(f"Reconnect request {latency:.3f}s, restoring={reply['restoringWallpaper']}, "
                  f"outputReady={reply['outputReady']}, error={reply['error']}", flush=True)
            check(latency < 1 and reply["restoringWallpaper"] and not reply["outputReady"], reply)
            return before

        call("pause")
        call("hide")
        started = reconnect()
        delays = []
        while True:
            before = time.monotonic()
            current = call()
            delays.append(time.monotonic() - before)
            check(current["paused"] and not current["visible"] and current["packId"] == "previous", current)
            if current["outputReady"]:
                break
            check(current["restoringWallpaper"] and time.monotonic() - started < 19, current)
            if time.monotonic() - started >= 5:
                # Stop IPC before completion. A status request could otherwise
                # wake a player that omitted the completion event from its wait.
                log = root / "logs/player.log"
                def ready_count():
                    return log.read_text(encoding="utf-8", errors="replace").count(" pack=previous state=ready")
                baseline = ready_count()
                win.wait_for(lambda: ready_count() > baseline, "idle completion without IPC", 14)
            time.sleep(.07)
        elapsed = time.monotonic() - started
        print(f"Slow reconnect {elapsed:.3f}s, {len(delays)} status calls, max {max(delays)*1000:.1f}ms", flush=True)
        check(elapsed >= 6 and max(delays) < 1 and current["nativeWorkerPid"] and
              not current["restoringWallpaper"] and current["outputWidth"] == 640, current)
        check_saved("previous")
        call("show")
        call("resume")
        crash()
        started = time.monotonic()
        during = win.wait_for(recovering, "slow recovery")
        print("Recovering", {k: during[k] for k in ("packId", "outputReady", "nativeWorkerPid")}, flush=True)
        check(not during["outputReady"] and not during["nativeWorkerPid"], during)
        samples = []
        while True:
            before = time.monotonic()
            done = restored()
            samples.append(time.monotonic() - before)
            if done:
                break
            check(time.monotonic() - started < 19, call())
            time.sleep(.06)
        elapsed = time.monotonic() - started
        print(f"Recovery {elapsed:.3f}s, {len(samples)} status calls, max {max(samples)*1000:.1f}ms", flush=True)
        check(elapsed >= 6 and max(samples) < 1, elapsed)
        call("pause")
        check_saved("crash")
        call("resume")

        # Failed first frame must preserve both the live worker and saved preference.
        select("bad", "failed")
        check(call()["nativeWorkerPid"] == done["nativeWorkerPid"], call())
        check_saved("crash")
        crash()
        win.wait_for(recovering, "recovery before manual selection")
        started = time.monotonic()
        select("manual")
        check(time.monotonic() - started < 5, "manual selection waited for slow recovery")
        check_saved("manual")
        print("First-frame rollback, ticket replay and manual override passed", flush=True)

        for mode in (("lock", "disconnect") if hardware else ("disconnect",)):
            slow.unlink()
            select("previous")
            slow.touch()
            choose_fixture_mode(call, "previous")
            crash()
            win.wait_for(recovering, mode)
            if mode == "lock":
                lock(True)
            else:
                call("testMonitor", device="")
                win.wait_for(lambda: call()["graphicsSuspended"], "graphics release")
            check((not hardware or not win.visible(host)) and not call()["outputReady"], call())
            slow.unlink()
            choose_fixture_mode(call, "previous")
            if mode == "lock":
                lock(False)
            else:
                call("testMonitor", device="B", width=640, height=360)
            win.wait_for(restored, mode + " recovery", 5)
            check_saved("crash")
            print(mode, "recovery passed", flush=True)
            slow.touch()

        slow.unlink()
        (packs / "previous/no-frame").touch()
        choose_fixture_mode(call, "previous")
        crash()
        win.wait_for(lambda: not call()["packId"] and not call()["restoringWallpaper"], "failed recovery")
        call("hide")
        check_saved("crash")
        time.sleep(.3)
        idle = call()
        check(not idle["nativeWorkerPid"] and not idle["packId"] and not idle["restoringWallpaper"], idle)
        select("manual")
        check_saved("manual")
        print("Repeated failure stopped, preference retained, manual selection passed", flush=True)
        # Take over a live rebuild while its worker is still initializing.
        manual_slow = packs / "manual/slow-init"
        manual_slow.touch()
        choose_fixture_mode(call, "manual")
        resizing = call("testMonitor", device="B", width=800, height=400)
        check(resizing["restoringWallpaper"] and not resizing["outputReady"], resizing)
        time.sleep(.25)
        before = time.monotonic()
        select("crash")
        check(time.monotonic() - before < 5, "manual switch waited for resize")
        check_saved("crash")
        manual_slow.unlink()
        select("manual")
        manual_slow.touch()
        choose_fixture_mode(call, "manual")
        reconnect()
        time.sleep(.25)
        before = time.monotonic()
        select("crash")
        check(time.monotonic() - before < 5, "manual switch waited for reconnect")
        check_saved("crash")
        manual_slow.unlink()
        select("manual")
        # A failed rebuild may try the previous wallpaper once, then must stop.
        (packs / "manual/no-frame").touch()
        choose_fixture_mode(call, "manual")
        resizing = call("testMonitor", device="A", width=800, height=400)
        check(resizing["restoringWallpaper"] and not resizing["outputReady"], resizing)
        win.wait_for(lambda: call()["packId"] == "crash" and call()["outputReady"], "resize fallback", 8)
        check_saved("manual")
        (packs / "manual/no-frame").unlink()
        select("manual")
        print("Manual takeover and single fallback from failed resize passed", flush=True)
        (packs / "manual/no-frame").touch()
        choose_fixture_mode(call, "manual")
        reconnect()
        win.wait_for(lambda: call()["packId"] == "crash" and call()["outputReady"], "reconnect fallback", 8)
        call("pause")
        check_saved("manual")
        call("resume")
        (packs / "manual/no-frame").unlink()
        select("manual")
        print("Manual takeover and single fallback from failed reconnect passed", flush=True)
        # The preferred ID survives a rebuild failure even when no output is
        # left. The previous DX11 pack must recreate a device in that state.
        legacy = select("legacy")["playback"]
        check(legacy["renderer"] == "D3D11/NativePlugin" and legacy["nativeWorkerPid"], legacy)
        check(call("reloadDirectories")["nativeWorkerPid"] == legacy["nativeWorkerPid"],
              "idle reload replaced DX11 worker")
        select("manual")
        (packs / "manual/no-frame").touch()
        choose_fixture_mode(call, "manual")
        reconnect()
        win.wait_for(lambda: call()["packId"] == "legacy" and call()["outputReady"], "DX11 fallback", 8)
        restored_legacy = call("pause")
        check(restored_legacy["renderer"] == "D3D11/NativePlugin" and
              restored_legacy["nativeWorkerPid"] and not restored_legacy["restoringWallpaper"], restored_legacy)
        check_saved("manual")
        call("resume")
        (packs / "manual/no-frame").unlink()
        select("manual")
        print("DX12 reconnect failure restored DX11 worker and kept the saved preference", flush=True)
        # A failed manual replacement during startup must resume the saved
        # wallpaper, even though no previous frame has been displayed yet.
        (packs / "manual/slow-init").touch()
        choose_fixture_mode(call, "manual")
        started = time.monotonic()
        restart(legacy_appearance=True)
        cold = win.wait_for(recovering, "cold startup with legacy appearance", 3)
        check(time.monotonic() - started < 3 and not cold["nativeWorkerPid"], cold)
        print("Legacy appearance retained asynchronous cold startup", flush=True)
        ticket = replace("bad")
        (packs / "manual/slow-init").unlink()
        choose_fixture_mode(call, "manual")
        win.wait_for(lambda: call("wallpaperSelection", clientRequestId=ticket)["state"] == "failed",
                     "cold replacement failure", 5)
        # Restart cleared the simulated monitor. Confirm the offscreen worker
        # first, then reconnect and verify its visible output.
        win.wait_for(lambda: call()["packId"] == "manual" and call()["nativeWorkerPid"],
                     "resume interrupted cold startup", 9)
        check(call("testMonitor", device="A", width=1920, height=720)["outputReady"], call())
        check_saved("manual")
        print("Cold startup resumed after failed replacement", flush=True)
        # Interrupt a cold load. The launcher must be able to finish its
        # handoff while the remembered keyboard screen is still missing.
        (packs / "manual/slow-init").touch()
        choose_fixture_mode(call, "manual")
        restart()
        win.wait_for(recovering, "restoring on startup")
        call("testMonitor", device="")
        win.wait_for(lambda: call()["graphicsSuspended"], "startup graphics release")
        status = call()
        check(not status["restoringWallpaper"] and not status["outputReady"] and
              status["deferredWallpaperId"] == "manual" and not status["nativeWorkerPid"], status)
        check_saved("manual")
        (packs / "manual/slow-init").unlink()
        choose_fixture_mode(call, "manual")
        call("testMonitor", device="C", width=640, height=360)
        win.wait_for(lambda: call()["outputReady"], "restore after startup disconnect", 8)
        status = call()
        check(status["packId"] == "manual" and not status["deferredWallpaperId"], status)
        call("stop")
        check(win.wait_for_process(proc, 5) == 0, "restarted player shutdown failed")
        print("Cold start deferred until reconnect passed", flush=True)
    finally:
        if win.wait(proc.handle, 0):
            try:
                call("stop", fail=None)
            except OSError:
                pass
            if win.wait(proc.handle, 3000):
                win.terminate(proc.handle, 1)
            win.wait(proc.handle, 5000)
        win.close(proc.thread)
        win.close(proc.handle)


with tempfile.TemporaryDirectory(prefix="action75-recovery-") as temp:
    name = "Action75MemQA-" + uuid.uuid4().hex
    handle = win.checked(win.create_desktop(name, None, None, 0, 0x1ff, None))
    try:
        exercise(Path(temp), handle, name)
    finally:
        win.close_desktop(handle)
