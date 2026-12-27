"""Real native-alpha + dedicated data underlay acceptance; private hardware desktop only."""
import argparse
import importlib.util
from pathlib import Path
import shutil
import time
from builtin_data_engine import ordinary_token
from PIL import Image
import psutil


def main():
    p=argparse.ArgumentParser()
    p.add_argument("--helper",type=Path,required=True)
    p.add_argument("--template",type=Path,required=True)
    p.add_argument("--output",type=Path,required=True)
    p.add_argument("--video",type=Path,required=True)
    a=p.parse_args();a.output.mkdir(parents=True,exist_ok=False)
    spec=importlib.util.spec_from_file_location("held",a.helper.resolve())
    held=importlib.util.module_from_spec(spec);spec.loader.exec_module(held)
    held.APP_NAMES.add("action75dataworker.exe")
    before=held.process_snapshot()
    s=held.Session(a.template.resolve(),a.output.resolve(),"hardware-offscreen",False)
    report={"passed":False}
    config=s.app/"data/interactive-backgrounds.json"
    def write_pack(id,kind):
        root=s.app/"wallpapers-native"/id;root.mkdir()
        file="clip.mp4" if kind=="video" else "background.png"
        if kind=="video":shutil.copy2(a.video,root/file)
        else:Image.new("RGBA",(64,32),(0,32,64,255)).save(root/file)
        held.write(root/"manifest.json",dict(version=1,id=id,name=id,kind=kind,background=file))
    def frame():
        s.pipe.call("testFrame")
        return Image.open(s.state/"test-frame.png").convert("RGBA").copy()
    def opacity(value):
        old=s.pipe.call("getPackSettings",id="afterimage")
        ack=s.pipe.call("setPackSettings",id="afterimage",values={"backgroundOpacity":value},expectedRevision=old["revision"])
        assert ack["values"]["backgroundOpacity"]==value,ack
    def media(id):
        held.write(config,{"*":id})
        def ready():
            status=s.status()
            if status.get("mediaBackgroundError"):raise RuntimeError(status)
            return status if status.get("mediaBackgroundId")==id and status.get("mediaBackgroundReady") else None
        status=held.wait_until(ready,"ready media "+id,10)
        pid=status["mediaBackgroundWorkerPid"]
        assert pid and pid!=status["nativeWorkerPid"] and pid!=status["playerPid"]
        assert status["mediaBackgroundExecutionMode"]=="data-ordinary",status
        assert psutil.Process(pid).name().lower()=="action75dataworker.exe"
        s.resource_pids.add(pid)
        return status,dict(pid=pid,token=ordinary_token(pid),rss=psutil.Process(pid).memory_info().rss)
    try:
        write_pack("held-underlay-image","image");write_pack("held-underlay-video","video")
        s.launch()
        ack=s.pipe.call("selectPack",id="afterimage");assert ack["packId"]=="afterimage" and not ack.get("error"),ack
        opacity(0)
        status=held.wait_until(lambda:(v if (v:=s.status())["packId"]=="afterimage" and v["nativeWorkerPid"] and v["outputReady"] and not v["error"] else None),"native transparent foreground",5)
        assert not status["mediaBackgroundWorkerPid"],status
        foreground=status["nativeWorkerPid"]
        raw=frame();points=[(100,100),(200,100),(1720,620),(960,360),(1820,100),(100,620)]
        # Exact alpha-zero points are stable independent of shader time.
        transparent=[p for p in points if raw.getpixel(p)==(0,0,0,0)]
        report["foregroundPixels"]={str(p):raw.getpixel(p) for p in points}
        assert transparent,"Need an independently transparent authored foreground pixel"
        target=transparent[0]
        status,image=media("held-underlay-image")
        assert status["nativeWorkerPid"]==foreground
        composed=frame().getpixel(target)
        assert composed==(0,32,64,255),(target,composed)
        report["image"]={**image,"pixel":composed,"point":target,"foregroundPid":foreground}
        # Original desktop_layer regression: the linked source must be
        # replaceable atomically while the existing foreground keeps playing.
        src=s.app/"wallpapers-native"/"held-underlay-image"/"background.png"
        tmp=src.with_suffix(".tmp");baseline=s.status()
        tmp.write_bytes(b"invalid image");tmp.replace(src)
        broken=held.wait_until(lambda:(v if (v:=s.status()).get("mediaBackgroundError") else None),"invalid linked image",5)
        assert not broken["mediaBackgroundReady"] and broken["nativeWorkerPid"]==foreground,broken
        assert broken["mediaBackgroundLoadAttempts"]==baseline["mediaBackgroundLoadAttempts"]+1,broken
        time.sleep(1.2)
        assert s.status()["mediaBackgroundLoadAttempts"]==broken["mediaBackgroundLoadAttempts"]
        Image.new("RGBA",(64,32),(64,16,8,255)).save(tmp,format="PNG");tmp.replace(src)
        repaired=held.wait_until(lambda:(v if (v:=s.status()).get("mediaBackgroundReady") else None),"repaired linked image",5)
        repairedPid=repaired["mediaBackgroundWorkerPid"];s.resource_pids.add(repairedPid)
        assert repaired["nativeWorkerPid"]==foreground and repairedPid!=image["pid"] and not repaired["mediaBackgroundError"],repaired
        assert repaired["mediaBackgroundLoadAttempts"]==baseline["mediaBackgroundLoadAttempts"]+2,repaired
        assert repaired["mediaBackgroundConfigReads"]==baseline["mediaBackgroundConfigReads"],repaired
        assert frame().getpixel(target)==(64,16,8,255)
        report["imageReplacement"]={"invalidError":broken["mediaBackgroundError"],"attempts":repaired["mediaBackgroundLoadAttempts"]-baseline["mediaBackgroundLoadAttempts"],"newPid":repairedPid,"pixel":frame().getpixel(target),"foregroundPid":foreground,"token":ordinary_token(repairedPid)}
        status,video=media("held-underlay-video")
        assert status["nativeWorkerPid"]==foreground and video["pid"]!=image["pid"]
        assert not psutil.pid_exists(image["pid"]) and not psutil.pid_exists(repairedPid),image
        proc=psutil.Process(video["pid"]);cpu0=sum(proc.cpu_times()[:2]);t0=time.monotonic()
        pixels=[]
        for _ in range(24):pixels.append(frame().getpixel(target));time.sleep(.065)
        elapsed=time.monotonic()-t0;cpu1=sum(proc.cpu_times()[:2]);video.update(pixels=pixels,cpuSeconds=cpu1-cpu0,elapsedSeconds=elapsed)
        assert min(c[0] for c in pixels)>10 and max(c[0] for c in pixels)-min(c[0] for c in pixels)>60,pixels
        s.pipe.call("pause");time.sleep(.4)
        paused=s.status();pixel=frame().getpixel(target);time.sleep(.85)
        frozen=s.status();assert frozen["mediaBackgroundFrames"]==paused["mediaBackgroundFrames"] and frame().getpixel(target)==pixel,(paused,frozen,pixel)
        s.pipe.call("resume")
        resumed=held.wait_until(lambda:(v if (v:=s.status())["mediaBackgroundFrames"]>frozen["mediaBackgroundFrames"] else None),"resumed media frames",5)
        assert resumed["nativeWorkerPid"]==foreground and resumed["mediaBackgroundWorkerPid"]==video["pid"]
        video.update(pausedPixel=pixel,pausedFrames=paused["mediaBackgroundFrames"],resumedFrames=resumed["mediaBackgroundFrames"])
        # The linked video's timer stops after the pending texture has
        # drained. Visibility alone must wake it unless Pause is still set.
        for pause_while_hidden in (False, True):
            s.pipe.call("hide")
            time.sleep(.4)
            hidden=s.status()
            count=hidden["mediaBackgroundFrames"]
            assert not hidden["visible"] and hidden["mediaBackgroundWorkerPid"]==video["pid"],hidden
            time.sleep(.6)
            assert s.status()["mediaBackgroundFrames"]==count,"hidden video kept rendering"
            if pause_while_hidden:
                s.pipe.call("pause")
            s.pipe.call("show")
            if pause_while_hidden:
                time.sleep(.4)
                shown=s.status()
                assert shown["visible"] and shown["paused"] and shown["mediaBackgroundFrames"]==count,shown
                s.pipe.call("resume")
            restored=held.wait_until(lambda:(v if (v:=s.status())["mediaBackgroundFrames"]>count else None),"shown media frames",5)
            assert restored["nativeWorkerPid"]==foreground and restored["mediaBackgroundWorkerPid"]==video["pid"],restored
            video.setdefault("visibility",[]).append(dict(paused=pause_while_hidden,hiddenFrames=count,
                                                        restoredFrames=restored["mediaBackgroundFrames"]))
        report["video"]=video
        opacity(100)
        stopped=held.wait_until(lambda:(v if not (v:=s.status())["mediaBackgroundWorkerPid"] else None),"opaque foreground retires underlay",5)
        assert not stopped["mediaBackgroundReady"] and not psutil.pid_exists(video["pid"]),stopped
        report["passed"]=True
    finally:
        try:s.cleanup()
        finally:
            report["cleanup"]=s.log;report["productionUnchanged"]=held.process_snapshot()==before
            held.write(a.output/"result.json",report)
        assert report["productionUnchanged"],"Production identity changed"
    print("Native-alpha linked data underlay passed")

if __name__=="__main__":main()
