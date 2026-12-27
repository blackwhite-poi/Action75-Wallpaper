"""Private data-only renderer acceptance through the actual Player named pipe.
Uses the frozen R4 QA helper to avoid a second keyboard/controller or desktop harness.
No OS input or production installation. Must be run with explicit QA slot.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import shutil
import time

def ordinary_token(pid):
    import ctypes as c
    from ctypes import wintypes as w
    k=c.WinDLL("kernel32",use_last_error=True)
    adv=c.WinDLL("advapi32",use_last_error=True)
    k.OpenProcess.argtypes=(w.DWORD,w.BOOL,w.DWORD); k.OpenProcess.restype=w.HANDLE
    k.CloseHandle.argtypes=(w.HANDLE,)
    k.IsProcessInJob.argtypes=(w.HANDLE,w.HANDLE,c.POINTER(w.BOOL))
    adv.OpenProcessToken.argtypes=(w.HANDLE,w.DWORD,c.POINTER(w.HANDLE))
    adv.GetTokenInformation.argtypes=(w.HANDLE,c.c_int,c.c_void_p,w.DWORD,c.POINTER(w.DWORD))
    adv.GetSidSubAuthorityCount.argtypes=(c.c_void_p,); adv.GetSidSubAuthorityCount.restype=c.POINTER(c.c_ubyte)
    adv.GetSidSubAuthority.argtypes=(c.c_void_p,w.DWORD);adv.GetSidSubAuthority.restype=c.POINTER(w.DWORD)
    proc=k.OpenProcess(0x1000,False,pid); assert proc
    token=w.HANDLE()
    try:
        assert adv.OpenProcessToken(proc,8,c.byref(token))
        def info(kind):
            size=w.DWORD()
            adv.GetTokenInformation(token,kind,None,0,c.byref(size))
            assert size.value
            buf=c.create_string_buffer(size.value)
            assert adv.GetTokenInformation(token,kind,buf,size,c.byref(size))
            return buf
        raw=info(25); sid=c.cast(raw,c.POINTER(c.c_void_p))[0]
        index=adv.GetSidSubAuthorityCount(sid)[0]-1
        integrity=adv.GetSidSubAuthority(sid,index)[0]
        container=c.cast(info(29),c.POINTER(w.DWORD))[0]
        elevated=c.cast(info(20),c.POINTER(w.DWORD))[0]
        job=w.BOOL()
        assert k.IsProcessInJob(proc,None,c.byref(job))
        result=dict(integrity=integrity,appContainer=container,elevated=elevated,job=bool(job.value))
        assert result==dict(integrity=8192,appContainer=0,elevated=0,job=True),result
        return result
    finally:
        if token:k.CloseHandle(token)
        k.CloseHandle(proc)

def run_video_trial(held,win,a,result,before,Image):
    # Separate serial process after playback test cleanup: exact resident
    # candidate exe, import trial mode, one staging-only video pack.
    import uuid
    trial=a.output.resolve()/"trial-video"
    pack=trial/"wallpapers-native"/"held-trial-video";pack.mkdir(parents=True)
    shutil.copy2(a.video,pack/"clip.mp4")
    held.write(pack/"manifest.json",dict(version=1,id="held-trial-video",name="Trial video",
               kind="video",background="clip.mp4"))
    desktop="Action75MemQA-DataTrial-"+uuid.uuid4().hex
    h=win.checked(win.create_desktop(desktop,None,None,0,0x1ff,None))
    proc=None;trialOk=False
    try:
        exe=a.template.resolve()/"app"/"dist"/"Action75Native"/"Action75Native.exe"
        proc=win.spawn_on_desktop([str(exe),"--import-trial","--root",str(trial)],trial,desktop)
        if win.wait(proc.handle,15000):
            win.terminate(proc.handle,1);win.wait(proc.handle,5000)
            raise RuntimeError("Video import-trial exceeded 15s")
        ec=win.wait_for_process(proc,1)
        report=json.loads((trial/"trial-result.json").read_text(encoding="utf-8"))
        result["trialVideo"]={"exitCode":ec,"report":report}
        assert ec==0 and report["ok"] and report["dataRendererPid"]>0 and report["dataRendererPid"]==report["nativeWorkerPid"] and report["dataExecutionMode"]=="ordinary",report
        im=Image.open(trial/"trial-frame.png").convert("RGB")
        assert im.size==(1920,720) and min(im.getpixel((960,360)))>10,im.getpixel((960,360))
        result["trialVideo"]["pixel"]=im.getpixel((960,360));trialOk=True
    finally:
        if proc:win.close(proc.thread);win.close(proc.handle)
        win.close_desktop(h)
        result["passed"]=result["passed"] and trialOk
        result["productionUnchanged"]=held.process_snapshot()==before
        held.write(a.output/"result.json",result)
        assert result["productionUnchanged"],"Production identity changed after trial"

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--helper", type=Path, required=True)
    p.add_argument("--template", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--baseline", action="store_true")
    p.add_argument("--extended-root",type=Path)
    p.add_argument("--effekseer",type=Path)
    p.add_argument("--video",type=Path)
    p.add_argument("--trial-only",action="store_true")
    p.add_argument("--mode",choices=("warp","hardware-offscreen"),default="warp")
    a=p.parse_args()
    if a.video and a.mode!="hardware-offscreen":p.error("R4 video requires a hardware graphics device")
    a.output.mkdir(parents=True, exist_ok=False)
    spec=importlib.util.spec_from_file_location("held",a.helper.resolve())
    held=importlib.util.module_from_spec(spec); spec.loader.exec_module(held)
    held.APP_NAMES.add("action75dataworker.exe")
    from PIL import Image
    import psutil
    before=held.process_snapshot()
    if a.trial_only:
        if not a.video:p.error("--trial-only requires --video")
        import sys
        sys.path.insert(0,str(held.ROOT/"tools"))
        import release_qa_gui as win
        run_video_trial(held,win,a,{"passed":True,"trialOnly":True},before,Image)
        return
    session=held.Session(a.template.resolve(),a.output.resolve(),a.mode,False)
    result={"baseline":a.baseline,"mode":a.mode,"stages":[]}
    def write_pack(id,kind):
        root=session.app/"wallpapers-native"/id
        root.mkdir()
        Image.new("RGBA",(64,32),(0,32,64,255)).save(root/"background.png")
        manifest=dict(version=1,id=id,name=id,kind=kind,background="background.png")
        if kind=="spriteBurst":
            Image.new("RGBA",(64,32),(255,0,0,255)).save(root/"atlas.png")
            manifest.update(columns=2,rows=1,diameter=180,duration=2,effect="atlas.png",composition="add")
        if kind=="image":
            manifest["settings"]="settings.json"
            held.write(root/"settings.json",dict(version=1,groups=[dict(
                id="appearance",label="Appearance",controls=[dict(id="brightness",type="slider",
                label="Brightness",min=0,max=4,step=.01,default=1,binding=dict(target="background.brightness"))])]))
        held.write(root/"manifest.json",manifest)
    def write_extended():
        names=[]
        if a.extended_root:
            for kind in ("fireworks","waterSurface","glassShatter","proceduralBurst","keycap","field"):
                id="held-data-"+kind.lower()
                root=session.app/"wallpapers-native"/id
                root.mkdir()
                manifest=dict(version=1,id=id,name=id,kind=kind)
                if kind in ("keycap","field"):
                    shutil.copy2(a.extended_root/"wallpapers-native/keycap-glow/layout.json",root/"layout.json")
                    manifest["layout"]="layout.json"
                    if kind=="field":
                        manifest.update(fieldTheme=0,settings="settings.json")
                        held.write(root/"settings.json",dict(version=1,groups=[dict(
                            id="appearance",label="Appearance",controls=[dict(id="effectBrightness",
                            type="slider",label="Effect brightness",min=0,max=4,step=.01,default=1,
                            binding=dict(target="effectBrightness"))])]))
                if kind=="proceduralBurst":manifest.update(proceduralStyle=1,diameter=180,duration=1)
                held.write(root/"manifest.json",manifest);names.append((id,kind))
        if a.effekseer:
            id="held-data-effekseer";root=session.app/"wallpapers-native"/id;root.mkdir()
            shutil.copy2(a.effekseer/"Laser01.efkefc",root/"Laser01.efkefc")
            shutil.copytree(a.effekseer/"Texture",root/"Texture")
            held.write(root/"manifest.json",dict(version=1,id=id,name=id,kind="effekseer",effect="Laser01.efkefc",
                       scale=16,settings="settings.json"))
            held.write(root/"settings.json",dict(version=1,groups=[dict(
                id="effect",label="Effect",controls=[dict(id="effectBrightness",type="slider",
                label="Brightness",min=0,max=4,step=.01,default=1,binding=dict(target="effectBrightness"))])]))
            names.append((id,"effekseer"))
            # A second actual load with two distinct descriptor paths checks
            # the active worker's count rather than the old host's empty list.
            multi="held-data-effekseer-two";dest=session.app/"wallpapers-native"/multi
            shutil.copytree(root,dest)
            shutil.copy2(dest/"Laser01.efkefc",dest/"Laser02.efkefc")
            held.write(dest/"manifest.json",dict(version=1,id=multi,name=multi,kind="effekseer",
                       effects=["Laser01.efkefc","Laser02.efkefc"],scale=16,settings="settings.json"))
            names.append((multi,"effekseer"))
        if a.video:
            id="held-data-video";root=session.app/"wallpapers-native"/id;root.mkdir()
            shutil.copy2(a.video,root/"clip.mp4")
            held.write(root/"manifest.json",dict(version=1,id=id,name=id,kind="video",background="clip.mp4"))
            names.append((id,"video"))
        return names
    def frame():
        session.pipe.call("testFrame")
        return Image.open(session.state/"test-frame.png").convert("RGB").copy()
    def safe_route(status):
        pid=status.get("nativeWorkerPid")
        item=dict(pid=pid,playerPid=status["playerPid"],renderer=status["renderer"],status=status)
        if pid:
            item["exe"]=psutil.Process(pid).name()
        result["stages"].append(item)
        # Independent negative: R4 has good pixels but no separate data process.
        assert pid and pid!=status["playerPid"] and item["exe"].lower()=="action75dataworker.exe", (
            "Data renderer did not run in distinct compiled ordinary worker",item)
        assert status.get("dataRendererPid")==pid and status.get("dataExecutionMode")=="ordinary", status
        assert status.get("nativeExecutionMode")=="data-ordinary",status
        for metric in ("activeEffects","activeParticles","effectsEvicted"):
            assert isinstance(status[metric],int) and status[metric]>=0,status
        assert isinstance(status["backgroundCopy"],bool),status
        assert status["spriteAtlas"] in ("none","2d","3d"),status
        item["actualToken"]=ordinary_token(pid)
    def choose(id):
        ack=session.pipe.call("selectPack",id=id)
        assert ack["packId"]==id and not ack.get("error"),ack
        s=session.status(); assert s["packId"]==id
        return s
    def idle_color():
        im=frame(); return im if all(abs(x-y)<=1 for x,y in zip(im.getpixel((100,100)),(0,32,64))) else None
    ok=False
    try:
        write_pack("held-data-image","image")
        # Valid short non-executable files must pass the same two-byte check.
        image_root=session.app/"wallpapers-native/held-data-image"
        (image_root/"empty.txt").write_bytes(b"")
        (image_root/"short.txt").write_bytes(b"M")
        write_pack("held-data-sprite","spriteBurst")
        extra=write_extended()
        session.launch()
        s=choose("held-data-image")
        im=held.wait_until(idle_color,"image authored idle",5)
        assert im.getpixel((1400,500))==im.getpixel((100,100))
        result["imagePixel"]=im.getpixel((100,100))
        # Do not stop at R4 missing route; record known-good static rendering first.
        safe_route(s)
        assert s["effectVariantCount"]==0,s
        old=s["nativeWorkerPid"]
        saved=session.pipe.call("getPackSettings",id="held-data-image")
        changed=session.pipe.call("setPackSettings",id="held-data-image",values={"brightness":0},
                                  expectedRevision=saved["revision"])
        assert changed["values"]["brightness"]==0,changed
        def darkened():
            p=frame().getpixel((100,100))
            return p if max(p)==0 else None
        result["settingsPixel"]=held.wait_until(darkened,"data settings black image",5)
        restored=session.pipe.call("setPackSettings",id="held-data-image",values={"brightness":1},
                                   expectedRevision=changed["revision"])
        assert restored["values"]["brightness"]==1 and session.status()["nativeWorkerPid"]==old
        held.wait_until(idle_color,"restored image brightness",5)
        s=choose("held-data-sprite")
        safe_route(s)
        assert s["effectVariantCount"]==0,s
        assert s["nativeWorkerPid"]!=old
        im=held.wait_until(idle_color,"sprite authored idle",5)
        untouched=im.getpixel((100,100)); oldframes=s["framesRendered"]
        trig=session.pipe.call("testTrigger",code="KeyF")
        assert trig["acceptedTriggers"]==1,trig
        x=int(trig["x"]); y=int(trig["y"])
        def local():
            im=frame()
            at=im.getpixel((x,y)); outside=im.getpixel((100,100))
            return (at,outside) if at[0]>32 and outside==untouched else None
        result["keyPixel"]=held.wait_until(local,"sprite localized red key effect",3)
        assert session.status()["framesRendered"]>oldframes
        pause=session.pipe.call("pause")
        assert pause["paused"],pause
        time.sleep(.2)
        s=session.status(); assert s["paused"],s
        session.pipe.call("resume")
        s=held.wait_until(lambda:session.status() if not session.status()["paused"] else None,"resume",3)
        assert s["nativeWorkerPid"]==result["stages"][-1]["pid"]
        result["extraKinds"]=[]
        for id,kind in extra:
            s=choose(id);safe_route(s);initial=s["framesRendered"]
            expected_variants=2 if id=="held-data-effekseer-two" else 1 if kind=="effekseer" else 0
            assert s["effectVariantCount"]==expected_variants,(kind,s)
            if kind!="video":
                trigger=session.pipe.call("testTrigger",code="KeyF")
                assert trigger["acceptedTriggers"]==1,(kind,trigger)
            final=held.wait_until(lambda:(v if (v:=session.status())["framesRendered"]>initial else None),
                                  "new submitted data frame "+kind,8)
            im=frame()
            if kind=="video":
                colors=[]
                for _ in range(20):
                    colors.append(frame().getpixel((960,360)));time.sleep(.07)
                assert min(c[0] for c in colors)>10 and max(c[0] for c in colors)-min(c[0] for c in colors)>60,colors
                result["videoObservedPixels"]=colors
            result["extraKinds"].append(dict(id=id,kind=kind,worker=final["dataRendererPid"],
                before=initial,after=final["framesRendered"],pixel=im.getpixel((100,100)),
                activeEffects=final.get("activeEffects")))
            if kind=="effekseer":
                pid=final["dataRendererPid"]
                assert trigger["effectVariantIndex"]==-1,trigger  # No fabricated host variant telemetry.
                actual=session.pipe.call("testTrigger",code="KeyF")
                assert actual["acceptedTriggers"]==1,actual
                active=held.wait_until(lambda:(v if (v:=session.status())["activeEffects"]>0 else None),
                                       "actual data Effekseer trigger",5)
                assert active["dataRendererPid"]==pid,active
                changed=session.pipe.call("setSettings",settings={"effectBrightness":.5})
                assert changed["effectBrightness"]==.5 and changed["dataRendererPid"]==pid,changed
                profile=session.pipe.call("getPackSettings",id=id)
                assert profile["values"]["effectBrightness"]==.5,profile
                denied=session.pipe.call("setSettings",settings={"effectBrightness":5},allow_failure=True)
                after=session.status()
                assert after["effectBrightness"]==.5 and after["dataRendererPid"]==pid,(denied,after)
                restored=session.pipe.call("setSettings",settings={"effectBrightness":1})
                assert restored["effectBrightness"]==1 and restored["dataRendererPid"]==pid,restored
                session.pipe.call("pause")
                paused=held.wait_until(lambda:(v if (v:=session.status())["paused"] and v["activeEffects"]==0 else None),
                                       "pause resets data effects",5)
                denied=session.pipe.call("testTrigger",code="KeyF",allow_failure=True)
                assert not isinstance(denied,dict) or denied.get("acceptedTriggers",0)==0,denied
                assert session.status()["paused"],paused
                session.pipe.call("resume")
                held.wait_until(lambda:not session.status()["paused"],"data Effekseer resume",5)
                after=session.pipe.call("testTrigger",code="KeyF")
                assert after["acceptedTriggers"]==1 and after["effectVariantIndex"]==-1,after
                assert session.status()["dataRendererPid"]==pid
                result.setdefault("effekseerLegacySettings",[]).append(
                    {"id":id,"worker":pid,"brightness":profile["values"]["effectBrightness"],
                     "paused":paused["paused"],"resumed":True,"variantCount":expected_variants})
            if kind=="field":
                pid=final["dataRendererPid"]
                active=final["framesRendered"]
                held.wait_until(lambda:session.status()["framesRendered"]>active+2,
                                "field animates with positive brightness",8)
                saved=session.pipe.call("getPackSettings",id=id)
                dark=session.pipe.call("setPackSettings",id=id,values={"effectBrightness":0},
                                       expectedRevision=saved["revision"])
                assert dark["values"]["effectBrightness"]==0
                def static_fill():
                    image=frame()
                    return image if all(lo==hi for lo,hi in image.getextrema()) else None
                fill=held.wait_until(static_fill,"field becomes uniform at zero brightness",5)
                # A normal keyboard event can require one redraw even when
                # it creates no effect. Sample only after it has settled.
                session.pipe.call("testTrigger",code="KeyF")
                time.sleep(.5)
                assert frame().tobytes()==fill.tobytes()
                first=session.status()
                assert first["activeEffects"]==0,first
                time.sleep(1)
                last=session.status()
                assert last["framesRendered"]==first["framesRendered"],(first,last)
                assert frame().tobytes()==fill.tobytes()
                session.pipe.call("pause")
                assert session.status()["paused"]
                session.pipe.call("resume")
                held.wait_until(lambda:not session.status()["paused"],"field resume",3)
                assert frame().tobytes()==fill.tobytes()
                restored=session.pipe.call("setPackSettings",id=id,values={"effectBrightness":1},
                                           expectedRevision=dark["revision"])
                assert restored["values"]["effectBrightness"]==1
                active=session.status()["framesRendered"]
                held.wait_until(lambda:session.status()["framesRendered"]>active+2,
                                "field animates again after restore",8)
                trig=session.pipe.call("testTrigger",code="KeyF")
                assert trig["acceptedTriggers"]==1,trig
                resumed=held.wait_until(lambda:(v if (v:=session.status())["activeEffects"]>0 else None),
                                        "restored field responds to key",5)
                assert resumed["dataRendererPid"]==pid,resumed
                result["fieldZeroBrightness"]={"idleFrames":last["framesRendered"]-first["framesRendered"],
                    "pixel":fill.getpixel((100,100)),"sameWorker":pid,
                    "restoredEffects":resumed["activeEffects"]}
        # Data package with an unreferenced executable extension cannot be
        # treated as passive. This fixture contains text, no executable payload.
        write_pack("held-data-bad","image")
        (session.app/"wallpapers-native/held-data-bad/payload.dll").write_text("not executable")
        if a.effekseer:
            choose("held-data-effekseer-two")
        previous=session.status()
        session.pipe.call("reloadDirectories")
        denied=session.pipe.call("selectPack",id="held-data-bad",allow_failure=True)
        after_denial=session.status()
        assert after_denial["packId"]==previous["packId"],(denied,after_denial)
        assert after_denial["effectVariantCount"]==previous["effectVariantCount"],after_denial
        result["badDataDenied"]=True
        write_pack("held-data-bad-magic","image")
        (session.app/"wallpapers-native/held-data-bad-magic/payload.txt").write_bytes(b"MZnot executable")
        session.pipe.call("reloadDirectories")
        denied=session.pipe.call("selectPack",id="held-data-bad-magic",allow_failure=True)
        after_denial=session.status()
        assert after_denial["packId"]==previous["packId"],(denied,after_denial)
        assert after_denial["effectVariantCount"]==previous["effectVariantCount"],after_denial
        result["badDataMagicDenied"]=True
        # Resize the private virtual monitor, retaining the same data pack and
        # restoring its exact tested pixels in a new correctly sized worker.
        s=choose("held-data-image");old=s["dataRendererPid"]
        session.pipe.call("testMonitor",device="A",width=1280,height=480)
        resized=held.wait_until(lambda:(v if (v:=session.status())["packId"]=="held-data-image"
            and v.get("dataRendererPid") not in (None,0,old) else None),"data monitor resize",5)
        safe_route(resized)
        im=held.wait_until(idle_color,"resized image pixels",5)
        assert im.size==(1280,480),im.size
        assert not psutil.pid_exists(old),old
        result["resize"]={"size":im.size,"oldPid":old,"worker":resized["dataRendererPid"]}
        session.pipe.call("selectPack",id="")
        empty=session.status()
        assert not empty["packId"] and not empty["nativeWorkerPid"] and not empty["dataRendererPid"],empty
        assert empty["nativeExecutionMode"]=="none" and empty["effectVariantCount"]==0,empty
        denied=session.pipe.call("testTrigger",code="KeyF",allow_failure=True)
        assert not isinstance(denied,dict) or denied.get("acceptedTriggers",0)==0,denied
        result["emptyFallback"]=True
        ok=True
    finally:
        result["passed"]=ok
        try: session.cleanup()
        finally:
            result["cleanup"]=session.log
            result["productionUnchanged"]=held.process_snapshot()==before
            held.write(a.output/"result.json",result)
        assert result["productionUnchanged"],"Production identity changed during QA"
    if a.video:run_video_trial(held,session.win,a,result,before,Image)
    print("BuiltInData private entrypoint parity passed")

if __name__=="__main__": main()
