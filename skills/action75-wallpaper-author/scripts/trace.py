"""Exercise a pack with isolated keyboard events and read back real frames at chosen times."""
import argparse
from contextlib import contextmanager
import json
import re
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import uuid


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2), encoding="utf-8")


NATIVE_COMPONENTS = ("Action75Native.exe", "Action75WallpaperWorker.exe",
                     "Action75DataWorker.exe", "Action75GameInput.exe")


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def stage_runtime(root, player, pack, official_fixture=False):
    # Canonical official origin is the test installation's own binary/pack
    # layout. Merely cloning a pack to an arbitrary directory is not official.
    pack_id = json.loads((pack / "manifest.json").read_text(encoding="utf-8-sig"))["id"]
    if not isinstance(pack_id, str) or not re.fullmatch(r"[A-Za-z0-9_-]{1,80}", pack_id):
        raise ValueError("Invalid fixture pack ID")
    source = player.resolve(strict=True)
    runtime = root / "dist/Action75Native"
    runtime.mkdir(parents=True)
    for name in NATIVE_COMPONENTS:
        original = source if name == NATIVE_COMPONENTS[0] else source.with_name(name)
        if not original.is_file():
            raise FileNotFoundError(original)
        target = runtime / name
        old_digest = digest(original)
        shutil.copy2(original, target)
        if digest(target) != old_digest:
            raise ValueError(f"Changed test executable: {original}")
    # No trust changes or synthetic approvals; the real offline authority
    # classifies the staged copy by exact bytes and canonical origin.
    shutil.copytree(pack, root / "wallpapers-native" / (pack_id if official_fixture else "candidate"))
    return runtime / NATIVE_COMPONENTS[0], pack_id


def execution_policy(player, root, state, pack_id, fixture_execution_mode):
    def call(action, **fields):
        reply = subprocess.run([str(player), "--root", str(root), "--state-dir", str(state),
                                "--execution-policy-command", json.dumps(dict(action=action, **fields))],
                               capture_output=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
                               cwd=root)
        decoded = json.loads(reply.stdout.decode("utf-8-sig")) if reply.stdout else {}
        if reply.returncode or not decoded.get("ok"):
            raise RuntimeError(f"Execution policy {action}: {decoded.get('error') or reply.stderr}")
        return decoded["result"]
    policy = call("getPackExecutionPolicy", packId=pack_id)
    if policy["packId"] != pack_id:
        raise RuntimeError(f"Wrong fixture policy: {policy}")
    if policy["capability"] != "externalExecutable":
        if policy["decision"] != "ordinary" or policy["capability"] not in ("official", "builtin", "dataOnly"):
            raise RuntimeError(f"Unexpected fixture authority: {policy}")
        return policy
    if fixture_execution_mode not in ("sandbox", "ordinary"):
        raise RuntimeError("External executable fixture requires explicit --fixture-execution-mode; no execution occurred")
    if policy["decision"] != "needsDecision" or len(policy.get("revisionDigest", "")) != 64 or not policy.get("revision"):
        raise RuntimeError(f"Unexpected external fixture policy: {policy}")
    approved = call("setPackExecutionPolicy", packId=pack_id, mode=fixture_execution_mode,
                    revisionDigest=policy["revisionDigest"], revision=policy["revision"])
    if (approved["decision"] != fixture_execution_mode or
            any(approved.get(k) != policy[k] for k in ("packId","capability","revisionDigest","revision"))):
        raise RuntimeError(f"Fixture revision approval mismatch: {approved}")
    return approved


