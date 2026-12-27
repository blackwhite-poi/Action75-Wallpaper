"""Exercise the real Player's per-revision executable authority on a private desktop."""
import io
import ctypes
import msvcrt
import os
import subprocess
import threading
import json
from pathlib import Path
import shutil
import sys
import tempfile
import time
import uuid

binary, repo = (Path(p).resolve() for p in sys.argv[1:3])
sys.path.insert(0, str(repo / "tools"))
import release_qa_gui as win


def check(ok, details):
    if not ok:
        raise AssertionError(details)


def verify_direct_entrypoints(root, player, desktop_name, external):
    # Direct CLI import trial must never execute a package to decide trust.
    # This stage belongs to the disposable configured library, not production.
    revision = "v-" + "b" * 40
    trial = root / "wallpapers-native/.action75-import" / revision
    shutil.copytree(external, trial / "wallpapers-native/qa-author")
    trial_proc = win.spawn_on_desktop(
        [player, "--import-trial", "--root", trial, "--execution-policy-root", root],
        root, desktop_name,
    )
    try:
        check(win.wait(trial_proc.handle, 10000) == 0, "unconsented direct trial did not terminate")
        result = json.loads((trial / "trial-result.json").read_text(encoding="utf-8-sig"))
        check(result["ok"] is False and "explicit" in result["error"].lower()
              and "choice" in result["error"].lower() and not (trial / "trial-frame.png").exists(),
              result)
    finally:
        if win.wait(trial_proc.handle, 0):
            win.terminate(trial_proc.handle, 1)
            win.wait(trial_proc.handle, 5000)
        win.close(trial_proc.thread)
        win.close(trial_proc.handle)

    # The preview process reads the authoritative normal application data
    # policy store, deliberately empty in this private fixture (the original
    # main accepted choices only in its private-state directory).
    def isolated_state(name, preview):
        state = root / name
        state.mkdir()
        if not preview:
            (state / "native-player.json").write_text(
                json.dumps(dict(version=1, packId="qa-author", fps=60, paused=False, visible=True)),
                encoding="utf-8")
        pipe = uuid.uuid4().hex
        endpoint = Path(r"\\.\pipe") / pipe
        command = [player, "--headless-test", *(["--preview-stream"] if preview else []),
                   "--root", root, "--state-dir", state, "--pipe", pipe]
        reader_thread = None
        read_fd = None
        if preview:
            # PreviewStream intentionally requires a real pipe on stdout.
            # Give this isolated private desktop a disposable, drained pipe,
            # just as the manager does. It never receives user audio/video.
            read_fd, write_fd = os.pipe()
            os.set_inheritable(write_fd, True)
            try:
                with open(os.devnull, "rb", buffering=0) as inp, open(os.devnull, "wb", buffering=0) as err:
                    os.set_inheritable(inp.fileno(), True)
                    os.set_inheritable(err.fileno(), True)
                    process = win.Process()
                    startup = win.Startup(cb=ctypes.sizeof(win.Startup), desktop=desktop_name,
                                          flags=0x100, stdin=msvcrt.get_osfhandle(inp.fileno()),
                                          stdout=msvcrt.get_osfhandle(write_fd),
                                          stderr=msvcrt.get_osfhandle(err.fileno()))
                    cmd = ctypes.create_unicode_buffer(subprocess.list2cmdline([str(x) for x in command]))
                    win.checked(win.spawn(str(player), cmd, None, None, True, 0, None, str(root),
                                          ctypes.byref(startup), ctypes.byref(process)))
            except BaseException:
                os.close(read_fd)
                raise
            finally:
                os.close(write_fd)
            def drain(fd):
                while os.read(fd, 65536):
                    pass
            reader_thread = threading.Thread(target=drain, args=(read_fd,), daemon=True)
            reader_thread.start()
        else:
            process = win.spawn_on_desktop(command, root, desktop_name)
        def request(action="status", fail=False, **fields):
            deadline = time.monotonic() + 8
            while True:
                try:
                    stream = endpoint.open("r+b", buffering=0)
                    break
                except OSError:
                    if time.monotonic() >= deadline or not win.wait(process.handle, 0):
                        raise
                    time.sleep(.01)
            with stream:
                stream.write(json.dumps(dict(action=action, expectedPlayerPid=process.pid,
                                             expectedRuntimeRoot=str(root), **fields)).encode()+b"\n")
                with io.BufferedReader(stream) as reader:
                    reply = json.loads(reader.readline())
            check(reply["ok"] != fail, reply)
            return reply if fail else reply["result"]
        try:
            if preview:
                status = request()
                check(not status["nativeWorkerPid"], status)
                denied = request("selectPack", fail=True, id="qa-author")
                check("explicit" in denied["error"].lower() and "choice" in denied["error"].lower(), denied)
                status = request()
                check(not status["nativeWorkerPid"] and status["nativeExecutionMode"] == "none", status)
            else:
                def pending():
                    status = request()
                    check(not status["nativeWorkerPid"], "saved unconsented package started a worker")
                    descriptor = status.get("pendingExecutionPolicy")
                    return status if isinstance(descriptor, dict) and descriptor.get("decision") == "needsDecision" else None
                status = win.wait_for(pending, "saved unknown execution policy", 10)
                check(status["pendingExecutionPolicy"]["packId"] == "qa-author"
                      and status["nativeExecutionMode"] == "none", status)
        finally:
            if win.wait(process.handle, 0):
                try:
                    request("stop")
                except (OSError, AssertionError):
                    pass
                if win.wait(process.handle, 3000):
                    win.terminate(process.handle, 1)
                win.wait(process.handle, 5000)
            win.close(process.thread)
            win.close(process.handle)
            if reader_thread:
                reader_thread.join(timeout=3)
                check(not reader_thread.is_alive(), "private preview pipe did not close")
                os.close(read_fd)

    isolated_state("preview-without-choice", True)
    isolated_state("startup-without-choice", False)
    print("Direct entrypoints PASS: unconsented import trial no frame, preview no worker, startup pending descriptor no worker", flush=True)


