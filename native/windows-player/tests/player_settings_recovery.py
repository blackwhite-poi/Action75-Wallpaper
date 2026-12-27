"""Exercise native-player.json recovery via real, isolated Player launches."""
from contextlib import contextmanager
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import uuid

if not __debug__:
    raise RuntimeError("Run this verification with assertions enabled")


@contextmanager
def player(binary, root):
    name = "A75Settings-" + uuid.uuid4().hex
    pipe = Path(r"\\.\pipe") / name
    args = [binary, "--headless-test", "--pipe", name, "--root", root, "--state-dir", root / "state"]
    with subprocess.Popen(args, cwd=root, creationflags=subprocess.CREATE_NO_WINDOW) as process:
        def call(action, **fields):
            deadline = time.monotonic() + 10
            while True:
                try:
                    stream = pipe.open("r+b", buffering=0)
                    break
                except OSError:
                    if process.poll() is not None or time.monotonic() > deadline:
                        raise
                    time.sleep(.02)
            with stream:
                request = dict(action=action, expectedRuntimeRoot=str(root), expectedPlayerPid=process.pid, **fields)
                stream.write(json.dumps(request).encode() + b"\n")
                reply = json.loads(stream.readline())
            assert reply["ok"], reply
            return reply["result"]

        try:
            status = call("status")
            assert status["playerPid"] == process.pid and status["headless"] and not status["rawInputRegistered"]
            yield call
        finally:
            try:
                if process.poll() is None:
                    call("stop")
                code = process.wait(timeout=7)
                assert code == 0, code
            finally:
                if process.poll() is None:
                    process.kill()


def exercise(binary, source, root):
    for path in ("assets/defaults/fm-calibration.json", "existing-resources/finalmouse/action75-ue-keymap.json"):
        (root / path).parent.mkdir(parents=True)
        shutil.copyfile(source / path, root / path)
    (root / "wallpapers-native").mkdir()
    (root / "state").mkdir()
    file = root / "state/native-player.json"
    binding = dict(monitorDevice="A", monitorTargetPath="port-A", monitorTargetSerial="serial-A")
    prefs = dict(paused=True, visible=False, exclusiveDisplay=True, hideKeyboardTaskbar=True,
                 gameInputEnabled=True, deviceGroup="private-device")
    initial = dict(version=1, packId="unavailable-pack", **prefs, **binding)

    def output(call, name):
        return call("testMonitor", device=name, targetPath="port-" + name, targetSerial="serial-" + name,
                    primary=False, width=1920, height=720)

    # Damage exactly one field. Unrelated preferences, even a temporarily
    # unavailable wallpaper and the binding, survive a normal settings save.
    for key, bad, default in (
        ("paused", "false", False),
        ("visible", 0, True),
        ("gameInputEnabled", 1, False),
        ("exclusiveDisplay", None, False),
        ("hideKeyboardTaskbar", [], False),
        ("deviceGroup", {}, "VID_1CA6&PID_1A0B"),
        ("deviceGroup", "d" * 1025, "VID_1CA6&PID_1A0B"),
        ("packId", 1, ""),
        ("packId", "../invalid", ""),
    ):
        file.write_text(json.dumps(dict(initial, **{key: bad})), encoding="utf-8")
        expected = dict(initial, **{key: default})
        with player(binary, root) as call:
            state = call("status")
            for pref in prefs:
                assert state[pref] == expected[pref], (key, pref, state[pref])
            assert not output(call, "B")["monitorConnected"], key
            assert output(call, "A")["monitorConnected"], key
            call("setSettings", settings={"fps": 60})
        saved = json.loads(file.read_text(encoding="utf-8"))
        assert all(saved[k] == v for k, v in expected.items()), (key, saved)

    # An old serial can point to another port, and an old path can now
    # belong to a different display. Never salvage half of a broken binding.
    damaged = [dict(initial, **{key: bad}) for key, bad in (
        ("monitorDevice", False), ("monitorDevice", "x" * 1025), ("monitorDevice", ""),
        ("monitorTargetPath", []), ("monitorTargetPath", "x" * 1025), ("monitorTargetPath", ""),
        ("monitorTargetPath", "port-A\0truncated"),
        ("monitorTargetSerial", {}), ("monitorTargetSerial", "x" * 129),
    )]
    damaged.extend({k: v for k, v in initial.items() if k != field} for field in binding)
    cases = [(json.dumps(case), True) for case in damaged]
    cases.extend([("[]", False), ("{", False)])
    for document, recoverable in cases:
        file.write_text(document, encoding="utf-8")
        for attempt in range(2):
            with player(binary, root) as call:
                assert not call("status")["monitorConnected"], (attempt, document)
                for name in ("B", "A"):
                    state = output(call, name)
                    assert not state["monitorConnected"] and not state["outputReady"], (attempt, name, document)
                call("setSettings", settings={"fps": 60})
            saved = json.loads(file.read_text(encoding="utf-8"))
            assert all(saved[k] == "" for k in binding), saved
            if recoverable:
                assert all(saved[k] == v for k, v in prefs.items()), saved
                assert saved["packId"] == initial["packId"], saved

    # EDID serial numbers may legitimately be unavailable.
    file.write_text(json.dumps(dict(initial, monitorTargetSerial="")), encoding="utf-8")
    with player(binary, root) as call:
        assert not output(call, "B")["monitorConnected"]
        assert output(call, "A")["monitorConnected"]


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="a75-settings-") as temporary:
        exercise(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(temporary).resolve())
