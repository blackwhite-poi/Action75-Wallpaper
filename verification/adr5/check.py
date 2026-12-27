"""Verify Lean and probe public C++ behavior. Run from any directory, Python 3.10+."""
import argparse
import hashlib
import itertools
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
CACHE = HERE / ".toolchain"
HEADER = HERE.parents[1] / "native/windows-player/include/FrameCommit.h"
SELECTION = HEADER.with_name("SelectionCommit.h")
SLOT = HEADER.with_name("PresentationSlot.h")
PROFILE = HEADER.with_name("ProfileRevision.h")
VERSION = "4.8.0"
DIST = "lean-4.8.0-windows"
URL = f"https://github.com/leanprover/lean4/releases/download/v{VERSION}/{DIST}.zip"
DIGEST = "1fcdf243d8f7e9ce36a491d9e7b122ca6526cdf34afeb6f322e03653e865c224"
LOCAL_LEAN = CACHE / DIST / "bin/lean.exe"


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch():
    # An explicit opt-in, confined to this directory. No elan or PATH changes.
    archive = CACHE / (DIST + ".zip")
    if not archive.exists():
        subprocess.run(["curl.exe", "-fsSL", "--retry", "2", "--max-time", "300",
                        "-o", str(archive), URL], check=True)
    if digest(archive) != DIGEST:
        raise ValueError("wrong Lean distribution digest")
    with zipfile.ZipFile(archive) as z:
        for filename in z.namelist():
            module = filename.removeprefix(DIST + "/lib/lean/")
            needed = module.startswith(("Init/", "Lean/Data/")) or module in {
                "Init.olean", "Lean/ImportingFlag.olean", "Lean/Syntax.olean"}
            if (needed and filename.endswith(".olean")) or filename.endswith((
                    "/bin/lean.exe", "/libc++.dll", "/libInit_shared.dll",
                    "/libleanshared.dll", "/zlib1.dll", "/LICENSE", "/LICENSES")):
                z.extract(filename, CACHE)


def invoke(command, data="", *, cwd=HERE):
    return subprocess.run(command, input=data, cwd=cwd, stdout=subprocess.PIPE, text=True,
                          encoding="utf-8", check=True, timeout=90,
                          env=dict(os.environ, TEMP=str(cwd), TMP=str(cwd),
                                   TMPDIR=str(cwd))).stdout


def lean_check(lean, file):
    # Ask Lean itself for dependencies of *every* local theorem in the same run.
    source = (HERE / file).read_text(encoding="utf-8")
    names, scopes = [], []
    for line in source.splitlines():
        if line.startswith("namespace "):
            scopes.append(line.split()[1])
        if line.startswith("end "):
            if line.split()[1] != scopes.pop():
                raise ValueError("unexpected namespace closing")
        if line.startswith("theorem "):
            names.append(".".join([*scopes, line.split()[1]]))
    if not names or scopes or len(names) != len(set(names)):
        raise ValueError("invalid theorem index")
    commands = "".join(f"#print axioms {name}\n" for name in names) + "#eval main\n"
    if file == "Slot.lean":
        commands += (HERE / "slot_paths.lean").read_text(encoding="utf-8")
    try:
        raw = invoke([lean, "-DwarningAsError=true", "--stdin"], source + "\n" + commands, cwd=CACHE)
    except subprocess.CalledProcessError as ex:
        print(ex.stdout)
        raise
    audit = {}
    rows = []
    for line in raw.splitlines():
        if line.startswith("{"):
            rows.append(json.loads(line))
            continue
        match = re.fullmatch(r"'([^']+)' (?:does not depend on any axioms|depends on axioms: \[(.*)\])", line)
        if not match:
            raise ValueError("unrecognized Lean output: " + line)
        deps = sorted(match[2].split(", ")) if match[2] else []
        if set(deps) - {"propext", "Quot.sound", "Classical.choice"}:
            raise ValueError("unexpected proof dependency: " + line)
        audit[match[1]] = deps
    if list(audit) != names or not rows:
        raise ValueError("incomplete Lean audit")
    return rows, audit