def exercise(root, desktop_name):
    dist = root / "dist/Action75Native"
    dist.mkdir(parents=True)
    for name in ("Action75Native.exe", "Action75WallpaperWorker.exe", "Action75GameInput.exe"):
        src = binary if name == "Action75Native.exe" else binary.parent / name
        if src.exists():
            shutil.copy2(src, dist / name)
    player = dist / "Action75Native.exe"
    packs = root / "wallpapers-native"
    packs.mkdir()
    reviewed = repo / "wallpapers-native/afterimage"
    shutil.copytree(reviewed, packs / "afterimage")
    shutil.copytree(repo / "wallpapers-native/keycap-glow", packs / "keycap-glow")
    # A byte-identical import is not automatically an installed release identity.
    external = packs / "qa-author"
    shutil.copytree(reviewed, external)
    manifest_path = external / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    manifest.update(id="qa-author", name="Author QA")
    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
    mapping = root / "existing-resources/finalmouse"
    mapping.mkdir(parents=True)
    shutil.copy2(repo / "existing-resources/finalmouse/action75-ue-keymap.json", mapping)
    state = root / "private-state"
    pipe = uuid.uuid4().hex
    endpoint = Path(r"\\.\pipe") / pipe
    proc = win.spawn_on_desktop(
        [player, "--headless-test", "--root", root, "--state-dir", state, "--pipe", pipe],
        root, desktop_name,
    )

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
            with io.BufferedReader(stream) as reader:
                reply = json.loads(reader.readline())
        check(reply["ok"] != fail, reply)
        return reply if fail else reply["result"]

    def choice(info, mode, fail=False):
        return call("setPackExecutionPolicy", fail=fail, packId=info["packId"],
                    revisionDigest=info["revisionDigest"], revision=info["revision"], mode=mode)

    def select(name, expected="ready"):
        ticket = uuid.uuid4().hex
        request = win.wait_for(
            lambda: (r if (r := call("beginWallpaperSelection", id=name, clientRequestId=ticket))["state"] != "busy" else None),
            "selection request", 5)
        if expected == "needsDecision":
            check(request["state"] == expected and request["packId"] == name, request)
            return request
        check(request["state"] == "loading", request)
        result = win.wait_for(
            lambda: (r if (r := call("wallpaperSelection", clientRequestId=ticket))["state"] != "loading" else None),
            "selection completion", 20)
        check(result["state"] == expected and result["packId"] == name, result)
        return call()

    try:
        status = call()
        check(not status["nativeWorkerPid"], status)
        official = call("getPackExecutionPolicy", packId="afterimage")
        check(official["capability"] == "builtin" and official["decision"] == "ordinary", official)
        status = select("afterimage")
        original = status["nativeWorkerPid"]
        check(original and status["nativeExecutionMode"] == "builtin", status)
        nonreuse = call("getPackExecutionPolicy", packId="keycap-glow")
        check(nonreuse["capability"] == "official" and nonreuse["decision"] == "ordinary", nonreuse)
        status = select("keycap-glow")
        check(status["nativeWorkerPid"] and status["nativeWorkerPid"] != original
              and status["nativeExecutionMode"] == "official", status)
        other = status["nativeWorkerPid"]
        status = select("afterimage")
        original = status["nativeWorkerPid"]
        check(original and original != other and status["nativeExecutionMode"] == "builtin", status)

        # A verified distribution defaults to a fresh ordinary process when
        # imported through the configured library. Saved sandbox wins. A
        # change to one asset removes both the default and the old choice.
        stage = packs / ".action75-import" / ("v-" + "c" * 40)
        candidate = stage / "wallpapers-native" / "afterimage"
        shutil.copytree(reviewed, candidate)
        trial = dict(packId="afterimage", trialDirectory=str(stage))
        info = call("getPackExecutionPolicy", **trial)
        check(info["capability"] == "externalExecutable" and info["decision"] == "ordinary", info)
        call("setPackExecutionPolicy", **trial, revisionDigest=info["revisionDigest"],
             revision=info["revision"], mode="sandbox")
        check(call("getPackExecutionPolicy", **trial)["decision"] == "sandbox", info)
        # An unreadable policy is not an empty store. Never silently drop
        # an imported package's sandbox choice on a failed read.
        policy = state / "execution-policy.v1.dat"
        saved = policy.read_bytes()
        try:
            policy.write_bytes(b"damaged")
            blocked = call("getPackExecutionPolicy", **trial)
            check(blocked["decision"] == "needsDecision", blocked)
        finally:
            policy.write_bytes(saved)
        check(call("getPackExecutionPolicy", **trial)["decision"] == "sandbox", info)
        with (candidate / "manifest.json").open("ab") as stream:
            stream.write(b" ")
        changed = call("getPackExecutionPolicy", **trial)
        check(changed["decision"] == "needsDecision" and
              changed["revisionDigest"] != info["revisionDigest"], changed)

        # An override outside the configured library has no default.
        imported = root / "data/native-wallpapers/afterimage"
        revision = "v-" + "a" * 40
        prefix = ".action75-versions/" + revision + "/"
        shutil.copytree(reviewed, imported / prefix)
        wrapper = json.loads((reviewed / "manifest.json").read_text(encoding="utf-8"))
        wrapper.update(_action75Revision=revision, entry=prefix + wrapper["entry"],
                       settings=prefix + wrapper["settings"], preview=prefix + wrapper["preview"])
        (imported / "manifest.json").write_text(json.dumps(wrapper), encoding="utf-8")
        clone = call("getPackExecutionPolicy", packId="afterimage")
        check(clone["capability"] == "externalExecutable" and clone["decision"] == "needsDecision"
              and clone["revisionDigest"] == official["revisionDigest"]
              and clone["revision"] != official["revision"], clone)
        call("reloadDirectories", fail=True)
        check(call()["nativeWorkerPid"] == original and call()["nativeExecutionMode"] == "builtin",
              "exact-byte unconsented import replaced the built-in process")
        shutil.rmtree(imported)
        check(call("reloadDirectories")["nativeWorkerPid"] == original,
              "removing unconsented clone replaced healthy builtin")

        info = call("getPackExecutionPolicy", packId="qa-author")
        check(info["capability"] == "externalExecutable" and info["decision"] == "needsDecision", info)
        denied = select("qa-author", "needsDecision")
        # Capacity is a side-effect-free supplemental query hint, not part
        # of the execution authority echoed on a denied selection ticket.
        check(isinstance(info["linkedMediaUnderlayPossible"], bool), info)
        expected_identity = {key: value for key, value in info.items()
                             if key != "linkedMediaUnderlayPossible"}
        check(denied["executionPolicy"] == expected_identity and call()["nativeWorkerPid"] == original,
              {"query": info, "denied": denied})
        call("selectPack", id="qa-author", fail=True)
        check(call()["nativeWorkerPid"] == original, "sync no-consent selection interrupted active worker")
        choice(dict(info, revisionDigest="0" * 64), "ordinary", fail=True)
        check(call()["nativeWorkerPid"] == original, "forged consent changed active worker")
        accepted = choice(info, "sandbox")
        check(accepted["decision"] == "sandbox" and call()["nativeWorkerPid"] == original, accepted)
        status = select("qa-author")
        old = status["nativeWorkerPid"]
        check(old and old != original and status["nativeExecutionMode"] == "sandbox", status)

        choice(info, "sandbox")  # idempotent active mode
        choice(info, "ordinary", fail=True)
        check(call()["nativeWorkerPid"] == old and call()["nativeExecutionMode"] == "sandbox",
              "same active identity mode flip did not retain actual worker")

        with (external / "scene.json").open("ab") as file:
            file.write(b"\n")
        newer = call("getPackExecutionPolicy", packId="qa-author")
        check(newer["revisionDigest"] != info["revisionDigest"] and newer["revision"] == info["revision"]
              and newer["decision"] == "needsDecision", newer)
        select("qa-author", "needsDecision")
        call("reloadDirectories", fail=True)
        check(call()["nativeWorkerPid"] == old, "unconsented edited bytes discarded healthy worker")
        choice(info, "ordinary", fail=True)
        accepted = choice(newer, "ordinary")
        check(accepted["decision"] == "ordinary" and call()["nativeWorkerPid"] == old
              and call()["nativeExecutionMode"] == "sandbox", accepted)
        # Catalog reload must not retain old execution authority on equal ID.
        status = call("reloadDirectories")
        current = status["nativeWorkerPid"]
        check(current and current != old and status["nativeExecutionMode"] == "ordinary", status)
        choice(newer, "sandbox", fail=True)
        check(call()["nativeWorkerPid"] == current and call()["nativeExecutionMode"] == "ordinary",
              "same exact active ordinary worker changed mode unexpectedly")
        call("selectPack", id="")
        check(not call()["nativeWorkerPid"], "deselection did not retire ordinary worker")
        choice(newer, "sandbox")
        status = select("qa-author")
        check(status["nativeWorkerPid"] != current and status["nativeExecutionMode"] == "sandbox", status)
        print("Real wire PASS: builtin, missing/forged consent, exact revision update, active worker retention, mode flip guard, reload and explicit sandbox reselect",
              flush=True)
    finally:
        if win.wait(proc.handle, 0):
            try:
                call("stop")
            except (OSError, AssertionError):
                pass
            if win.wait(proc.handle, 3000):
                win.terminate(proc.handle, 1)
            win.wait(proc.handle, 5000)
        win.close(proc.thread)
        win.close(proc.handle)
    verify_direct_entrypoints(root, player, desktop_name, external)


with tempfile.TemporaryDirectory(prefix="action75-execution-policy-") as temp:
    name = "Action75MemQA-" + uuid.uuid4().hex
    handle = win.checked(win.create_desktop(name, None, None, 0, 0x1ff, None))
    try:
        exercise(Path(temp).resolve(), name)
    finally:
        win.close_desktop(handle)
