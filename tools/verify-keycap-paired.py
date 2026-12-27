"""Windows-only paired Keycap Glow verification through the actual player.

Use frozen same pack for player A/B (exact digest), then run separately with changed
pack for compatibility. No synthetic GPU/timing values. Never attaches to production.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import time

from keycap_contract import (assert_cadence, assert_comparable, assert_effective,
                             assert_key_response, assert_transition, quantiles, require)

ROOT = Path(__file__).resolve().parents[1]
TRACE = ROOT / "skills/action75-wallpaper-author/scripts/trace.py"
KEYS = ("KeyA", "Fn")
SIZE = (1920, 720)
FROZEN = {"flowSpeed": .45, "ambient": .35, "outline": .22, "backgroundStyle": 0,
          "design": 0, "offsetX": 0, "offsetY": 0, "scaleX": 1, "scaleY": 1,
          "brightness": 1.1, "intensity": 1, "foregroundOpacity": 100,
          "backgroundOpacity": 100, "attack": .045, "hold": .07, "release": .65}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def pack_digest(pack):
    entries = sorted((str(p.relative_to(pack)).replace("\\", "/"), digest(p))
                     for p in pack.rglob("*") if p.is_file())
    return hashlib.sha256(json.dumps(entries, separators=(",", ":")).encode()).hexdigest()


def poll(fn, label, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = fn()
        if value is not None:
            return value
        time.sleep(.025)
    raise AssertionError(f"Timed out: {label}")


def commit(call, pack_id, expected):
    before = call("getPackSettings", id=pack_id)
    reply = call("setPackSettings", id=pack_id, expectedRevision=before["revision"], values=expected)
    assert_effective(expected, reply["values"])
    profile = call("getPackSettings", id=pack_id)
    assert_effective(expected, profile["values"])
    require(profile == reply, "Set/get profile mismatch")
    poll(lambda: profile if (s := call("status"))["packSettingsRevision"] == profile["revision"]
         and not s["packSettingsPending"] else None, "effective active revision")
    return profile


def capture(call, state):
    from PIL import Image
    receipt = call("testFrame")
    with Image.open(state / "test-frame.png") as frame:
        return receipt, frame.convert("RGB")


def peak(a, b):
    from PIL import ImageChops
    return max(hi for _, hi in ImageChops.difference(a, b).getextrema())


def bounds(image, key, layout, pad=8):
    # Include cap feathering, while leaving distant control key unaffected.
    k = next(k for k in layout["keys"] if k["code"] == key)["boundsPx"]
    w, h = image.size
    return (max(0, int((k["left"] - pad) * w / 1920)),
            max(0, int((k["top"] - pad) * h / 720)),
            min(w, int((k["right"] + pad) * w / 1920)),
            min(h, int((k["bottom"] + pad) * h / 720)))


def roi(image, key, layout):
    return image.crop(bounds(image,key,layout))


def interior_gain(initial, image, key, layout):
    # Default style's traveling ambient rim is not the key pulse. Measure
    # center luminance, which excludes the rim and is filled by the pulse pool.
    from PIL import ImageStat
    box = bounds(image,key,layout,pad=-28)
    def mean(frame):
        return ImageStat.Stat(frame.crop(box).convert("L")).mean[0]
    return mean(image)-mean(initial)


def outside_peak(initial,image,key,layout):
    from PIL import ImageChops, ImageDraw
    diff = ImageChops.difference(initial,image)
    ImageDraw.Draw(diff).rectangle(bounds(image,key,layout),fill=(0,0,0))
    return max(hi for _,hi in diff.getextrema())


def ready(call, pack_id):
    def check():
        s = call("status")
        return s if (s["packId"] == pack_id and s["nativeWorkerPid"] and
                     s["outputReady"] and not s["restoringWallpaper"] and not s["error"]) else None
    return poll(check, "initial output", 45)


def resize(call, state, pack_id, size, policy):
    before = ready(call, pack_id)
    call("testResize", width=size[0], height=size[1])
    def complete():
        s = call("status")
        if (s["restoringWallpaper"] or not s["outputReady"] or
                s["framesRendered"] <= before["framesRendered"] or
                (s["outputWidth"], s["outputHeight"]) != size):
            return None
        receipt, image = capture(call, state)
        if image.size == size and receipt["framesRendered"] > before["framesRendered"]:
            return s, receipt
    after, receipt = poll(complete, "fresh correctly-sized frame", 45)
    assert_transition(before, after, size, worker_policy=policy)
    return {"before": before, "after": after, "capture": receipt}


def processes(status):
    import psutil
    pids = {status[k] for k in ("playerPid", "nativeWorkerPid", "mediaBackgroundWorkerPid") if status.get(k)}
    return {p: psutil.Process(p) for p in sorted(pids)}


def resources(procs):
    result = {}
    for pid, p in procs.items():
        m = p.memory_info()
        cpu = p.cpu_times()
        result[str(pid)] = {"created": p.create_time(), "residentBytes": m.rss,
                            "privateBytes": m.private, "cpuSeconds": cpu.user + cpu.system}
    return result


def gpu_counters(pids):
    """Windows PDH per-PID memory counters. Explicitly unavailable if unsupported;
    do not replace missing DX12 worker measurements with host GPU or zero."""
    cmd = (r"(Get-Counter '\GPU Process Memory(*)\Dedicated Usage','\GPU Process Memory(*)\Shared Usage').CounterSamples | "
           "Select-Object InstanceName,Path,CookedValue | ConvertTo-Json -Compress")
    try:
        proc = subprocess.run(["powershell.exe", "-NoProfile", "-Command", cmd],
                              capture_output=True, text=True, timeout=15, check=True)
        rows = json.loads(proc.stdout)
        result = {str(pid): [] for pid in pids}
        for row in rows if isinstance(rows, list) else [rows]:
            for pid in pids:
                if row["InstanceName"].lower().startswith(f"pid_{pid}_"):
                    result[str(pid)].append(row)
        return {"scope": "per-PID/per-adapter raw PDH samples; do not sum adapters", "samples": result,
                "available": all(result.values())}
    except (OSError, ValueError, subprocess.SubprocessError) as e:
        return {"available": False, "reason": str(e)}


def cadence(call, state, seconds=2):
    call("perfReset")
    start, a = capture(call, state)
    s = call("status")
    procs = processes(s)
    begin_mem = resources(procs)
    begin = time.monotonic()
    time.sleep(seconds)
    end, b = capture(call, state)
    elapsed = time.monotonic() - begin
    finish_mem = resources(procs)
    perf = call("perfRead")
    require(set(procs) == set(processes(perf["status"])), "Process route changed during sample")
    require(all(begin_mem[k]["created"] == finish_mem[k]["created"] for k in begin_mem), "PID recycled")
    return {"seconds": elapsed, "frames": end["framesRendered"] - start["framesRendered"],
            "peak": peak(a, b), "start": start, "end": end, "beforeResources": begin_mem,
            "afterResources": finish_mem, "perf": perf, "gpuProcessMemory": gpu_counters(procs)}


def active_workload(call):
    # No frame readback during timed workload: diagnostic PNG copies stall GPU.
    # Record actual command timing, don't silently treat intended rate as achieved.
    keys = ("KeyA", "KeyL", "Fn", "KeyG") * 10
    call("perfReset")
    status = call("status")
    procs = processes(status)
    begin_mem = resources(procs)
    start = time.monotonic()
    samples = []
    for i,key in enumerate(keys):
        time.sleep(max(0, start + i * .05 - time.monotonic()))
        sent = time.monotonic() - start
        accepted = call("testTrigger", code=key)["acceptedTriggers"]
        samples.append({"key":key, "sentSeconds":sent, "accepted":accepted})
    time.sleep(max(0, start + len(keys)*.05 - time.monotonic()))
    elapsed = time.monotonic() - start
    finish = call("status")
    finish_mem = resources(procs)
    perf = call("perfRead")
    require(set(procs) == set(processes(finish)), "Process changed during active window")
    require(all(begin_mem[k]["created"] == finish_mem[k]["created"] for k in begin_mem), "PID recycled")
    require(all(x["accepted"] == 1 for x in samples), "Active input dropped")
    return {"seconds":elapsed, "inputs":samples, "frames":finish["framesRendered"]-status["framesRendered"],
            "fps":(finish["framesRendered"]-status["framesRendered"])/elapsed,
            "beforeResources":begin_mem,"afterResources":finish_mem,
            "perf":perf,"gpuProcessMemory":gpu_counters(procs)}


def pulse(call, state, layout, key, rest, animated, out):
    # Explicit untriggered reference; static mode requires pixel-local wake.
    before, initial = capture(call, state)
    if not animated:
        require(peak(rest, initial) == 0, "Static scene did not return to baseline")
    receipt = call("testTrigger", code=key)
    require(receipt["acceptedTriggers"] == 1, "Input rejected")
    remote = "KeyL" if key != "KeyL" else "KeyA"
    # Keep polling until both real receipt and visual evidence arrive.
    def await_effect():
        r, image = capture(call, state)
        first = r.get("firstFrameAfterTrigger")
        if not first or first["frameNumber"] <= before["framesRendered"]:
            return None
        local = peak(roi(initial, key, layout), roi(image, key, layout))
        other = peak(roi(initial, remote, layout), roi(image, remote, layout))
        gain = interior_gain(initial, image, key, layout)
        remote_gain = interior_gain(initial, image, remote, layout)
        outside = outside_peak(initial,image,key,layout)
        if (local >= 16 and local > other and gain >= 8 and gain > remote_gain+4
                and (animated or outside == 0)):
            return r, image, first, local, other, gain, remote_gain, outside
    r, image, first, local, other, gain, remote_gain, outside = poll(await_effect, f"{key} local visible effect", 3)
    result = {"key": key, "accepted": receipt["acceptedTriggers"],
              "beforeFrame": before["framesRendered"], "firstFrame": first["frameNumber"],
              "capturedFrame": r["framesRendered"], "milliseconds": first["milliseconds"],
              "localPeak": local, "remotePeak": other, "centerGain": gain, "remoteCenterGain": remote_gain,
              "outsidePeak": outside, "animated": animated, "receipt": receipt}
    assert_key_response(result)
    image.save(out)
    time.sleep(1.0)
    if not animated:
        poll(lambda: True if peak(rest, capture(call, state)[1]) == 0 else None, "key release back to static")
    return result


def identity(source, receipt, player, revision):
    # Validate existing release receipt against actual supplied source tree + all
    # distribution executables, rather than treating a user-supplied label as proof.
    from release_build import validate_receipt, PLAYER
    build, binaries = validate_receipt(source.resolve(), receipt.resolve())
    require(player.resolve() == binaries[PLAYER].resolve(), "Player differs from build receipt")
    return {"sourceRevision": revision, "sourceSha256": build["sourceSha256"],
            "buildReceiptSha256": digest(receipt), "binaryDigests": build["sha256"]}


def exercise(args, player, provenance, label, worker_policy):
    output = args.output / label
    output.mkdir()
    spec = importlib.util.spec_from_file_location("action75_trace", TRACE)
    trace = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(trace)
    wall = args.pack
    manifest = json.loads((wall / "manifest.json").read_text(encoding="utf-8-sig"))
    require(manifest["id"] == "keycap-glow", "Wrong pack")
    layout = json.loads((wall / "layout.json").read_text(encoding="utf-8-sig"))
    evidence = {**provenance, "packId": manifest["id"], "packDigest": pack_digest(wall),
                "size": list(SIZE), "hardware": args.hardware, "keySequence": list(KEYS),
                "sampleCount": args.samples, "resizePolicy": worker_policy, "modes": {}}
    with trace.session(player, ROOT, wall, args.hardware, perf_stats=True, official_fixture=True) as (call, state, pack_id):
        evidence["executionPolicy"] = json.loads((state/"trace-execution-policy.json").read_text(encoding="utf-8"))
        s = ready(call, pack_id)
        require(s["headlessHardware"] == args.hardware and not s["inputElevated"] and not s["paused"] and s["visible"], "Wrong test routing")
        evidence["resize"] = []
        if (s["outputWidth"], s["outputHeight"]) != SIZE:
            evidence["resize"].append(resize(call, state, pack_id, SIZE, worker_policy))
        s = ready(call, pack_id)
        evidence.update(adapter=s["gpuAdapter"], adapterLuid=s["gpuAdapterLuid"], renderer=s["renderer"],
                        executionMode=s["nativeExecutionMode"], fpsLimit=s["renderFpsLimit"])
        for mode, flow in (("static", 0), ("animated", .45)):
            expected = dict(FROZEN, flowSpeed=flow)
            profile = commit(call, pack_id, expected)
            time.sleep(.95)
            _, rest = capture(call, state)
            require(rest.size == SIZE, "Wrong pixel dimensions")
            rest.save(output / f"{mode}-initial.png")
            run = evidence["modes"][mode] = {"effective": profile["values"], "profileRevision": profile["revision"],
                                             "before": cadence(call, state), "samples": []}
            if mode == "static":
                require(run["before"]["frames"] == 0 and run["before"]["peak"] == 0, "Static not settled")
            for i in range(args.samples):
                for key in KEYS:
                    run["samples"].append(pulse(call, state, layout, key, rest, mode == "animated",
                                                output / f"{mode}-{key}-{i:02}.png"))
            run["after"] = cadence(call, state)
            run["latency"] = {k: quantiles([r["milliseconds"] for r in run["samples"] if r["key"] == k]) for k in KEYS}
            run["active"] = active_workload(call)
            time.sleep(1.0)
            assert_effective(expected, call("getPackSettings", id=pack_id)["values"])
        assert_cadence(evidence["modes"]["static"]["before"], evidence["modes"]["animated"]["before"])
        assert_cadence(evidence["modes"]["static"]["after"], evidence["modes"]["animated"]["after"])
        # Resize under static profile and require a new real frame, then local
        # response at the new dimensions (so stale frame/old worker can't pass).
        commit(call, pack_id, dict(FROZEN, flowSpeed=0))
        evidence["resize"].append(resize(call, state, pack_id, (1600,600), worker_policy))
        time.sleep(.95)
        _, resized = capture(call, state)
        evidence["resizedKey"] = pulse(call, state, layout, "KeyA", resized, False, output/"resized-key.png")
    evidence["isolatedScratchRemoved"] = not state.parent.exists()
    require(evidence["isolatedScratchRemoved"], "Leaked isolated state")
    (output / "result.json").write_text(json.dumps(evidence, indent=2), encoding="utf-8")
    return evidence


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("baseline-player", "candidate-player", "baseline-source", "candidate-source",
                 "baseline-receipt", "candidate-receipt", "pack", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    for name in ("baseline-revision", "candidate-revision"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--baseline-resize-policy", choices=("restart","reuse","either"), default="restart")
    parser.add_argument("--candidate-resize-policy", choices=("restart","reuse","either"), default="restart")
    parser.add_argument("--samples", type=int, default=10)
    parser.add_argument("--hardware", action="store_true")
    args = parser.parse_args()
    if sys.platform != "win32":
        parser.error("Real Windows player needed; run portable test-keycap-contract.py for helper tests")
    require(5 <= args.samples <= 100, "Use 5–100 samples per key and mode")
    args.output.mkdir(parents=True, exist_ok=False)
    base_id = identity(args.baseline_source, args.baseline_receipt, args.baseline_player, args.baseline_revision)
    new_id = identity(args.candidate_source, args.candidate_receipt, args.candidate_player, args.candidate_revision)
    baseline = exercise(args, args.baseline_player.resolve(), base_id, "baseline", args.baseline_resize_policy)
    candidate = exercise(args, args.candidate_player.resolve(), new_id, "candidate", args.candidate_resize_policy)
    for mode in ("static", "animated"):
        a, b = (r["modes"][mode]["active"] for r in (baseline, candidate))
        require(abs(a["seconds"]-b["seconds"]) <= .05*max(a["seconds"],b["seconds"]), "Active schedule duration differs by >5%")
        require(all(abs(x["sentSeconds"]-y["sentSeconds"]) <= .05 for x,y in zip(a["inputs"],b["inputs"])), "Active command schedules differ by >50ms")
        assert_comparable(dict(baseline, effective=baseline["modes"][mode]["effective"]),
                          dict(candidate, effective=candidate["modes"][mode]["effective"]))
    result = {"checkedComparable": True, "scope": "offscreen submission and localized captured pixels, not physical-display latency",
              "hardware": args.hardware, "timings": {mode: {label: report["modes"][mode]["latency"]
                                                           for label, report in (("baseline",baseline),("candidate",candidate))}
                                                    for mode in ("static","animated")}}
    (args.output/"comparison.json").write_text(json.dumps(result,indent=2),encoding="utf-8")


if __name__ == "__main__":
    main()