def compare_header(rows, compiler):
    phases = ("idle", "due", "drawing", "changed")
    events = ("request", "invalidate", "revoke", "begin", "accepted", "busy", "occluded", "failed")
    expected = list(itertools.product(phases, events))
    if [(r["phase"], r["event"]) for r in rows] != expected:
        raise ValueError("incomplete transition table")
    encoded = "".join(f"{phase} {event}\n" for phase, event in expected)
    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        exe = Path(tmp) / "frame_probe.exe"
        invoke([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(HEADER.parent),
                str(HERE / "frame_probe.cpp"), "-o", str(exe)], cwd=tmp)
        response = invoke([str(exe)], encoded, cwd=tmp).splitlines()
    for r, raw in zip(rows, response, strict=True):
        keys = ["accepted", "canSubmit", "needed", "neededAfterAccept"]
        want = [r["phase"], r["event"], *[str(int(r[k])) for k in keys]]
        if raw.split() != want:
            raise ValueError(f"Lean {want} differs from C++ {raw}")


def compare_selections(rows, compiler):
    # Expand the compact Lean table. Each prefix is replayed from the
    # public initial state, never by setting private C++ members.
    alphabet = "BARarCZF"
    depth = 6
    table = {tuple(row["state"]): row for row in rows}
    states = {(n, a, p) for n in range(depth) for a in range(n + 1)
              for p in (0, 1) if not p or a < n}
    if len(table) != len(rows) or table.keys() != states or any(
            set(row) != set(alphabet) | {"state"} for row in rows):
        raise ValueError("incomplete selection transition table")
    words = ["".join(w) for n in range(depth + 1) for w in itertools.product(alphabet, repeat=n)]
    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        exe = Path(tmp) / "selection_probe.exe"
        invoke([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(SELECTION.parent),
                str(HERE / "selection_probe.cpp"), "-o", str(exe)], cwd=tmp)
        answer = invoke([str(exe)], ".\n" + "\n".join(words[1:]) + "\n", cwd=tmp).splitlines()
    for word, raw in zip(words, answer, strict=True):
        latest = active = pending = reply = 0
        for op in word:
            latest, active, pending, reply = table[latest, active, pending][op]
        expected = f"{word or '.'} {latest} {active} {reply}"
        if raw != expected:
            raise ValueError(f"SelectionCommit mismatch: expected {expected}, received {raw}")
    print(f"SelectionCommit matches {len(words)} traces through depth {depth}, including BABR and BABRA")
    return len(words)


