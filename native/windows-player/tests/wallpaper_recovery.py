"""Exercise the production scheduler and AppContainer workers on a private desktop."""
import ctypes
import json
from pathlib import Path
import shutil
import sys
import tempfile
import time
import uuid

binary, fixture, repo = (Path(p).resolve() for p in sys.argv[1:4])
sys.path.insert(0, str(repo / "tools"))
import release_qa_gui as win


def check(ok, detail):
    if not ok:
        raise AssertionError(detail)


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
    call("reloadDirectories", fail=True)
    check(call()["nativeWorkerPid"] == original, "failed refresh discarded working scene")
    broken.unlink()
    asset = manual / "assets/palette.bin"
    asset.parent.mkdir()
    asset.write_bytes(b"first")
    updated = call("reloadDirectories")["nativeWorkerPid"]
    check(updated and updated != original, "new nested asset was ignored")
    asset.write_bytes(b"replacement")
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
        check(record()["lastSuccessfulRevision"] == revision, record())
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
    check(refresh()["importUpdatePending"], "missing update")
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
                         ("idle", "delayed"), ("interactive", "delayed")):
        folder = packs / name
        folder.mkdir(parents=True)
        abi, renderer = (1, "d3d11") if name == "legacy" else (2, "d3d12")
        manifest = dict(version=1, id=name, name=name, kind="native", abi=abi, entry="wallpaper.dll", renderer=renderer)
        if name == "interactive":
            manifest["wakeOnKey"] = True
        (folder / "manifest.json").write_text(json.dumps(manifest))
        shutil.copyfile(fixture, folder / "wallpaper.dll")
        if marker:
            (folder / marker).touch()
    slow = packs / "previous/slow-init"
    pipe = uuid.uuid4().hex
    endpoint = Path(r"\\.\pipe") / pipe
    hardware = ["--headless-hardware", "--headless-window", "native"] if "--hardware" in sys.argv[4:] else []
    def launch():
        return win.spawn_on_desktop([binary, "--headless-test", *hardware, "--root", root,
                                     "--state-dir", state, "--pipe", pipe], root, desktop_name)

    proc = launch()

    def call(action="status", fail=False, **fields):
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
            stream.write(json.dumps(request).encode() + b"\n")
            reply = json.loads(stream.readline())
        check(reply["ok"] != fail, reply)
        return reply if fail else reply["result"]

    def select(name, expected="ready", check_setup=False):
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
        check(done["state"] == expected and done["packId"] == name, done)
        replay = begin()
        check(replay["state"] == expected and replay["requestId"] == done["requestId"], replay)
        return done

    def crash():
        select("crash")
        reply = call("testPluginEvent", fail=True, type=1, code="KeyA")
        check("83" in reply["error"], reply)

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

    def restart():
        nonlocal proc
        call("stop")
        check(win.wait_for_process(proc, 5) == 0, "player shutdown failed")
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
                if name == "interactive":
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
            for mode in ("key-up", "pause", "lock"):
                select("manual")
                select("lazy")
                before = call()
                check(before["dx12Presentation"] == "worker-composition", before)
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
            crash()
            win.wait_for(recovering, mode)
            if mode == "lock":
                lock(True)
            else:
                call("testMonitor", device="")
                win.wait_for(lambda: call()["graphicsSuspended"], "graphics release")
            check((not hardware or not win.visible(host)) and not call()["outputReady"], call())
            slow.unlink()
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
        resizing = call("testMonitor", device="A", width=800, height=400)
        check(resizing["restoringWallpaper"] and not resizing["outputReady"], resizing)
        win.wait_for(lambda: call()["packId"] == "crash" and call()["outputReady"], "resize fallback", 8)
        check_saved("manual")
        (packs / "manual/no-frame").unlink()
        select("manual")
        print("Manual takeover and single fallback from failed resize passed", flush=True)
        (packs / "manual/no-frame").touch()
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
        legacy = call("selectPack", id="legacy")
        check(legacy["renderer"] == "D3D11/NativePlugin" and legacy["nativeWorkerPid"], legacy)
        check(call("reloadDirectories")["nativeWorkerPid"] == legacy["nativeWorkerPid"],
              "idle reload replaced DX11 worker")
        select("manual")
        (packs / "manual/no-frame").touch()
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
        restart()
        win.wait_for(recovering, "cold startup before invalid switch")
        ticket = replace("bad")
        (packs / "manual/slow-init").unlink()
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
        restart()
        win.wait_for(recovering, "restoring on startup")
        call("testMonitor", device="")
        win.wait_for(lambda: call()["graphicsSuspended"], "startup graphics release")
        status = call()
        check(not status["restoringWallpaper"] and not status["outputReady"] and
              status["deferredWallpaperId"] == "manual" and not status["nativeWorkerPid"], status)
        check_saved("manual")
        (packs / "manual/slow-init").unlink()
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
                call("stop")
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
