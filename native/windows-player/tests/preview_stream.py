"""Real DX11/12 frames from a private manager stream. Never inject desktop input."""

import hashlib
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


def check(value, detail):
    if not value:
        raise AssertionError(detail)


def exercise(binary, root, pack, backend, hardware):
    name = "Action75PreviewTest-" + uuid.uuid4().hex
    pipe = Path(r"\\.\pipe") / name
    state = root / ("preview-" + pack)
    state.mkdir()
    args = [binary, "--headless-test", "--pipe", name, "--root", root,
            "--state-dir", state, "--preview-stream"]
    if hardware:
        args.append("--headless-hardware")
    with subprocess.Popen(args, stdout=subprocess.PIPE, creationflags=subprocess.CREATE_NO_WINDOW) as player:
        frames = []
        disconnect = threading.Event()

        def read():
            with player.stdout as stream:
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
            wait_for(lambda: frames, "Missing first frame")
            time.sleep(.18)
            check(len(frames) == 1, "Idle frame was redrawn")
            call("previewKey", ok=False, x=1.1, y=0, down=True)
            point = call("previewKey", x=.4, y=.6, down=True)
            check(point["accepted"] and point["code"] and abs(point["x"] - .4) < .001, point)
            wait_for(lambda: len(set(frames)) > 1, "Gesture did not affect pixels")
            call("previewKey", x=.4, y=.6, down=False)
            key = call("previewKey", code="KeyA", down=True)
            check(key["code"] == "KeyA" and key["accepted"], key)
            call("previewKey", code="KeyA", down=False)
            call("previewKey", reset=True)
            call("pause")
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
        check(not (root / "logs").exists(), "Preview touched the installation logs")