def compare_slot(rows, compiler, paths=None):
    def attempt(a):
        if a is None:
            return "-"
        return f"{a['frame']['ticket']} {a['frame']['epoch']} {a['serial']}"

    def unpack(value):
        if isinstance(value, str):
            return value, {}
        (item,) = value.items()
        return item

    def encode(row):
        op, data = unpack(row["event"])
        if "attempt" in data:
            arg = attempt(data["attempt"])
        elif "frame" in data:
            arg = f"{data['frame']['ticket']} {data['frame']['epoch']} 0"
        else:
            arg = f"{data.get('ticket', 0)} 0 0"
        return f"{row['index']} {op} {arg} {data.get('outcome', '-')}\n"

    def state(s):
        return (f"{s['latest']} {s['epoch']} {s['serial']} {int(s['pending'])} "
                f"{int(s['uncertain'])} {int(s['stopRetry'])} {attempt(s['slot'])} {attempt(s['last'])}")

    def expected(row):
        reply, data = unpack(row["reply"])
        if reply == "issued":
            reply += f" {data['frame']['ticket']} {data['frame']['epoch']}"
        elif reply == "cancelled":
            reply += f" {data['ticket']}"
        elif reply in ("send", "settled"):
            reply += " " + attempt(data["attempt"])
            if "outcome" in data:
                reply += " " + data["outcome"]
        return reply + " | " + state(row["after"])

    # A single mismatched field may never mark an attempt unknown, settle
    # another attempt, or drop the pinned resources. Check every observation.
    def challenges(row):
        s = row["after"]
        if s["pending"]:
            yield {"begin": {"frame": {"ticket": s["latest"], "epoch": s["epoch"] + 1}}}
        if a := s["slot"]:
            for key in ("ticket", "epoch", "serial"):
                f = a["frame"]
                wrong = a | ({"serial": a["serial"] + 1} if key == "serial" else
                             {"frame": f | {key: f[key] + 1}})
                yield {"timeout": {"attempt": wrong}}
                yield {"complete": {"attempt": wrong, "outcome": "accepted"}}

    expanded = []
    for row in rows:
        expanded.append(row)
        for event in challenges(row):
            expanded.append(row | {"index": row["index"] + 1, "event": event, "reply": "ignored"})

    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        exe = Path(tmp) / "slot_probe.exe"
        invoke([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(SLOT.parent),
                str(HERE / "slot_probe.cpp"), "-o", str(exe)], cwd=tmp)
        answer = invoke([str(exe)], "".join(map(encode, expanded)), cwd=tmp).splitlines()
        schedules = invoke([str(exe), "--enumerate"], cwd=tmp)
    for row, actual in zip(expanded, answer, strict=True):
        want = expected(row)
        if want != actual:
            raise ValueError(f"PresentationSlot {row['case']}[{row['index']}] {row['event']}: "
                             f"expected {want}, got {actual}")
    count = schedules.count("\n")
    if count != sum(9 ** n for n in range(1, 7)):
        raise ValueError("incomplete presentation slot enumeration")
    if paths is not None:
        # The reference comes from ADR5.step. Deduplicate states in Lean,
        # then expand their edges back to *every* concrete nonempty prefix.
        table = {state(p["before"]): [expected({"reply": r, "after": s}) for r, s in p["edges"]]
                 for p in paths}

        def walk(before, prefix):
            if len(prefix) < 6:
                for op, edge in zip("RIBCcTAWF", table[before], strict=True):
                    yield prefix + op, edge
                    yield from walk(edge.split(" | ")[1], prefix + op)

        reference = walk(state(paths[0]["before"]), "")
        for (prefix, want), actual in zip(reference, schedules.splitlines(), strict=True):
            if want != actual:
                raise ValueError(f"PresentationSlot {prefix}: expected {want}, got {actual}")
    fingerprint = hashlib.sha256(schedules.encode("ascii")).hexdigest()
    if paths is None:
        print("Using the stored Lean fixtures and bounded comparison digest (Lean not run)")
        evidence = json.loads((HERE / "checked.json").read_text(encoding="utf-8"))
        if fingerprint != evidence["slot_paths_sha256"]:
            raise ValueError("presentation slot enumeration changed; run the full Lean comparison")
    negatives = len(expanded) - len(rows)
    print(f"PresentationSlot matches {len(rows)} steps, {negatives} challenges and {count} prefixes")
    return {"slot_challenges": negatives, "slot_traces": count, "slot_paths_sha256": fingerprint}


def compare_profiles(rows, compiler):
    limit = (1 << 64) - 1
    values = [0, 1, 2, 40, 41, limit - 1, limit]
    cases = [((r["floor"] or 0, r["loaded"], i), result)
             for r in rows for i, result in r["cases"]]
    if [key for key, _ in cases] != list(itertools.product(values, repeat=3)):
        raise ValueError("incomplete profile boundary matrix")
    inputs = "".join(f"{f} {loaded} {issued}\n" for (f, loaded, issued), _ in cases)
    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        exe = Path(tmp) / "profile_probe.exe"
        invoke([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(PROFILE.parent),
                str(HERE / "profile_probe.cpp"), "-o", str(exe)], cwd=tmp)
        answers = invoke([str(exe)], inputs, cwd=tmp).splitlines()
    for (key, expected), actual in zip(cases, answers, strict=True):
        if actual != ("none" if expected is None else str(expected)):
            raise ValueError(f"ProfileRevision {key}: expected {expected}, got {actual}")
    print(f"ProfileRevision matches {len(cases)} boundary cases")
    return len(cases)


