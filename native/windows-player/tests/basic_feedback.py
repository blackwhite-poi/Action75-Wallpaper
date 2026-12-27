"""Exercise the actual cold no-wallpaper GDI route on a synthetic keyboard monitor."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

from execution_choices import choose_fixture_mode


def check(test, detail):
    if not test:
        raise AssertionError(detail)


def main(binary, source, fixture):
    with tempfile.TemporaryDirectory(prefix="Action75BasicQA-") as temp:
        root = Path(temp)
        state = root / "state"
        state.mkdir()
        (state / "native-player.json").write_text(json.dumps({
            "version": 1, "monitorDevice": "keyboard-A",
            "monitorTargetPath": "keyboard-A", "monitorTargetSerial": "test-keyboard",
            "packId": "", "visible": True, "paused": False,
        }), encoding="utf-8")
        keymap = Path("existing-resources/finalmouse/action75-ue-keymap.json")
        (root / keymap).parent.mkdir(parents=True)
        shutil.copyfile(source / keymap, root / keymap)
        (root / "data").mkdir()
        shutil.copyfile(source / "assets/defaults/fm-calibration.json",
                        root / "data/fm-calibration.json")
        # A real native fixture with a failing first frame: the fallback must
        # never record this selection as successful or leave a worker/device.
        broken = root / "wallpapers-native/broken"
        broken.mkdir(parents=True)
        (broken / "manifest.json").write_text(json.dumps(dict(
            version=1, id="broken", name="Broken", kind="native", abi=2,
            renderer="d3d12", entry="wallpaper.dll", settings="settings.json")), encoding="utf-8")
        (broken / "settings.json").write_text('{"version":1,"groups":[]}', encoding="utf-8")
        (broken / "no-frame").touch()
        shutil.copyfile(fixture, broken / "wallpaper.dll")
        good = root / "wallpapers-native/good"
        shutil.copytree(broken, good, ignore=shutil.ignore_patterns("no-frame"))
        manifest = json.loads((good / "manifest.json").read_text(encoding="utf-8"))
        manifest.update(id="good", name="Good")
        (good / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
        name = "Action75BasicQA-" + uuid.uuid4().hex
        pipe = Path(r"\\.\pipe") / name
        env = dict(os.environ, TMP=temp, TEMP=temp)
        player = subprocess.Popen([binary, "--headless-test", "--pipe", name,
                                   "--root", root, "--state-dir", state],
                                  env=env, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            def call(action="status", fail=False, **fields):
                payload = dict(action=action, expectedPlayerPid=player.pid,
                               expectedRuntimeRoot=str(root), **fields)
                deadline = time.monotonic() + 12
                while True:
                    try:
                        channel = pipe.open("r+b", buffering=0)
                        break
                    except OSError:
                        if player.poll() is not None or time.monotonic() > deadline:
                            raise RuntimeError(f"Cannot connect to private player: {player.poll()}")
                        time.sleep(.02)
                with channel:
                    channel.write(json.dumps(payload).encode() + b"\n")
                    reply = json.loads(channel.readline())
                check(not reply["ok"] if fail else reply["ok"], reply)
                return reply if fail else reply.get("result", {})

            def basic(s):
                check(s.get("basicFallbackReady", False) and not s["outputReady"] and not s["packId"],
                      s)
                check(not s["nativeWorkerPid"] and not s["hostD3D11Device"] and
                      not s["hostD3D12Device"], s)

            def pixels():
                return call("testBasicPixels")

            def key(down, fail=False):
                return call("testBasicKey", code="Space", down=down, fail=fail)

            initial = call()
            check(not initial["monitorConnected"] and not initial.get("basicFallbackReady", False), initial)
            # Correct, verified non-primary screen only. This is a private
            # monitor injection and not a physical desktop/UI launch.
            s = call("testMonitor", device="keyboard-A")
            basic(s)
            idle = pixels()
            check(idle["background"] == idle["key"] == [12, 16, 24] and
                  idle["activeKeys"] == 0, idle)
            time.sleep(.3)
            check(call()["basicFallbackFrames"] == s["basicFallbackFrames"], "idle redraw")
            key(True)
            pressed = pixels()
            check(pressed["key"] == [112, 224, 255] and
                  pressed["background"] == idle["background"] and pressed["activeKeys"] == 1,
                  pressed)
            before = call()["basicFallbackFrames"]
            key(True)
            check(call()["basicFallbackFrames"] == before, "duplicate key caused redraw")
            key(False)
            check(pixels()["key"] == idle["key"], "release failed")
            # No choice yet: a native pack cannot launch even when the
            # safe basic fallback is already showing mapped feedback.
            denied = call("selectPack", id="broken", fail=True)
            check("decision" in denied["error"].lower() or "choice" in denied["error"].lower(), denied)
            basic(call())
            choose_fixture_mode(call, "broken")
            failed = call("selectPack", id="broken", fail=True)
            check("decision" not in failed["error"].lower() and "choice" not in failed["error"].lower(), failed)
            basic(call())
            key(True)
            check(pixels()["activeKeys"] == 1, "failed native selection killed basic feedback")
            choose_fixture_mode(call, "good")
            selected = call("selectPack", id="good")
            check(selected["outputReady"] and selected["packId"] == "good" and
                  selected["nativeWorkerPid"] and not selected["basicFallbackReady"], selected)
            previous_worker = selected["nativeWorkerPid"]
            call("selectPack", id="broken", fail=True)
            retained = call()
            check(retained["outputReady"] and retained["packId"] == "good" and
                  retained["nativeWorkerPid"] == previous_worker and
                  not retained["basicFallbackReady"], retained)
            call("selectPack", id="")
            basic(call())
            key(True)
            call("pause")
            check(pixels()["key"] == idle["key"], "pause left stale key")
            key(True, fail=True)
            call("resume")
            key(True)
            call("hide")
            check(not call()["basicFallbackReady"], "hidden basic output ready")
            key(True, fail=True)
            call("show")
            check(pixels()["key"] == idle["key"], "show restored stale key")
            # Session lock is exercised through the same native session message
            # handler by a diagnostic action; no physical user lock is used.
            before = call()["monitorGeneration"]
            locked = call("testBasicSessionLock", locked=True)
            check(locked["monitorGeneration"] > before and not locked["monitorConnected"]
                  and not locked["basicFallbackReady"], locked)
            changed = call("testMonitor", device="keyboard-A", topologyChanged=True)
            check(changed["monitorGeneration"] > locked["monitorGeneration"] and
                  not changed["monitorConnected"] and not changed["basicFallbackReady"], changed)
            key(True, fail=True)
            call("testBasicSessionLock", locked=False)
            basic(call())
            key(True)
            disconnected = call("testMonitor", device="")
            check(not disconnected["basicFallbackReady"] and
                  not disconnected["monitorConnected"], disconnected)
            for fields in ({"primary": True}, {"targetSerial": ""}, {"targetSerial": "other-screen",
                                               "targetPath": "keyboard-B"}):
                unsafe = call("testMonitor", device="keyboard-A", **fields)
                check(not unsafe["basicFallbackReady"] and not unsafe["monitorConnected"], unsafe)
                key(True, fail=True)
            basic(call("testMonitor", device="keyboard-A"))
            check(pixels()["key"] == idle["key"], "reconnect restored stale key")
            # Failed selection did not mark any revision or pack as successful.
            stored = json.loads((state / "native-player.json").read_text(encoding="utf-8"))
            check(stored["packId"] == "", stored)
            call("stop")
            check(player.wait(timeout=10) == 0, "private player failed to stop")
            print("Basic GDI: actual pixels, idle, failed native pack, pause/hide, "
                  "lock/disconnect/wrong primary/screen and cleanup PASS")
        finally:
            if player.poll() is None:
                player.terminate()
                player.wait(timeout=10)


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
