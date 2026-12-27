"""Private real Player IPC verification of trusted builtin reuse.
Same executable and approved pack bytes; only headless QA reuse toggle differs.
No physical input, visible desktop, installed runtime, or registry changes.
"""
import argparse
import hashlib
import io
import json
import math
import os
from pathlib import Path
import shutil
import statistics
import sys
import tempfile
import time
import uuid

import psutil
from PIL import Image, ImageChops

PACKS = ("afterimage", "carrier", "folio", "tidal-glass")


def check(condition, why):
    if not condition:
        raise AssertionError(why)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def proc_snapshot():
    result = {}
    for p in psutil.process_iter(["name", "pid", "exe", "create_time"]):
        if p.info["name"] in ("Action75Native.exe", "Action75WallpaperWorker.exe"):
            result[str(p.pid)] = (p.info["exe"], p.info["create_time"])
    return result


def run_mode(win, repo, library, binaries, build, out, rounds, rebuild):
    name = "Action75MemQA-" + uuid.uuid4().hex
    desktop = win.checked(win.create_desktop(name, None, None, 0, 0x1ff, None))
    label = "rebuild" if rebuild else "reuse"
    run_root = out / label
    run_root.mkdir()
    root = run_root / "app"
    worker_temp = run_root / "worker-temp"
    worker_temp.mkdir()
    old_temp, old_tmp = os.environ.get("TEMP"), os.environ.get("TMP")
    os.environ.update(TEMP=str(worker_temp), TMP=str(worker_temp))
    proc = None
    own_workers = set()
    result = {"mode": label, "samples": [], "idleHashes": {}, "cpu": [], "cleanup": False}
    try:
        from release_payload import stage_assets
        stage_assets(repo, root, wallpapers=library)
        for rel, src in binaries.items():
            dst = root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
            check(digest(dst) == build["sha256"][rel.as_posix()], f"binary mismatch: {rel}")
        player = root / "dist/Action75Native/Action75Native.exe"
        data = root / "data"
        data.mkdir(exist_ok=True)
        shutil.copy2(root / "assets/defaults/fm-calibration.json", data / "fm-calibration.json")
        state = root / "private-state"
        state.mkdir()
        pipe_name = "BuiltinReuseQA-" + uuid.uuid4().hex
        pipe = Path(r"\\.\pipe") / pipe_name
        (data / "player-pipe.txt").write_text(pipe_name, encoding="ascii")
        (data / "app-settings.json").write_text(json.dumps({"setupComplete":True,"previewHidden":False,
                                                            "wallpaperDir":"","logDir":""}),encoding="utf-8")
        (state / "native-player.json").write_text(json.dumps({"version":1,"fps":60,"visible":True,
            "paused":False,"monitorDevice":"__OFFSCREEN_QA__"}),encoding="utf-8")
        # Byte-identical module, different unreviewed pack identity. This must
        # require explicit choice and must never join a trusted reusable group.
        clone = root / "wallpapers-native/qa-reuse-external"
        shutil.copytree(root / "wallpapers-native/afterimage", clone)
        manifest = json.loads((clone/"manifest.json").read_text(encoding="utf-8-sig"))
        manifest.update(id="qa-reuse-external", name="External reuse negative")
        (clone/"manifest.json").write_text(json.dumps(manifest),encoding="utf-8")
        cmd = [str(player), "--root", str(root), "--pipe",pipe_name,"--state-dir",str(state),
               "--headless-test","--headless-hardware","--perf-stats"]
        if rebuild:
            cmd.append("--qa-no-builtin-reuse")
        proc = win.spawn_on_desktop(cmd, root, name)

        def call(action="status", fail=False, **fields):
            deadline = time.monotonic() + 12
            while True:
                try:
                    channel = pipe.open("r+b", buffering=0)
                    break
                except OSError:
                    if time.monotonic() >= deadline or not win.wait(proc.handle, 0):
                        raise
                    time.sleep(.01)
            with channel:
                request = dict(action=action, expectedPlayerPid=proc.pid, expectedRuntimeRoot=str(root), **fields)
                channel.write(json.dumps(request).encode()+b"\n")
                with io.BufferedReader(channel) as reader:
                    reply = json.loads(reader.readline())
            check(reply["ok"] != fail, reply)
            return reply if fail else reply["result"]

        def identity(s):
            check(s["playerPid"] == proc.pid and Path(s["runtimeRoot"]).resolve() == root.resolve(), s)
            check(s["headless"] and s["headlessHardware"] and not s["rawInputRegistered"] and
                  not s["gameInputActive"] and not s["shortcutHookActive"], s)
            check(s.get("rawInputPackets",0)==0, "unexpected raw physical input")
            if pid := s.get("nativeWorkerPid"):
                own_workers.add(pid)
            return s

        def select(id, expected="ready"):
            ticket = uuid.uuid4().hex
            start = time.perf_counter()
            deadline = time.monotonic()+40
            while True:
                first = call("beginWallpaperSelection",id=id,clientRequestId=ticket)
                if first["state"] != "busy": break
                check(time.monotonic()<deadline,"selection busy timeout")
                time.sleep(.01)
            if expected == "needsDecision":
                check(first["state"] == "needsDecision",first)
                return first, 0
            check(first["state"]=="loading",first)
            while True:
                reply = call("wallpaperSelection",clientRequestId=ticket)
                if reply["state"] != "loading":break
                check(time.monotonic()<deadline,"selection timed out")
                time.sleep(.01)
            elapsed = (time.perf_counter()-start)*1000
            check(reply["state"]==expected and reply["packId"]==id,reply)
            s=identity(call())
            check(s["packId"]==id and not s["error"],s)
            return s,elapsed

        def frame():
            call("testFrame")
            with Image.open(state/"test-frame.png") as image:
                return image.convert("RGBA")

        def idle():
            # Supported offscreen capture (no flip-model post-Present buffer).
            deadline=time.monotonic()+4
            last=None
            while time.monotonic()<deadline:
                image=frame()
                data=image.tobytes()
                if data==last:return image
                last=data;time.sleep(.05)
            raise AssertionError("static frame did not settle")

        def visual(id, s):
            still=idle()
            hash=hashlib.sha256(still.tobytes()).hexdigest()
            if id in result["idleHashes"]:check(result["idleHashes"][id]==hash,"scene state leaked to fresh selection")
            else:result["idleHashes"][id]=hash
            call("testPluginEvent",type=1,code="KeyA",x=.25,y=.5)
            found=False;deadline=time.monotonic()+.5
            while time.monotonic()<deadline:
                active=frame(); bbox=ImageChops.difference(still.convert("RGB"),active.convert("RGB")).getbbox()
                if bbox:
                    check(bbox[2] <= still.width//2,"key effect changes unrelated side of keyboard screen")
                    found=True;break
                time.sleep(.01)
            check(found,"no key-local rendered feedback")
            call("testPluginEvent",type=2,code="KeyA",x=.25,y=.5)
            call("pause")
            paused=idle()
            check(paused.tobytes()==still.tobytes(),"paused explicit reset retains static appearance")
            call("resume")
            return hash

        def update_settings(id, prior, values):
            ticket=uuid.uuid4().hex
            deadline=time.monotonic()+10
            while True:
                reply=call("setPackSettings",id=id,expectedRevision=prior["revision"],values=values,
                           clientSettingsRequestId=ticket)
                if reply["state"]!="busy":break
                check(time.monotonic()<deadline,"settings busy timeout");time.sleep(.01)
            while reply["state"]=="pending":
                check(time.monotonic()<deadline,"settings ticket timeout")
                reply=call("packSettingsRequest",clientSettingsRequestId=ticket)
                time.sleep(.01)
            check(reply["state"]=="ready",reply)
            return reply["bundle"]

        def settings_roundtrip(id):
            before=idle().tobytes()
            prior=call("getPackSettings",id=id)
            changed=update_settings(id,prior,{"backgroundBrightness":80})
            check(changed["revision"]>prior["revision"],"settings revision did not advance")
            check(idle().tobytes()!=before,"real parameter change not visible")
            restored=update_settings(id,changed,prior["values"])
            check(restored["values"]==prior["values"] and idle().tobytes()==before,"parameter rollback/pixel parity failed")
            result["settingsRoundtripPassed"]=True
        first_pid=None
        previous_pid=None
        for i,id in enumerate(PACKS*rounds):
            policy=call("getPackExecutionPolicy",packId=id)
            check(policy["capability"]=="builtin" and policy["decision"]=="ordinary",policy)
            s,ms=select(id)
            pid=s["nativeWorkerPid"]
            check(pid and s["nativeExecutionMode"]=="builtin",s)
            first_pid=first_pid or pid
            check(s["nativeBuiltinDeviceReused"]==(not rebuild and i>0),s)
            if i:check(pid!=previous_pid if rebuild else pid==first_pid,"actual process reuse mismatch")
            h=visual(id,s)
            if i==0:settings_roundtrip(id)
            result["samples"].append({"id":id,"pid":pid,"switchMs":ms,"deviceReused":s["nativeBuiltinDeviceReused"],"idleHash":h})
            previous_pid=pid
        # Static idle resource check at identical workload.
        idle();time.sleep(.2)
        workers=[psutil.Process(proc.pid),psutil.Process(previous_pid)]
        def cpu(): return sum(p.cpu_times().user+p.cpu_times().system for p in workers)
        before=identity(call())["framesRendered"]; start=time.perf_counter(); c0=cpu();time.sleep(2)
        seconds=time.perf_counter()-start;c1=cpu();after=identity(call())["framesRendered"]
        check(after==before,"inactive static wallpaper rendered extra frames")
        result["cpu"].append({"idleSeconds":seconds,"frames":after-before,"cpuMsPerCoreSecond":(c1-c0)*1000/seconds})
        call("resume")
        # External module exact bytes are identical to one approved Atlas DLL,
        # but path/content identity is distinct. Choice UI selects ordinary
        # explicitly; this process must still be separate and non-reusable.
        denied,_=select("qa-reuse-external","needsDecision")
        check(identity(call())["nativeWorkerPid"]==previous_pid,"unconsented selection retired current scene")
        info=denied["executionPolicy"]
        call("setPackExecutionPolicy",packId=info["packId"],revisionDigest=info["revisionDigest"],
             revision=info["revision"],mode="ordinary")
        outside,_=select("qa-reuse-external")
        check(outside["nativeExecutionMode"]=="ordinary" and outside["nativeWorkerPid"]!=previous_pid
              and not outside["nativeBuiltinDeviceReused"],"external ordinary entered reviewed pool")
        official,_=select("keycap-glow")
        check(official["nativeExecutionMode"]=="official" and not official["nativeBuiltinDeviceReused"]
              and official["nativeWorkerPid"]!=outside["nativeWorkerPid"],"other official module reused process")
        returned,_=select(PACKS[0])
        check(returned["nativeWorkerPid"]!=previous_pid and returned["nativeWorkerPid"]!=official["nativeWorkerPid"]
              and not returned["nativeBuiltinDeviceReused"],"cross-trust return reused retired process")
        result["negativeControlsPassed"]=True
        result["passed"]=True
        call("stop")
        check(win.wait(proc.handle,5000)==0,"private player failed to stop")
    finally:
        if proc is not None:
            if win.wait(proc.handle,0):
                # Private test process handle only. Never kill by name/PID.
                win.terminate(proc.handle,1);win.wait(proc.handle,5000)
            win.close(proc.thread);win.close(proc.handle)
        win.close_desktop(desktop)
        if old_temp is None:os.environ.pop("TEMP",None)
        else:os.environ["TEMP"]=old_temp
        if old_tmp is None:os.environ.pop("TMP",None)
        else:os.environ["TMP"]=old_tmp
        # Existing Job kill-on-close ensures worker cleanup; record the observed
        # state rather than deleting potential evidence on a failed run.
        deadline=time.monotonic()+5
        while time.monotonic()<deadline and (any(psutil.pid_exists(pid) for pid in own_workers) or any(worker_temp.iterdir())):
            time.sleep(.05)
        result["cleanup"]=not any(psutil.pid_exists(pid) for pid in own_workers) and not any(worker_temp.iterdir())
        (out/f"{label}.json").write_text(json.dumps(result,indent=2),encoding="utf-8")
    check(result["cleanup"],"QA worker or tmp stage remained")
    return result


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo",required=True,type=Path)
    parser.add_argument("--receipt",required=True,type=Path)
    parser.add_argument("--library",required=True,type=Path)
    parser.add_argument("--out",required=True,type=Path)
    parser.add_argument("--rounds",type=int,default=2)
    args=parser.parse_args()
    repo,receipt,library=(p.resolve(strict=True) for p in (args.repo,args.receipt,args.library))
    out=args.out.resolve()
    check(1<=args.rounds<=21,"bounded A/B rounds")
    check(out.is_relative_to((repo/"artifacts").resolve()) and not out.exists(),"fresh private artifacts output required")
    sys.path.insert(0,str(repo/"tools"))
    import release_qa_gui as win
    from release_build import validate_receipt
    build,binaries=validate_receipt(repo,receipt)
    out.mkdir(parents=True)
    before=proc_snapshot()
    try:
        rebuild=run_mode(win,repo,library,binaries,build,out,args.rounds,True)
        reuse=run_mode(win,repo,library,binaries,build,out,args.rounds,False)
        check(rebuild["idleHashes"]==reuse["idleHashes"],"actual idle pixel parity differs by reuse mode")
        samples=lambda result:[s["switchMs"] for s in result["samples"][1:]]
        p95=lambda values:sorted(values)[math.ceil(.95*len(values))-1]
        report={"rebuildMedianMs":statistics.median(samples(rebuild)),"reuseMedianMs":statistics.median(samples(reuse)),
                "rebuildP95Ms":p95(samples(rebuild)),"reuseP95Ms":p95(samples(reuse)),
                "pairs":len(samples(reuse)),"idlePixelParity":True,"negativeControls":True}
        (out/"summary.json").write_text(json.dumps(report,indent=2),encoding="utf-8")
        print(json.dumps(report))
    finally:
        after=proc_snapshot()
        (out/"production-snapshots.json").write_text(json.dumps({"before":before,"after":after,
            "unchanged":before==after},indent=2),encoding="utf-8")
        check(before==after,"production process snapshot changed or QA worker leaked")


if __name__=="__main__":main()
