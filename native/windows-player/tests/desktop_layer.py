"""Verify the player window, real composition worker, and both Explorer desktop layouts."""
import ctypes as C
from ctypes import wintypes as W
from pathlib import Path
import json
import shutil
import sys
import tempfile
import time
import uuid
from contextlib import contextmanager, ExitStack

binary, fixture, repo = (Path(p).resolve() for p in sys.argv[1:4])
sys.path.insert(0,str(repo / "tools"))
import release_qa_gui as win

parent = win.api(win.USER,"GetParent",W.HWND,W.HWND)
sibling = win.api(win.USER,"GetWindow",W.HWND,W.HWND,W.UINT)
get_prop = win.api(win.USER,"GetPropW",W.HANDLE,W.HWND,W.LPCWSTR)
bounds = win.api(win.USER,"GetWindowRect",W.BOOL,W.HWND,C.POINTER(W.RECT))
region_box = win.api(win.USER,"GetWindowRgnBox",C.c_int,W.HWND,C.POINTER(W.RECT))
show_window = win.api(win.USER,"ShowWindowAsync",W.BOOL,W.HWND,C.c_int)
show_sync = win.api(win.USER,"ShowWindow",W.BOOL,W.HWND,C.c_int)
iconic = win.api(win.USER,"IsIconic",W.BOOL,W.HWND)
move = win.api(win.USER,"SetWindowPos",W.BOOL,W.HWND,W.HWND,C.c_int,C.c_int,C.c_int,C.c_int,W.UINT)
dpi_context = win.api(win.USER,"GetWindowDpiAwarenessContext",W.HANDLE,W.HWND)
awareness = win.api(win.USER,"GetAwarenessFromDpiAwarenessContext",C.c_int,W.HANDLE)

def rect(h):
    r=W.RECT()
    win.checked(bounds(h,C.byref(r)))
    return r.left,r.top,r.right,r.bottom

def displayed(h,host):
    return win.visible(h) and not iconic(h) and rect(h)==rect(host)