def check_worker(compiler):
    with tempfile.TemporaryDirectory(dir=CACHE) as tmp:
        exe = Path(tmp) / "worker_probe.exe"
        invoke([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-DNOMINMAX",
                "-I", str(HEADER.parent), str(HERE / "worker_probe.cpp"), "-o", str(exe)], cwd=tmp)
        print(invoke([str(exe)], cwd=tmp).strip())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fetch-lean", action="store_true", help="obtain the pinned Windows zip locally")
    ap.add_argument("--lean", help="path to an existing Lean 4.8.0 executable")
    ap.add_argument("--cxx", default="g++")
    ap.add_argument("--cpp-only", action="store_true",
                    help="compare stored redraw, slot, profile and selection results and run the Windows worker probe offline")
    ap.add_argument("--record", action="store_true", help="replace local checked-in evidence files")
    args = ap.parse_args()
    if args.cpp_only and (args.fetch_lean or args.record or args.lean):
        ap.error("--cpp-only cannot fetch or run Lean or update evidence")
    CACHE.mkdir(exist_ok=True)
    if args.cpp_only:
        rows = (HERE / "slot.jsonl").read_text(encoding="utf-8").splitlines()
        compare_slot([json.loads(row) for row in rows], args.cxx)
        rows = (HERE / "redraw.jsonl").read_text(encoding="utf-8").splitlines()
        compare_header([json.loads(row) for row in rows], args.cxx)
        print(f"FrameCommit matches {len(rows)} stored rows (Lean not run)")
        rows = (HERE / "selection.jsonl").read_text(encoding="utf-8").splitlines()
        compare_selections([json.loads(row) for row in rows], args.cxx)
        rows = (HERE / "profile.jsonl").read_text(encoding="utf-8").splitlines()
        compare_profiles([json.loads(row) for row in rows], args.cxx)
        check_worker(args.cxx)
        return
    if args.fetch_lean:
        fetch()
    lean = args.lean or (str(LOCAL_LEAN) if LOCAL_LEAN.is_file() else shutil.which("lean"))
    if not lean:
        raise RuntimeError("set --lean or supply --fetch-lean for an isolated Windows toolchain")
    version = invoke([lean, "--version"], cwd=CACHE).strip()
    if f"version {VERSION}," not in version:
        raise RuntimeError("this verification is pinned to Lean " + VERSION)
    slot_rows, slot = lean_check(lean, "Slot.lean")
    traces = [r for r in slot_rows if "case" in r]
    paths = [r for r in slot_rows if "before" in r]
    table, redraw = lean_check(lean, "Redraw.lean")
    choices, selection = lean_check(lean, "Selection.lean")
    profiles, profile = lean_check(lean, "ProfileRevision.lean")
    boundaries = compare_profiles(profiles, args.cxx)
    slot_stats = compare_slot(traces, args.cxx, paths)
    compare_header(table, args.cxx)
    schedules = compare_selections(choices, args.cxx)
    if os.name == "nt":
        check_worker(args.cxx)
    evidence = {"lean": version, "compiler": invoke([args.cxx, "-dumpfullversion"], cwd=CACHE).strip(),
                "files_sha256": {f.name: digest(f) for f in
                                 [HEADER, HERE / "frame_probe.cpp", HERE / "Slot.lean", HERE / "Redraw.lean",
                                  SLOT, HERE / "slot_probe.cpp", HERE / "slot_paths.lean",
                                  SELECTION, HERE / "selection_probe.cpp", HERE / "Selection.lean",
                                  PROFILE, HERE / "profile_probe.cpp", HERE / "ProfileRevision.lean"]},
                "theorem_dependencies": {**slot, **redraw, **selection, **profile}, "cpp_rows": len(table),
                "profile_cases": boundaries,
                "selection_traces": schedules, **slot_stats,
                "slot_fixtures": len({r["case"] for r in traces}), "slot_steps": len(traces)}
    for filename, data in [("slot.jsonl", traces), ("redraw.jsonl", table), ("selection.jsonl", choices),
                           ("profile.jsonl", profiles)]:
        path = HERE / filename
        if args.record:
            path.write_text("".join(json.dumps(r, sort_keys=True, separators=(",", ":")) + "\n"
                                    for r in data), encoding="utf-8", newline="\n")
        elif [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()] != data:
            raise ValueError(f"fixture changed: {filename}")
    report = HERE / "checked.json"
    if args.record:
        report.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8", newline="\n")
    else:
        saved = json.loads(report.read_text(encoding="utf-8"))
        for key in ["theorem_dependencies", "cpp_rows", "selection_traces", "slot_fixtures", "slot_steps",
                    "profile_cases", *slot_stats]:
            if evidence[key] != saved[key]:
                raise ValueError("coverage changed: " + key)
        if saved["files_sha256"] != evidence["files_sha256"]:
            print("Source bytes changed since checked.json. This run verifies the current source.")
    print(version)
    print(f"{len(slot)} slot + {len(redraw)} redraw + {len(selection)} selection + {len(profile)} profile "
          "theorems checked, dependencies audited")
    print(f"Slot: {evidence['slot_fixtures']} fixtures match PresentationSlot.h; no live output tested")
    print(f"Redraw: all {len(table)} rows match real FrameCommit.h; no renderer or hardware used")


if __name__ == "__main__":
    main()
