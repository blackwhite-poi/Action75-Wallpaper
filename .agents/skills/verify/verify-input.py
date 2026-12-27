"""Verify input response through Action75's isolated native player trace."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import statistics
import subprocess
import time

from PIL import Image, ImageChops


ROOT = Path(__file__).resolve().parents[3]
TRACE = ROOT / "skills/action75-wallpaper-author/scripts/trace.py"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def doctor(player, pack):
    manifest = json.loads((pack / "manifest.json").read_text(encoding="utf-8-sig"))
    if manifest["id"] != "keycap-glow":
        raise ValueError("The first-frame fixture must be the built keycap-glow wallpaper")
    artifacts = [player, player.with_name("Action75WallpaperWorker.exe"), pack / manifest["entry"]]
    return {
        "packId": manifest["id"],
        "artifacts": {str(path.resolve()): digest(path) for path in artifacts},
        "revision": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "sourceDirty": bool(subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT)),
    }


def capture(call, state):
    frame = call("testFrame")
    with Image.open(state / "test-frame.png") as image:
        return frame, image.convert("RGB")


def peak(first, second):
    return max(high for _, high in ImageChops.difference(first, second).getextrema())


def drive(args, evidence):
    spec = importlib.util.spec_from_file_location("action75_trace", TRACE)
    trace = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(trace)
    args.output.mkdir(parents=True, exist_ok=False)
    with trace.session(args.player, ROOT, args.pack, args.hardware, perf_stats=True,
                       fixture_execution_mode=args.fixture_execution_mode,
                       official_fixture=args.official_fixture, synthetic_keyboard=True) as (call, state, pack_id):
        status = call("status")
        if (status["packId"] != pack_id or status["paused"] or not status["visible"]
                or status["headlessHardware"] != args.hardware or status["inputElevated"]):
            raise RuntimeError(f"Player is not ready: {status}")
        # DX12 can acknowledge resize while it is still restoring the worker.
        # Wait for this player's output before applying settings or sampling it.
        pid = status["playerPid"]
        # outputReady includes the display lease. A plain offscreen resize
        # has no monitor on current players. Bind the same synthetic keyboard
        # as the release sweep and retain the outputReady assertion below.
        if status.get("presentation") == "offscreen" and not status["monitorConnected"]:
            status = call("testMonitor", device="A", targetPath="A", targetSerial="test-keyboard",
                          width=1920, height=720, primary=False)
        else:
            status = call("testResize", width=1920, height=720)
        deadline = time.monotonic() + 42
        while status.get("restoringWallpaper"):
            if time.monotonic() >= deadline:
                raise RuntimeError("Wallpaper did not finish restoring after resize")
            time.sleep(0.05)
            status = call("status")
        if (status["playerPid"] != pid or status["packId"] != pack_id or not status["outputReady"]
                or (status["outputWidth"], status["outputHeight"]) != (1920, 720)):
            raise RuntimeError("Offscreen output was not restored at the requested size")
        profile = call("getPackSettings", id=pack_id)
        call("setPackSettings", id=pack_id, expectedRevision=profile["revision"], values={"flowSpeed": 0})
        effective = call("getPackSettings", id=pack_id)
        if (effective["values"].get("flowSpeed") != 0 or
                call("status")["packSettingsRevision"] != effective["revision"]):
            raise AssertionError(f"Static profile not active: {effective}")
        evidence["effectiveProfile"] = effective["values"]
        evidence["effectiveProfileRevision"] = effective["revision"]
        evidence["workload"] = "static flowSpeed=0"
        time.sleep(0.25)
        _, rest = capture(call, state)
        idle_start = call("status")["framesRendered"]
        time.sleep(0.25)
        _, control = capture(call, state)
        evidence["settledIdleFrames"] = call("status")["framesRendered"] - idle_start
        if evidence["settledIdleFrames"] != 0:
            raise AssertionError("Static profile kept rendering")
        if peak(rest, control) != 0:
            raise AssertionError("The untriggered wallpaper pixels are moving")
        rest.save(args.output / "idle.png")

        evidence.update(renderer=status["renderer"], adapter=status["gpuAdapter"],
                        framesPerSecond=status["fps"],
                        hardware=args.hardware, playerPid=status["playerPid"],
                        runtimeRoot=str(state.parent), inputSource="testTrigger",
                        timingEnd="first successful offscreen render submission", samples=[])
        for index in range(args.samples):
            for key in ("KeyA", "Fn"):
                deadline = time.monotonic() + 6
                while True:
                    before, image = capture(call, state)
                    if peak(rest, image) == 0:
                        break
                    if time.monotonic() >= deadline:
                        raise AssertionError("Previous key did not return to the idle image")
                    time.sleep(0.04)

                receipt = call("testTrigger", code=key)
                if receipt["acceptedTriggers"] != 1:
                    raise AssertionError(f"{key} trigger rejected: {receipt}")

                deadline = time.monotonic() + 3
                while True:
                    frame, image = capture(call, state)
                    first = frame.get("firstFrameAfterTrigger")
                    difference = peak(rest, image)
                    if first and first["frameNumber"] > before["framesRendered"]:
                        break
                    if time.monotonic() >= deadline:
                        raise AssertionError(f"{key} has no first submitted frame: {frame}")
                while difference < 16:
                    if time.monotonic() >= deadline:
                        raise AssertionError(f"{key} did not produce a visible pixel change")
                    frame, image = capture(call, state)
                    difference = peak(rest, image)
                name = f"{key}-{index + 1:02}.png"
                image.save(args.output / name)
                evidence["samples"].append(dict(
                    key=key, acceptedTriggers=receipt["acceptedTriggers"], **first,
                    capturedFrame=frame["framesRendered"], peakPixelDifference=difference, file=name,
                ))
    evidence["scratchRemoved"] = not Path(evidence["runtimeRoot"]).exists()
    if not evidence["scratchRemoved"]:
        raise AssertionError("Trace left its isolated runtime behind")
    for key in ("KeyA", "Fn"):
        values = [row["milliseconds"] for row in evidence["samples"] if row["key"] == key]
        evidence[key] = {"medianMs": statistics.median(values), "maxMs": max(values)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["doctor", "first-frame"])
    parser.add_argument("--player", required=True, type=Path)
    parser.add_argument("--pack", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--samples", type=int, default=5)
    parser.add_argument("--hardware", action="store_true")
    parser.add_argument("--fixture-execution-mode", choices=("sandbox","ordinary"),
                        help="Explicit approval for this disposable author fixture")
    parser.add_argument("--official-fixture", action="store_true",
                        help="Verify exact official release pack in canonical isolated layout")
    args = parser.parse_args()
    if args.mode == "first-frame" and (not args.output or not 1 <= args.samples <= 20):
        parser.error("first-frame requires a new --output directory and 1–20 samples per key")
    evidence = doctor(args.player, args.pack)
    if args.mode == "first-frame":
        drive(args, evidence)
        (args.output / "result.json").write_text(json.dumps(evidence, indent=2), encoding="utf-8")
    print(json.dumps(evidence, indent=2))


if __name__ == "__main__":
    main()