@contextmanager
def session(player, host_root, pack, hardware=False, *, perf_stats=False, fixture_execution_mode=None,
            official_fixture=False, synthetic_keyboard=False):
    with tempfile.TemporaryDirectory(prefix="Action75-frames-") as scratch:
        root = Path(scratch)
        state = root / "test-state"
        state.mkdir()
        installed, pack_id = stage_runtime(root, player, pack, official_fixture)
        for rel in ("assets/defaults/fm-calibration.json", "existing-resources/finalmouse/action75-ue-keymap.json"):
            target = root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(host_root / rel, target)
        (root / "data").mkdir()
        shutil.copy2(root / "assets/defaults/fm-calibration.json",root / "data/fm-calibration.json")
        settings = {"version": 1, "packId": pack_id}
        if synthetic_keyboard:
            settings.update(monitorDevice="A", monitorTargetPath="A", monitorTargetSerial="test-keyboard")
        write_json(state / "native-player.json", settings)
        policy = execution_policy(installed, root, state, pack_id, None if official_fixture else fixture_execution_mode)
        if official_fixture and policy["capability"] not in ("official", "builtin"):
            raise RuntimeError(f"Frozen official fixture is not official in this build: {policy}")
        write_json(state / "trace-execution-policy.json", policy)
        cli = [str(installed), "--root", str(root), "--pipe", "Author-" + uuid.uuid4().hex]
        process = subprocess.Popen(cli + ["--headless-test", "--state-dir", str(state)] +
                                   (["--headless-hardware"] if hardware else []) +
                                   (["--perf-stats"] if perf_stats else []),
                                   creationflags=subprocess.CREATE_NO_WINDOW)
        def call(action, **fields):
            request = dict(action=action, expectedRuntimeRoot=str(root), expectedPlayerPid=process.pid, **fields)
            reply = subprocess.run(cli + ["--command", json.dumps(request)],
                                   capture_output=True, timeout=10, creationflags=subprocess.CREATE_NO_WINDOW)
            message = json.loads(reply.stdout.decode("utf-8-sig")) if reply.stdout else {}
            if reply.returncode or not message.get("ok"):
                raise RuntimeError(f"{action}: {message.get('error') or reply.stderr or reply.returncode}")
            return message["result"]
        try:
            deadline = time.monotonic() + 12
            while True:
                try:
                    status = call("status")
                    break
                except RuntimeError:
                    if process.poll() is not None or time.monotonic() >= deadline:
                        raise
                    time.sleep(.05)
            if status.get("playerPid") != process.pid or not status.get("headless"):
                raise RuntimeError("Wrong offscreen player identity")
            call("selectPack", id=pack_id)
            yield call, state, pack_id
        finally:
            if process.poll() is None:
                try:
                    call("stop")
                    process.wait(timeout=3)
                except (RuntimeError, OSError, subprocess.SubprocessError):
                    process.kill()
                    process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("player", "host-root", "pack", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--values", default="{}", help="JSON patch keyed by the author's control IDs")
    parser.add_argument("--code", default="KeyG")
    parser.add_argument("--keys", type=int, default=1)
    parser.add_argument("--frames-ms", type=int, nargs="+", default=[100, 450, 1000])
    parser.add_argument("--hardware", action="store_true")
    parser.add_argument("--fixture-execution-mode", choices=("sandbox","ordinary"),
                        help="Explicit approval for this disposable external test fixture only")
    parser.add_argument("--official-fixture", action="store_true",
                        help="Verify exact release fixture at canonical test-install path")
    args = parser.parse_args()
    if args.keys < 1 or min(args.frames_ms) < 0:
        parser.error("Supply positive key count and nonnegative capture times")
    args.output.mkdir(parents=True, exist_ok=True)
    with session(args.player, args.host_root, args.pack, args.hardware, fixture_execution_mode=args.fixture_execution_mode, official_fixture=args.official_fixture) as (call, state, pack_id):
        values = json.loads(args.values)
        if values:
            call("setPackSettings", id=pack_id, values=values)
        keys = [call("testTrigger", code=args.code) for _ in range(args.keys)]
        start = time.monotonic()
        frames = []
        for t in sorted(set(args.frames_ms)):
            time.sleep(max(0, t / 1000 - (time.monotonic() - start)))
            elapsed = time.monotonic() - start
            ack = call("testFrame")
            name = f"frame-{t:05}.png"
            shutil.copy2(state / "test-frame.png", args.output / name)
            frames.append(dict(file=name, elapsedSeconds=elapsed, **ack))
        write_json(args.output / "trace.json", dict(pack=pack_id, keys=keys, frames=frames))


if __name__ == "__main__":
    main()