def check_denied_order(call, top, host, pack_id, control, opaque, worker, hide_bar, check_bars, keyboard_bar):
    def monitor(**fields):
        call("testMonitor", device="A", width=640, height=360, **fields)
    def set_opacity(value):
        call("setPackSettings", id=pack_id, values={control:value})
    def saved():
        return call("getPackSettings", id=pack_id)["values"][control]
    def check_mode(mode):
        status=call("status")
        assert status["desktopLayerMode"]==mode and not status["desktopLayerPending"],status
        assert status["outputReady"] and status["desktopLayerVisible"] and not status["error"],status
        assert status["nativeWorkerPid"]==worker and status["mediaBackgroundReady"],status
        assert not win.visible(host)
        if mode!="child":
            surface,=top("Action75DesktopSurface")
            assert displayed(surface,host)
            style=win.api(win.USER,"GetWindowLongW",W.LONG,W.HWND,C.c_int)(surface,-20)
            assert style & 0x08080020 == 0x08080020 and not style & 8,hex(style)
    for mode,all_denied in (("regional",False),("independent",True)):
        monitor(desktopAccessDenied=True,desktopAnchorsDenied=all_denied)
        original=saved()
        call("previewPackSettings", id=pack_id, values={control:opaque/2},compactReply=True)
        check_mode(mode)
        assert saved()==original==opaque
        for value in (opaque/2,0):
            set_opacity(value)
            assert saved()==value
            check_mode(mode)
        if not all_denied:
            set_opacity(opaque)
    # A shell taskbar owns only the edge, not the entire keyboard. Verify the
    # actual visible region, not just a renderer reporting that it is ready.
    def clipped_to(expected):
        for surface in top("Action75DesktopSurface"):
            box=W.RECT()
            if (displayed(surface,host) and region_box(surface,C.byref(box))==2
                and (box.left,box.top,box.right,box.bottom)==expected):
                return surface
    def move_bar(x,y,w,h):
        assert move(keyboard_bar(),None,x,y,w,h,0x14)
    hide_bar(False)
    check_bars(False)
    win.wait_for(lambda:clipped_to((0,0,640,330)),"yield only the bottom edge")
    check_mode("independent")
    before=call("status")["presentsCompleted"]
    assert call("testTrigger",code="Space")["handle"]>=0
    win.wait_for(lambda:call("status")["presentsCompleted"]>before,"new frame while clipped")
    move_bar(0,0,40,360)
    win.wait_for(lambda:clipped_to((40,0,640,360)),"taskbar moved to left edge")
    hide_bar(True)
    def full_area():
        box=W.RECT()
        return any(displayed(h,host) and region_box(h,C.byref(box))==0
                   for h in top("Action75DesktopSurface"))
    win.wait_for(full_area,"restore full output after taskbar disappears")
    check_mode("independent")
    assert saved()==0
    move_bar(0,0,640,360)
    hide_bar(False)
    check_bars(False)
    win.wait_for(lambda:call("status")["desktopLayerPending"],"independent surface yields")
    assert not win.visible(host) and not any(map(win.visible,top("Action75DesktopSurface")))
    assert saved()==0
    set_opacity(opaque)
    assert win.visible(host) and not call("status")["desktopLayerPending"]
    # First attempt with no safe placement. Save, read and restore automatically.
    set_opacity(opaque/2)
    status=call("status")
    assert status["desktopLayerPending"] and not status["outputReady"] and status["error"],status
    assert status["desktopLayerIssue"]=="access-blocked"
    assert not win.visible(host) and saved()==opaque/2
    # A failed composition bind while retrying a blocked surface is not
    # another access denial. Retain the setting and retry on the same worker.
    monitor(failDesktopBindings=2)
    status=call("status")
    assert status["desktopLayerPending"] and status["desktopLayerIssue"]=="bind-failed",status["desktopLayerIssue"]
    assert not status["outputReady"] and saved()==opaque/2
    monitor(desktopAccessDenied=True,desktopAnchorsDenied=True)
    assert call("status")["desktopLayerIssue"]=="access-blocked"
    before=call("status")["presentsCompleted"]
    hide_bar(True)
    check_bars(True)
    move_bar(0,330,640,30)
    def confirming():
        state=call("status")
        if state["desktopLayerConfirming"]:
            assert not state["desktopLayerActive"] and not state["outputReady"]
            return True
    win.wait_for(confirming,"verify placement before declaring recovery")
    win.wait_for(lambda:call("status")["desktopLayerActive"],"autonomous retry after overlap")
    check_mode("independent")
    assert call("status")["presentsCompleted"]>before
    # A successful placement while hidden must never be logged as recovery.
    resumes=[line for line in (root/"logs/player.log").read_text(encoding="utf8").splitlines()
             if "desktop-layer resumed" in line and f" pack={pack_id} " in line]
    assert resumes and all(" visible=1 iconic=0 " in line for line in resumes),resumes[-1:]
    monitor()
    win.wait_for(lambda:call("status")["desktopLayerMode"]=="child","return to desktop")
    check_mode("child")
    set_opacity(opaque)
    print(pack_id,"access denied, regional/independent, yield, save, recovery passed",flush=True)

def check_shell_variant(layout,call,top,child,host,progman,background,pack_id,control):
    """Use the manager's preview and commit sequence on a private Explorer layout."""
    shell_dpi={"unaware":0,"system-aware":1}.get(layout,2)
    assert awareness(dpi_context(progman))==shell_dpi
    if layout in ("hidden-worker","clipped-worker"):
        workers=top("WorkerW")
        stale=next(h for h in workers if win.text_of(win.window_title,h)=="stale")
        assert workers.index(stale)<workers.index(background)
        assert bool(win.visible(stale))==(layout=="clipped-worker")
        if layout=="clipped-worker":
            assert rect(stale)[2]<rect(host)[2]
    if layout=="race":
        assert get_prop(progman,"Action75IconReplacements")==1
        assert move(background,None,-1440,-900,5280,3000,0x14)

    def adjust(fallback):
        revision=call("getPackSettings",id=pack_id)["revision"]
        worker=call("status")["nativeWorkerPid"]
        for save,value in ((False,98),(False,50),(False,0),(True,0),(True,50),(True,100)):
            call("setPackSettings" if save else "previewPackSettings",id=pack_id,
                 values={control:value},expectedRevision=revision,compactReply=True)
            status=call("status")
            assert status["outputReady"] and not status["error"],status
            assert status["nativeWorkerPid"]==worker and awareness(dpi_context(host))==2
            popup=top("Action75DesktopSurface")
            attached=child(background,"Action75DesktopSurface")
            assert len(popup)+len(attached)==int(value<100),(layout,value,status)
            assert bool(win.visible(host))==(value==100)
            if value<100:
                assert bool(popup)==fallback==status["desktopLayerFallback"],status
                assert displayed((popup+attached)[0],host)
            if save:
                saved=call("getPackSettings",id=pack_id)
                assert saved["values"][control]==value,saved
                revision=saved["revision"]

    adjust(shell_dpi!=2)
    if layout=="race":
        for x,y,width,height in ((-1440,-900,1440,2560),(1440,-720,1920,720)):
            call("testMonitor",device="A",x=x,y=y,width=width,height=height)
            assert rect(host)==(x,y,x+width,y+height)
            win.wait_for(lambda:call("status")["outputReady"],"resized output restored")
            adjust(False)
        assert move(background,None,0,0,3200,1800,0x14)
        adjust(True)
        # The control child notified Explorer. No player child should have done so.
        assert get_prop(progman,"Action75IconReplacements")==1

