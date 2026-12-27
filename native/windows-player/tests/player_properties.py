"""Black-box regression traces against a disposable headless Action75Native."""
import argparse
import io
import json
import itertools
import os
from pathlib import Path
import shutil
import sys
import tempfile
import threading
import time
import uuid
from contextlib import contextmanager
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tools"))
import release_qa_gui as win


def require(condition, rule, detail):
    if not condition:
        raise AssertionError(rule, detail)


def prepare(root):
    state = root / "state"
    state.mkdir()
    (state / "native-player.json").write_text(json.dumps(dict(
        monitorDevice="A", monitorTargetPath="A", monitorTargetSerial="test-keyboard")))
    for path in ("assets/defaults/fm-calibration.json",
                 "existing-resources/finalmouse/action75-ue-keymap.json"):
        (root / path).parent.mkdir(parents=True)
        shutil.copyfile(ROOT / path, root / path)


@contextmanager
def player(binary, root):
    name = uuid.uuid4().hex
    desktop = win.checked(win.create_desktop(name, None, None, 0, 0x1ff, None))
    try:
        args = [binary, "--headless-test", "--root", root, "--state-dir", root / "state",
                "--pipe", name]
        with win.installer_on_desktop(args, root, SimpleNamespace(desktop=name)) as proc:
            # Bound blocking pipe reads even if the host deadlocks. Only our child is owned.
            watchdog = threading.Timer(90, win.terminate, (proc.handle, 71))
            watchdog.start()
            try:
                client = Client(Path(r"\\.\pipe") / name, proc, root)
                status = client.call("testMonitor", device="A", width=640, height=360)
                require(status["headless"] and status["monitorConnected"]
                        and not status["rawInputRegistered"], "isolated monitor", status)
                yield client
                client.call("stop")
                require(win.wait_for_process(proc, 5) == 0, "clean shutdown", proc.pid)
            finally:
                watchdog.cancel()
                watchdog.join()
    finally:
        win.close_desktop(desktop)


class Client:
    def __init__(self, endpoint, proc, root):
        self.endpoint = endpoint
        self.proc = proc
        self.peer = dict(expectedPlayerPid=proc.pid, expectedRuntimeRoot=str(root))

    def exchange(self, action, *, suffix=b"", **fields):
        data = json.dumps(dict(self.peer, action=action) | fields).encode() + suffix + b"\n"
        deadline = time.monotonic() + 10
        while True:
            try:
                stream = self.endpoint.open("r+b", buffering=0)
                break
            except OSError:
                if time.monotonic() >= deadline or not win.wait(self.proc.handle, 0):
                    raise
                time.sleep(.01)
        with stream:
            require(stream.write(data) == len(data), "short IPC write", action)
            with io.BufferedReader(stream) as reader:
                return json.loads(reader.readline(65537))

    def call(self, action="status", **fields):
        reply = self.exchange(action, **fields)
        require(reply["ok"], action, reply.get("error"))
        return reply["result"]


def malformed(client):
    before = client.call()["paused"]
    action = "resume" if before else "pause"
    for suffix in (b"garbage", b"\0garbage"):
        reply = client.exchange(action, suffix=suffix)
        after = client.call()["paused"]
        require(reply["ok"] is False and after == before, "invalid line changed playback",
                (suffix, reply["ok"], before, after))
    require(client.call(action, note="escaped\0text")["paused"] != before,
            "valid escaped JSON", action)
    client.call("pause" if before else "resume")


def check_controls(binary, root):
    # Breadth-first traces make the first failing prefix a minimal witness.
    # Neither changing visibility nor asking twice changes the pause state.
    actions = {"pause": ("paused", True), "resume": ("paused", False),
               "hide": ("visible", False), "show": ("visible", True)}
    expected = {"visible": True, "paused": False}
    count = 0
    for depth in range(1, 4):
        with player(binary, root) as client:
            status = client.call()
            require(all(status[k] == v for k, v in expected.items()), "restart", expected)
            for path in itertools.product(actions, repeat=depth):
                client.call("resume")
                client.call("show")
                expected.update(visible=True, paused=False)
                for index, action in enumerate(path):
                    key, value = actions[action]
                    expected[key] = value
                    ack = client.call(action)
                    observed = client.call()
                    for state in (ack, observed):
                        require(all(state[k] == v for k, v in expected.items()),
                                "independent playback controls",
                                (path[:index + 1], expected, state["paused"], state["visible"]))
                    count += 1
            # Leave a non-default state for the next independent process.
            client.call("pause")
            client.call("hide")
            expected.update(paused=True, visible=False)
    print(f"PASS {count} playback control transitions and restart persistence")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="a75-trace-") as temp:
        os.environ.update(TEMP=temp, TMP=temp)
        prepare(Path(temp))
        with player(options.binary.resolve(), Path(temp)) as client:
            malformed(client)
        check_controls(options.binary.resolve(), Path(temp))
    print("PASS IPC framing")
