"""Real DX11/12 frames from a private manager stream. Never inject desktop input."""

import ctypes as c
import hashlib
import os
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid

from execution_choices import choose_fixture_mode, offline_policy_call


def check(value, detail):
    if not value:
        raise AssertionError(detail)


def preview_gesture(pid, down):
    # Only the test child's private message-only preview, never desktop input.
    user = c.windll.user32
    find = user.FindWindowExW
    find.restype = c.c_void_p
    find.argtypes = [c.c_void_p, c.c_void_p, c.c_wchar_p, c.c_wchar_p]
    window = None
    while window := find(-3, window, "Action75NativeWindow", None):
        owner = c.c_ulong()
        user.GetWindowThreadProcessId(c.c_void_p(window), c.byref(owner))
        if owner.value == pid:
            ok = user.PostMessageW(c.c_void_p(window), 0x8000 + 92, 4 | (int(down) << 16),
                                   16384 | (32768 << 16))
            check(ok, "Could not post the test gesture")
            return
    raise AssertionError("Missing private preview window")


def exercise(binary, root, pack, backend, hardware, follow=False, slow_reader=False):
    name = "Action75PreviewTest-" + uuid.uuid4().hex
    pipe = Path(r"\\.\pipe") / name
    state = root / ("preview-" + pack + ("-follow" if follow else "") + ("-slow" if slow_reader else ""))
    state.mkdir()
    # Preview uses the installation's policy store, not its private frame
    # state dir. Record the known external fixture's explicit choice first.
    choose_fixture_mode(offline_policy_call(binary, root, root / "data"), pack)
    args = [binary, "--headless-test", "--pipe", name, "--root", root,
            "--state-dir", state, "--preview-stream"]
    if follow:
        args.extend(["--preview-follow", str(os.getpid())])
    if hardware:
        args.append("--headless-hardware")
    with subprocess.Popen(args, stdout=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW) as player:
        frames = []
        disconnect = threading.Event()
        allow_read = threading.Event()
        if not slow_reader:
            allow_read.set()

        def read():
            with player.stdout as stream:
                allow_read.wait()
                while header := stream.read(8):
                    if header != struct.pack("<II", 768, 288):
                        return
                    rgba = stream.read(768 * 288 * 4)
                    if len(rgba) != 768 * 288 * 4:
                        return
                    frames.append(hashlib.sha256(rgba).digest())
                    if disconnect.is_set():
                        return

        reader = threading.Thread(target=read, daemon=True)
        reader.start()

        def call(action, ok=True, **values):
            payload = dict(action=action, expectedPlayerPid=player.pid,
                           expectedRuntimeRoot=str(root), **values)
            deadline = time.monotonic() + 10
            while True:
                try:
                    channel = pipe.open("r+b", buffering=0)
                    break
                except OSError:
                    if player.poll() is not None or time.monotonic() > deadline:
                        raise
                    time.sleep(.02)
            with channel:
                channel.write(json.dumps(payload).encode() + b"\n")
                response = json.loads(channel.readline())
            check(response["ok"] == ok, response)
            return response.get("result")

        def bounded_call(action, **values):
            # The prior synchronous preview blocks in stdout WriteFile. Never
            # leave the test itself stuck in its pipe readline if it regresses.
            result = []
            caught = []
            def invoke():
                try:
                    result.append(call(action, **values))
                except BaseException as exc:
                    caught.append(exc)
            request = threading.Thread(target=invoke, daemon=True)
            request.start()
            request.join(3)
            if request.is_alive():
                player.kill()
                player.wait()
                allow_read.set()
                request.join(2)
                raise AssertionError(f"Slow reader stalled {action}")
            if caught:
                raise caught[0]
            return result[0]

        def wait_for(predicate, detail):
            deadline = time.monotonic() + 8
            while not predicate():
                check(player.poll() is None and time.monotonic() < deadline, detail)
                time.sleep(.02)

        try:
            status = call("selectPack", id=pack)
            check(status["headless"] and status["renderFpsLimit"] == 30, status)
            check(not status["displayGuardActive"] and status["nativeWorkerPid"], status)
            check(status["renderer"] == backend + "/NativePlugin", status)
            call("testResize", ok=False, width=100, height=100)
            call("setPackSettings", ok=False, id=pack, values={})
            time.sleep(.15)
            check(not frames and not call("status")["framesRendered"], "Default profile leaked")
            call("previewPackSettings", id=pack, values={}, compactReply=True)
            if slow_reader:
                # Intentionally never read stdout. The old direct WriteFile
                # blocks the player as soon as its first ~885KB frame fills
                # the anonymous pipe. The new path must service real input and
                # status while that frame is still in-flight.
                time.sleep(.25)
                before = bounded_call("status")
                check(before["framesRendered"] > 0, before)
                check(not frames, "Slow reader accidentally consumed a frame")
                key = bounded_call("previewKey", code="KeyA", down=True)
                check(key["accepted"], key)
                deadline = time.monotonic() + 3
                while bounded_call("status")["framesRendered"] <= before["framesRendered"]:
                    check(time.monotonic() < deadline, "No submitted frame while reader blocked")
                    time.sleep(.02)
                allow_read.set()
                wait_for(lambda: len(set(frames)) > 1, "No valid fresh key frame after backpressure")
                bounded_call("previewKey", code="KeyA", down=False)
                # Same-stream selection remains valid for legacy callers. A
                # fully consuming reader allows the previous frame to drain.
                bounded_call("selectPack", id=pack)
                bounded_call("previewPackSettings", id=pack, values={}, compactReply=True)
                bounded_call("stop")
                check(player.wait(5) == 0, player.returncode)
                reader.join(2)
                check(not reader.is_alive(), "Slow reader leaked")
                check(not list(state.iterdir()), "Preview wrote player state")
                print(f"{backend} {pack}: real slow-reader responsiveness and complete frames passed", flush=True)
                return
            wait_for(lambda: frames, "Missing first frame")
            time.sleep(.18)
            check(len(frames) == 1, "Idle frame was redrawn")
            call("previewKey", ok=False, x=1.1, y=0, down=True)
            if follow:
                check(not status["rawInputRegistered"], "Preview installed a second input sink")
                preview_gesture(player.pid, True)
                wait_for(lambda: len(set(frames)) > 1, "Physical gesture did not change preview pixels")
                held = call("status")
                check(held["previewDownEvents"] == 1 and not held["previewUpEvents"], held)
                preview_gesture(player.pid, False)
                wait_for(lambda: call("status")["previewUpEvents"] == 1, "Release was lost")
            point = call("previewKey", x=.4, y=.6, down=True)
            check(point["accepted"] and point["code"] and abs(point["x"] - .4) < .001, point)
            wait_for(lambda: len(set(frames)) > 1, "Gesture did not affect pixels")
            call("previewKey", x=.4, y=.6, down=False)
            key = call("previewKey", code="KeyA", down=True)
            check(key["code"] == "KeyA" and key["accepted"], key)
            call("previewKey", code="KeyA", down=False)
            call("previewKey", reset=True)
            call("pause")
            if follow:
                preview_gesture(player.pid, True)
                time.sleep(.05)
                check(call("status")["previewDownEvents"] == 1, "Paused gesture should be ignored")
            count = call("status")["framesRendered"]
            time.sleep(.2)
            check(count == call("status")["framesRendered"], "Paused preview still rendering")
            # Drop the manager end while resuming on DX12. An ordinary stop
            # and loss of the reader must both release the wallpaper worker.
            if backend == "D3D12":
                disconnect.set()
            call("resume")
            if not disconnect.is_set():
                call("stop")
            check(player.wait(5) == 0, player.returncode)
            reader.join(2)
            check(not reader.is_alive(), "Reader leaked")
            check(not list(state.iterdir()), "Preview wrote player state")
            print(f"{backend} {pack}: idle, live input, pause and shutdown passed", flush=True)
        finally:
            allow_read.set()
            if player.poll() is None:
                player.kill()
                player.wait()


if __name__ == "__main__":
    binary, source = (Path(p).resolve() for p in sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="action75-preview-") as temp:
        root = Path(temp)
        keymap = Path("existing-resources/finalmouse/action75-ue-keymap.json")
        (root / keymap).parent.mkdir(parents=True)
        shutil.copyfile(source / keymap, root / keymap)
        library = root / "custom-library"
        (root / "data").mkdir()
        (root / "data/app-settings.json").write_text(json.dumps({"wallpaperDir": str(library)}))
        shutil.copyfile(source / "assets/defaults/fm-calibration.json", root / "data/fm-calibration.json")
        shutil.copytree(source / "tools/fixtures/builtins-abi1/afterimage", library / "afterimage")
        shutil.copytree(source / "examples/native-wallpapers/tidal-signal/pack", library / "tidal-signal")
        for pack, backend in [("afterimage", "D3D11"), ("tidal-signal", "D3D12")]:
            exercise(binary, root, pack, backend, "--hardware" in sys.argv)
            exercise(binary, root, pack, backend, "--hardware" in sys.argv, follow=True)
            exercise(binary, root, pack, backend, "--hardware" in sys.argv, slow_reader=True)
        check(not (root / "logs").exists(), "Preview touched the installation logs")