@contextmanager
def process(args, root, desktop):
    proc=win.spawn_on_desktop([str(x) for x in args], root, desktop)
    try:
        yield proc
    finally:
        if win.wait(proc.handle,0):
            win.terminate(proc.handle,1)
            win.wait(proc.handle,5000)
        win.close(proc.thread)
        win.close(proc.handle)

def exercise(root, layout, presentation, pack_id="tidal-signal", control="desktop", opaque=100, rollback_target=None):
    name="Action75MemQA-"+uuid.uuid4().hex
    desktop=win.checked(win.create_desktop(name,None,None,0,0x1ff,None))
    try:
        with ExitStack() as fixtures:
            shell=fixtures.enter_context(process([fixture,layout],root,name))
            def top(cls):
                return win.matching_windows(win.enum_desktop,desktop,lambda h:win.text_of(win.window_class,h)==cls)
            def child(h,cls):
                return win.matching_windows(win.enum_children,h,lambda w:win.text_of(win.window_class,w)==cls)
            progman=win.wait_for(lambda:top("Progman"),"fixture desktop")[0]
            classic=layout in ("classic","hidden-worker","clipped-worker")
            parent_window=progman if not classic else win.wait_for(
                lambda:[h for h in top("WorkerW") if win.text_of(win.window_title,h)=="background"],"fixture worker")[0]
            token=uuid.uuid4().hex
            state=root/token
            state.mkdir()
            (state/"native-player.json").write_text(json.dumps(dict(monitorDevice="A",monitorTargetPath="A",monitorTargetSerial="test-keyboard")))
            endpoint=Path(r"\\.\pipe")/token
            with process([binary,"--headless-test","--headless-hardware","--headless-window",presentation,
                          "--root",root,"--state-dir",state,"--pipe",token],root,name) as player:
                def call(action, fail=False, **fields):
                    until=time.monotonic()+6
                    while True:
                        try:
                            stream=endpoint.open("r+b",buffering=0)
                            break
                        except OSError:
                            if time.monotonic()>=until or not win.wait(player.handle,0):
                                raise
                            time.sleep(.02)
                    with stream:
                        stream.write(json.dumps(dict(action=action,expectedRuntimeRoot=str(root),
                                                    expectedPlayerPid=player.pid,**fields)).encode()+b"\n")
                        reply=json.loads(stream.readline())
                    assert reply["ok"]!=fail,reply
                    return reply.get("result",reply)
                from execution_choices import choose_fixture_mode
                call("testMonitor",device="A",width=640,height=360)
                choose_fixture_mode(call, pack_id, expect_external=False)
                if rollback_target:
                    choose_fixture_mode(call, rollback_target, expect_external=False)
                active=call("selectPack",id=pack_id)
                worker=active["nativeWorkerPid"]
                assert worker and not active["desktopLayerActive"],active
                host=top("Action75NativeWindow")[0]
                assert win.visible(host)
                if layout not in ("classic","modern"):
                    check_shell_variant(layout,call,top,child,host,progman,parent_window,pack_id,control)
                    call("stop")
                    assert win.wait(player.handle,5000)==0
                    return
                def keyboard_bar():
                    return next(h for h in top("Shell_SecondaryTrayWnd")
                                if win.text_of(win.window_title,h)=="keyboard bar")
                def check_taskbars(hidden):
                    win.wait_for(lambda:bool(win.visible(keyboard_bar()))!=hidden,
                                 "keyboard taskbar visibility")
                    assert all(win.visible(h) for h in top("Shell_TrayWnd"))
                    assert all(win.visible(h) for h in top("Shell_SecondaryTrayWnd") if h!=keyboard_bar())
                def hide_taskbar(value,fail=False):
                    return call("setSettings",fail=fail,settings={"hideKeyboardTaskbar":value})
                assert active["hideKeyboardTaskbar"] is False
                check_taskbars(False)
                hide_taskbar("invalid",True)
                assert hide_taskbar(True)["hideKeyboardTaskbar"] is True
                check_taskbars(True)
                assert json.loads((state/"native-player.json").read_text())["hideKeyboardTaskbar"] is True
                win.checked(show_window(keyboard_bar(),4))  # SW_SHOWNOACTIVATE
                win.wait_for(lambda:win.visible(keyboard_bar()),"Explorer re-showing the taskbar")
                check_taskbars(True)
                def opacity(value,fail=False):
                    return call("setPackSettings",fail=fail,id=pack_id,values={control:value})
                def assert_hidden():
                    surfaces=top("Action75DesktopSurface")+child(parent_window,"Action75DesktopSurface")
                    assert not win.visible(host) and not any(map(win.visible,surfaces)),surfaces
                def check_session_lock(surface):
                    if surface!=host:
                        # The synchronous reply precedes any media poll that could mask
                        # a missing background after revocation on the same HWND.
                        before=call("status")
                        rebound=call("testMonitor",device="A",width=640,height=360,topologyChanged=True)
                        assert rebound["monitorGeneration"]>before["monitorGeneration"]
                        assert rebound["outputReady"] and displayed(surface,host),rebound
                        assert rebound["mediaBackgroundReady"] and rebound["mediaBackgroundId"]=="test-underlay",rebound
                        assert rebound["mediaBackgroundLoadAttempts"]==before["mediaBackgroundLoadAttempts"]+1,rebound
                    win.post(host,0x02B1,7,0)  # WM_WTSSESSION_CHANGE / WTS_SESSION_LOCK
                    win.wait_for(lambda:not call("status")["outputReady"],"locked output")
                    assert not win.visible(host) and not win.visible(surface)
                    check_taskbars(False)
                    # Even a same-path WM_DISPLAYCHANGE must revoke the previous generation.
                    generation=call("status")["monitorGeneration"]
                    win.post(host,0x007E,32,0)
                    win.wait_for(lambda:call("status")["monitorGeneration"]>generation,
                                 "topology invalidation while locked")
                    # Display changes while locked must not re-show either window.
                    locked=call("testMonitor",device="A",width=640,height=360,firstKey=True)
                    assert not locked["outputReady"] and locked["keyHandle"]<0
                    if surface!=host:
                        # A visibility repair tick must not expose a locked user's desktop.
                        time.sleep(.6)
                        hidden=call("status")
                        assert not hidden["mediaBackgroundReady"] and hidden["mediaBackgroundFrames"]==0, (
                            hidden["mediaBackgroundId"], hidden["mediaBackgroundFrames"])
                        assert not hidden["mediaBackgroundWorkerPid"] and not hidden["mediaBackgroundId"],hidden
                    assert_hidden()
                    win.post(host,0x02B1,8,0)  # WTS_SESSION_UNLOCK
                    ready=win.wait_for(lambda:win.visible(surface) and call("status"),"unlocked output")
                    assert ready["outputReady"] and ready["nativeWorkerPid"]==worker,ready
                    if surface!=host:
                        assert ready["mediaBackgroundReady"] and ready["mediaBackgroundFrames"]==1,ready
                        assert ready["mediaBackgroundLoadAttempts"]==hidden["mediaBackgroundLoadAttempts"]+1,ready
                    check_taskbars(True)
                def check_recovered_output():
                    # The DX11 switch and the immediate DX12 rollback both need
                    # Explorer. Restore it in time for the asynchronous DX12 retry.
                    opacity(opaque / 2)
                    call("setPackSettings",id=rollback_target,values={"backgroundOpacity":0.5})
                    win.checked(show_window(parent_window,0))
                    win.wait_for(lambda:not win.visible(parent_window),"temporary shell loss")
                    try:
                        failure=call("selectPack",id=rollback_target,fail=True)
                    finally:
                        win.checked(show_window(parent_window,4))
                    assert "Could not restore previous output" in failure["error"],failure
                    def recovered():
                        status=call("status")
                        return (status["outputReady"] and not status["restoringWallpaper"] and
                                status["desktopLayerActive"] and status)
                    status=win.wait_for(recovered,"DX12 output recovery after failed rollback")
                    assert status["packId"]==pack_id and status["nativeWorkerPid"]!=worker,status
                    assert not status["error"],status["error"]
                    assert call("getPackSettings",id=pack_id)["values"][control]==opaque/2
                check_session_lock(host)
                # Send the same resume notification Windows delivers to the player,
                # without putting the machine to sleep or changing its real monitors.
                log=root/"logs/player.log"
                offset=log.stat().st_size
                win.post(host,0x0218,0x12,0)  # WM_POWERBROADCAST / PBT_APMRESUMEAUTOMATIC
                win.wait_for(lambda:b"power-resume topology-refreshed connected=1" in log.read_bytes()[offset:],
                             "monitor refresh after resume",seconds=4)
                resumed=call("status")
                assert resumed["outputReady"] and resumed["nativeWorkerPid"]==worker,resumed
                call("testTrigger",code="KeyF")
                win.wait_for(lambda:call("status")["framesRendered"]>resumed["framesRendered"],
                             "render after resume",seconds=4)
                if rollback_target:
                    check_recovered_output()
                    call("stop")
                    assert win.wait(player.handle,5000)==0
                    check_taskbars(False)
                    return
                if presentation=="shared":
                    opacity(opaque/2,True)
                    assert call("getPackSettings",id=pack_id)["values"][control]==opaque
                    assert win.visible(host) and call("status")["nativeWorkerPid"]==worker
                else:
                    if layout == "modern":
                        with win.per_monitor_coordinates():
                            check_denied_order(call,top,host,pack_id,control,opaque,worker,
                                               hide_taskbar,check_taskbars,keyboard_bar)
                        # Fail a child bind, then fail both routes. A failed
                        # preview/save cannot replace the worker or profile.
                        original=call("getPackSettings",id=pack_id)
                        for action in ("previewPackSettings","setPackSettings"):
                            call("testMonitor",device="A",width=640,height=360,failDesktopBindings=2)
                            failed=call(action,fail=True,id=pack_id,values={control:opaque/2},
                                        expectedRevision=original["revision"])
                            assert "无法在所选屏幕上建立透明窗口" in failed["error"],failed
                            assert not top("Action75DesktopSurface") and not child(parent_window,"Action75DesktopSurface")
                            assert win.visible(host) and call("status")["nativeWorkerPid"]==worker
                            assert call("getPackSettings",id=pack_id)==original
                        call("testMonitor",device="A",width=640,height=360,failDesktopBindings=1)
                        opacity(opaque/2)
                        status=call("status")
                        assert status["desktopLayerFallback"] and status["outputReady"] and not status["error"],status
                        opacity(opaque)
                        # An old per-wallpaper binding must never become a global default.
                        config = root / "data/interactive-backgrounds.json"
                        config.write_text(json.dumps({pack_id: "test-underlay"}))
                        opacity(opaque / 2)
                        unbound = call("status")
                        assert not unbound["mediaBackgroundId"] and not unbound["mediaBackgroundReady"], unbound
                        config.write_text(json.dumps({"*": "test-underlay"}))
                        win.wait_for(lambda: call("status")["mediaBackgroundReady"], "global background")
                        if pack_id == "tidal-signal":
                            # Change files atomically, as the manager does. Exercise both timer
                            # ticks and profile changes while keeping the same transparent worker.
                            def replace(path, data):
                                staging = path.with_suffix(".tmp")
                                staging.write_bytes(data)
                                staging.replace(path)

                            baseline = call("status")
                            reads = baseline["mediaBackgroundConfigReads"]
                            attempts = baseline["mediaBackgroundLoadAttempts"]
                            image = root / "wallpapers-native/test-underlay/test.png"
                            original = image.read_bytes()
                            replace(image, b"invalid image")
                            win.wait_for(lambda: call("status")["mediaBackgroundError"], "bad media")
                            time.sleep(1.2)
                            for value in (40, 55, 45):
                                opacity(value)
                            failed = call("status")
                            assert failed["mediaBackgroundId"] == "test-underlay", failed
                            assert not failed["mediaBackgroundReady"] and failed["mediaBackgroundError"], failed
                            assert failed["mediaBackgroundConfigReads"] == reads, failed
                            assert failed["mediaBackgroundLoadAttempts"] == attempts + 1, failed
                            replace(image, original)
                            win.wait_for(lambda: call("status")["mediaBackgroundReady"], "repaired media")
                            restored = call("status")
                            assert not restored["mediaBackgroundError"], restored
                            assert restored["mediaBackgroundLoadAttempts"] == attempts + 2, restored
                            assert restored["mediaBackgroundConfigReads"] == reads, restored
                            replace(config, b"{")
                            win.wait_for(lambda: call("status")["mediaBackgroundError"], "invalid config")
                            opacity(60)
                            opacity(45)
                            invalid = call("status")
                            assert invalid["mediaBackgroundConfigReads"] == reads + 1, invalid
                            assert not invalid["mediaBackgroundId"] and not invalid["mediaBackgroundReady"], invalid
                            config.unlink()
                            win.wait_for(lambda: not call("status")["mediaBackgroundError"], "removed config")
                            replace(config, b'{"*":"test-underlay"}')
                            win.wait_for(lambda: call("status")["mediaBackgroundReady"], "repaired config")
                            restored = call("status")
                            assert restored["mediaBackgroundConfigReads"] == reads + 2, restored
                            assert not restored["mediaBackgroundError"] and restored["nativeWorkerPid"] == worker
                            # A static frame loaded while hidden must wait for show,
                            # then submit without another decode or a timer tick.
                            call("hide")
                            hidden=call("testMonitor",device="A",width=640,height=360,topologyChanged=True)
                            assert_hidden()
                            assert hidden["mediaBackgroundFrames"]==1 and not hidden["mediaBackgroundPresentAttempts"],hidden
                            shown=call("show")
                            assert shown["mediaBackgroundPresentAttempts"] and shown["mediaBackgroundFrames"]==1,shown
                            assert shown["mediaBackgroundLoadAttempts"]==hidden["mediaBackgroundLoadAttempts"],shown
                    for value in (opaque/2,0,opaque,opaque*0.7):
                        opacity(value)
                        status=call("status")
                        assert status["nativeWorkerPid"]==worker and status["desktopLayerActive"]==(value<opaque),status
                        assert status["mediaBackgroundReady"]==(value<opaque),status["mediaBackgroundError"]
                        assert status["mediaBackgroundId"]==("test-underlay" if value<opaque else "")
                        check_taskbars(True)
                        layers=child(parent_window,"Action75DesktopSurface")
                        assert bool(win.visible(host))==(value==opaque)
                        if value==opaque:
                            assert not layers
                        else:
                            assert len(layers)==1 and win.visible(layers[0]) and parent(layers[0])==parent_window,layers
                            if layout=="modern":
                                assert sibling(layers[0],3)==child(progman,"SHELLDLL_DefView")[0]
                            a,b=W.RECT(),W.RECT()
                            assert bounds(host,C.byref(a)) and bounds(layers[0],C.byref(b)) and bytes(a)==bytes(b)
                    # External changes to the child do not resize its parent or change settings.
                    surface=child(parent_window,"Action75DesktopSurface")[0]
                    show_sync(surface,0)  # SW_HIDE
                    assert not win.visible(surface)
                    win.wait_for(lambda:displayed(surface,host),"hidden child recovery")
                    assert move(surface,None,60,60,320,120,0x14)
                    assert rect(surface)!=rect(host)
                    win.wait_for(lambda:displayed(surface,host),"displaced child recovery")
                    # A stale Explorer desktop can be smaller than the selected output.
                    assert move(parent_window,None,-100,-50,320,1800,0x14)
                    win.wait_for(lambda:call("status")["desktopLayerFallback"],"clipped shell fallback")
                    for value in (opaque,0,opaque*0.7):
                        opacity(value)
                        status=call("status")
                        assert status["nativeWorkerPid"]==worker and status["desktopLayerFallback"]==(value<opaque)
                        assert status["mediaBackgroundReady"]==(value<opaque)
                        assert not child(parent_window,"Action75DesktopSurface")
                        surfaces=top("Action75DesktopSurface")
                        if value==opaque:
                            assert not surfaces and win.visible(host)
                        else:
                            assert len(surfaces)==1 and win.visible(surfaces[0]) and not win.visible(host)
                            assert sibling(surfaces[0],2)==parent_window  # GW_HWNDNEXT
                            assert bounds(host,C.byref(a)) and bounds(surfaces[0],C.byref(b)) and bytes(a)==bytes(b)
                    popup=top("Action75DesktopSurface")[0]
                    show_sync(popup,6)  # SW_MINIMIZE leaves WS_VISIBLE set.
                    assert iconic(popup)
                    # ShowWindow restores visibility before positionPopup restores z-order.
                    win.wait_for(lambda:displayed(popup,host) and sibling(popup,2)==parent_window,
                                 "minimized popup geometry and z-order recovery")
                    check_session_lock(popup)
                    assert move(parent_window,None,-100,-50,3200,1800,0x14)
                    # No settings change or user action should be needed to reattach.
                    win.wait_for(lambda:not call("status")["desktopLayerFallback"],"return to Explorer")
                    assert not top("Action75DesktopSurface")
                    assert call("status")["mediaBackgroundReady"]
                    # Even with full coverage, Explorer may invalidate the insertion
                    # sibling between enumeration and SetWindowPos.
                    opacity(opaque)
                    call("testMonitor",device="A",width=640,height=360,invalidDesktopSibling=True)
                    opacity(0)
                    status=call("status")
                    assert status["desktopLayerFallback"] and status["mediaBackgroundReady"],status
                    assert status["nativeWorkerPid"]==worker and not win.visible(host)
                    surfaces=top("Action75DesktopSurface")
                    assert len(surfaces)==1 and win.visible(surfaces[0])
                    assert not child(parent_window,"Action75DesktopSurface")
                    assert call("getPackSettings",id=pack_id)["values"][control]==0
                    opacity(opaque*0.7)
                    call("testMonitor",device="A",width=640,height=360)
                    win.wait_for(lambda:not call("status")["desktopLayerFallback"],"retry after invalid sibling")
                    assert not top("Action75DesktopSurface") and call("status")["mediaBackgroundReady"]
                    old_layer=child(parent_window,"Action75DesktopSurface")[0]
                    assert win.visible(old_layer) and not win.visible(host)
                    check_session_lock(old_layer)
                    with process([fixture,"foreign"],root,name):
                        win.wait_for(lambda:any(get_prop(w,"Action75ReorderComplete") for w in child(parent_window,"Static")),
                                     "separate process completing its z-order change")
                        wanted=child(progman,"SHELLDLL_DefView")[0] if layout=="modern" else None
                        win.wait_for(lambda:sibling(old_layer,3)==wanted,"overlay above changed wallpaper")
                    assert call("status")["nativeWorkerPid"]==worker
                    assert call("testMonitor",device="",firstKey=True)["keyHandle"]<0
                    assert not win.visible(host) and not win.visible(child(parent_window,"Action75DesktopSurface")[0])
                    check_taskbars(False)
                    assert call("testMonitor",device="A",width=640,height=360,firstKey=True)["keyHandle"]>0
                    assert win.visible(child(parent_window,"Action75DesktopSurface")[0])
                    check_taskbars(True)
                    call("testMonitor",device="")
                    win.wait_for(lambda:call("status")["graphicsSuspended"],"detached graphics release")
                    assert_hidden()
                    restored=call("testMonitor",device="A",width=640,height=360,firstKey=True)
                    assert restored["nativeWorkerPid"]!=worker and restored["keyHandle"]>0 and restored["desktopLayerActive"],restored
                    saved=call("getPackSettings",id=pack_id)["values"][control]
                    assert abs(saved-opaque*0.7)<0.001,saved
                    if layout=="modern":
                        # Restart only our mock shell. The IPC window must outlive its Explorer child.
                        assert win.terminate(shell.handle,0) and not win.wait(shell.handle,5000)
                        win.post(host,0x001A,0,0)
                        assert not win.visible(host) and call("status")["nativeWorkerPid"]==restored["nativeWorkerPid"]
                        fixtures.enter_context(process([fixture,layout],root,name))
                        progman=win.wait_for(lambda:top("Progman"),"replacement shell")[0]
                        win.post(host,0x001A,0,0)
                        parent_window=progman
                        win.wait_for(lambda:any(win.visible(h) for h in child(progman,"Action75DesktopSurface")),"restored shell layer")
                        rebuilt=call("status")
                        assert rebuilt["nativeWorkerPid"]==restored["nativeWorkerPid"]
                        assert rebuilt["mediaBackgroundReady"] and rebuilt["mediaBackgroundId"]=="test-underlay",rebuilt
                        assert rebuilt["mediaBackgroundLoadAttempts"]>restored["mediaBackgroundLoadAttempts"],rebuilt
                        check_taskbars(True)
                assert hide_taskbar(False)["hideKeyboardTaskbar"] is False
                check_taskbars(False)
                hide_taskbar(True)
                check_taskbars(True)
                if layout=="classic" and presentation=="native":
                    assert win.terminate(player.handle,0)
                else:
                    call("stop")
                assert win.wait(player.handle,5000)==0
                check_taskbars(False)
                assert not child(parent_window,"Action75DesktopSurface")
    finally:
        win.close_desktop(desktop)

