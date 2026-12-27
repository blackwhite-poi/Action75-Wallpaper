"""Pure evidence checks for real Action75 tests. No platform or renderer assumptions."""
import math
import statistics


def require(ok, message):
    if not ok:
        raise AssertionError(message)


def assert_effective(expected, readback):
    """Check requested *and read-back* values, including bool/numeric separation."""
    require(isinstance(readback, dict), "Missing effective profile")
    for key, value in expected.items():
        actual = readback.get(key)
        if isinstance(value, (float, int)) and not isinstance(value, bool):
            equal = (isinstance(actual, (float, int)) and not isinstance(actual, bool)
                     and math.isclose(value, actual, rel_tol=1e-7, abs_tol=1e-7))
        else:
            equal = type(actual) is type(value) and actual == value
        require(equal, f"Effective {key}: expected {value!r}, got {actual!r}")


def assert_transition(before, after, size, *, worker_policy="restart"):
    require(worker_policy in ("restart", "reuse", "either"), "Unknown worker policy")
    require(after["playerPid"] == before["playerPid"], "Wrong player")
    require(after["packId"] == before["packId"], "Wrong pack after resize")
    require(after["packSettingsRevision"] == before["packSettingsRevision"], "Lost profile")
    require(after["outputReady"] and not after["restoringWallpaper"], "Output not ready")
    require(not after["error"], f"Output error: {after['error']}")
    require((after["outputWidth"], after["outputHeight"]) == tuple(size), "Wrong output size")
    require(after["framesRendered"] > before["framesRendered"], "No new frame")
    old, new = before["nativeWorkerPid"], after["nativeWorkerPid"]
    require(old > 0 and new > 0, "Missing worker")
    if worker_policy == "restart":
        require(new != old, "Expected new worker")
    if worker_policy == "reuse":
        require(new == old, "Expected reused worker")


def assert_key_response(sample):
    require(sample["accepted"] == 1, "Input not accepted exactly once")
    require(sample["firstFrame"] > sample["beforeFrame"], "Stale first-frame receipt")
    require(sample["capturedFrame"] >= sample["firstFrame"], "Stale pixel readback")
    require(math.isfinite(sample["milliseconds"]) and sample["milliseconds"] >= 0,
            "Invalid first-submit latency")
    require(sample["localPeak"] >= 16, "No visible effect in target key")
    require(sample["localPeak"] > sample["remotePeak"], "Effect not localized to target key")
    require(sample["centerGain"] >= 8 and sample["centerGain"] > sample["remoteCenterGain"] + 4,
            "Target key interior did not brighten relative to remote control")
    if not sample["animated"]:
        require(sample["outsidePeak"] == 0, "Static trigger changed pixels outside target")


def quantiles(values):
    require(bool(values) and all(math.isfinite(v) and v >= 0 for v in values), "Invalid samples")
    return {"count": len(values), "p50": statistics.median(values),
            "p95": sorted(values)[math.ceil(.95 * len(values)) - 1]}


def assert_comparable(a, b):
    """Comparable pair; executable/commit are intentionally allowed to differ.
    Exact fixture and effective profile, route, hardware and workload do not differ."""
    for name in ("packId", "packDigest", "size", "hardware", "adapter", "adapterLuid",
                 "renderer", "executionMode", "fpsLimit", "keySequence", "sampleCount"):
        require(name in a and name in b and a[name] is not None and a[name] == b[name],
                f"Incomparable {name}: {a.get(name)!r} vs {b.get(name)!r}")
    require(a["effective"] == b["effective"], "Incomparable effective profile")
    for info in (a, b):
        require(isinstance(info.get("sourceRevision"), str) and bool(info["sourceRevision"]),
                "Missing source revision")
        require(bool(info.get("binaryDigests")), "Missing binary provenance")


def assert_cadence(static, animated):
    require(static["frames"] == 0 and static["peak"] == 0, "Static scene did not sleep")
    require(animated["frames"] > 0 and animated["peak"] > 0, "Animated control did not advance")