with tempfile.TemporaryDirectory(prefix="a75-desktop-qa-") as temp:
    root=Path(temp)
    for src,dst in [("assets/defaults/fm-calibration.json","data/fm-calibration.json"),
                    ("existing-resources/finalmouse/action75-ue-keymap.json","existing-resources/finalmouse/action75-ue-keymap.json")]:
        (root/dst).parent.mkdir(parents=True,exist_ok=True)
        shutil.copyfile(repo/src,root/dst)
    media=root/"wallpapers-native/test-underlay"
    media.mkdir(parents=True)
    shutil.copyfile(repo/"wallpapers-native/afterimage/background.png",media/"test.png")
    (media/"manifest.json").write_text(json.dumps(dict(version=1,id="test-underlay",name="Back",kind="image",background="test.png")))
    (root/"data/interactive-backgrounds.json").write_text(json.dumps({
        "*":"test-underlay"}))
    pack=root/"wallpapers-native/tidal-signal"
    shutil.copytree(repo/"examples/native-wallpapers/tidal-signal/pack",pack)
    marker="stage-"+uuid.uuid4().hex
    (pack/marker).touch()
    def fixture_stages():
        return [p.parent.parent for p in Path(tempfile.gettempdir()).glob("Action75-worker-*/pack/"+marker)]
    for file in ("manifest","settings"):
        path=pack/(file+".json")
        obj=json.loads(path.read_text(encoding="utf8"))
        if file=="manifest":
            obj["desktopOpacityControl"]="desktop"
        else:
            obj["groups"][0]["controls"].append(dict(id="desktop",label="alpha",type="slider",min=0,max=100,default=100,step=1))
        path.write_text(json.dumps(obj),encoding="utf8")
    for layout,presentation in (("modern","native"),("classic","native"),("modern","shared")):
        exercise(root,layout,presentation)
        if layout=="classic":
            # This case forcibly terminates the host before its destructor runs.
            stages=fixture_stages()
            assert len(stages)==1 and stages[0].with_suffix(".cleanup").is_file(),stages
        else:
            assert not fixture_stages(), "A previous fixture's worker directory was not reclaimed"
        print(layout,presentation,"passed",flush=True)
    with win.per_monitor_coordinates():
        for layout in ("race","unaware","system-aware","hidden-worker","clipped-worker"):
            exercise(root,layout,"native")
            print(layout,"preview and save passed",flush=True)
    legacy="patatap-custom-7535a978"
    shutil.copytree(repo/"wallpapers-native"/legacy, root/"wallpapers-native"/legacy)
    exercise(root,"modern","native",legacy,"backgroundOpacity",1)
    print("modern D3D11 wallpaper passed",flush=True)
    exercise(root,"modern","native",rollback_target=legacy)
    print("DX12 output recovery clears its stale error",flush=True)
    log=(root/"logs/player.log").read_text(encoding="utf8")
    for marker in ("CreateWindowExW.child win32=5","SetWindowPos.popup win32=5",
                   "mode=regional","mode=independent","desktop-layer resumed","uiAccess="):
        assert marker in log,marker
    for marker in ("desktop-layer fallback","SetWindowPos.child win32=",
                   "bind.child injected-composition-failure","bind.popup injected-composition-failure"):
        assert marker in log,marker
    # Both preview and save failures must be diagnosable automatically.
    for action in ("previewPackSettings","setPackSettings"):
        failures=[line for line in log.splitlines() if "profile action="+action+" " in line and
                  "injected-composition-failure" in line]
        assert failures,action
        for line in failures:
            for detail in ("stage=desktop result=failed","requestedOpacityPct=50.",
                           "output=0,0,640,360","renderer=dx","shellRect=","elapsed_ms="):
                assert detail in line,line
    assert not any("profile action=" in line and "result=ok" in line for line in log.splitlines())
