"""Observe an unavailable presentation result from another process."""
import ctypes
import json
import time
import uuid

from execution_choices import choose_fixture_mode
import release_qa_gui as win


def exercise_timeout(call, select, saved, proc, desktop):
    def check(ok, detail):
        if not ok:
            raise AssertionError(detail)

    def stored():
        return json.loads(saved.read_text(encoding="utf-8"))["packId"]

    def hold(name, last, outcome="delay"):
        choose_fixture_mode(call, name)
        call("testFirstPresent", id=name, result=outcome, delayMs=1400)
        ticket = uuid.uuid4().hex
        started = call("beginWallpaperSelection", id=name, clientRequestId=ticket)
        check(started["state"] == "loading", started)

        def unknown():
            s = call()
            if s["presentation"] == "unknown":
                return s
            state = call("wallpaperSelection", clientRequestId=ticket)
            check(state["state"] == "loading", ("No pending submission to query", state["state"], s["presentation"]))

        status = win.wait_for(unknown, "in-flight output result", 8)
        check(not status["outputReady"] and status["presentPending"], status)
        check(status["lastConfirmedPackId"] == last and status["lastConfirmedAgeMs"] >= 0, status)
        check(stored() == last, "unconfirmed choice saved")
        serial = status["presentAttempt"]
        now = time.monotonic()
        for _ in range(3):
            receipt = call("wallpaperSelection", clientRequestId=ticket)
            check(receipt["state"] == "loading" and receipt["requestId"] == started["requestId"], receipt)
            pending = call()
            check(pending["presentAttempt"] == serial and pending["presentation"] == "unknown", pending)
        check(time.monotonic() - now < .55, "status and ticket polling blocked behind the driver")
        blocked = call("selectPack", id="manual", fail=True)
        check(blocked.get("notDispatched") and blocked.get("presentBusy"), blocked)
        check(stored() == last, "handoff while driver held its slot")
        return ticket

    host, = win.matching_windows(win.enum_desktop, desktop,
                                 lambda h: win.text_of(win.window_class, h) == "Action75NativeWindow")

    def notify(message, value):
        result = ctypes.c_size_t()
        win.checked(win.send_timeout(host, message, value, 0, 2, 450, ctypes.byref(result)))

    select("manual")
    ticket = hold("previous", "manual")
    notify(0x02B1, 8)  # A duplicate unlock is not a lock.
    notify(0x8000 + 54, 1)  # Stale desktop-layer HWND.
    check(win.visible(host), "unrelated notification hid the active output")
    pause = call("pause", fail=True)
    check(pause.get("settling") and pause.get("outcomeUnknown"), pause)
    check(not call()["paused"], "pause confirmed before submission settled")
    win.wait_for(lambda: call()["paused"], "pause after settlement", 6)
    settled = call("wallpaperSelection", clientRequestId=ticket)
    check(settled["state"] == "ready" and stored() == "previous", settled)
    check(call("resume")["packId"] == "previous", settled)
    print("DX12 delay: one slot, responsive polling and pause after completion", flush=True)

    ticket = hold("legacy", "previous", "delayBusy")
    notify(0x001A, 0)  # WM_SETTINGCHANGE must not swallow a definitive failure.
    finished = win.wait_for(lambda: r if (r := call("wallpaperSelection", clientRequestId=ticket))["state"]
                            != "loading" else None, "late busy decision", 6)
    check(finished["state"] == "failed" and stored() == "previous", finished)
    win.wait_for(lambda: call()["outputReady"] and call()["packId"] == "previous", "rollback", 8)
    print("A late busy result never resubmitted the provisional frame", flush=True)

    # Both transitions arrive while DXGI owns the chain. Even though the
    # session is unlocked again, that attempt cannot validate a new lease.
    ticket = hold("manual", "previous")
    notify(0x02B1, 7)  # WTS_SESSION_LOCK
    check(not win.visible(host), "revoked output remained visible while waiting for a receipt")
    notify(0x02B1, 8)  # WTS_SESSION_UNLOCK
    check(call()["presentation"] == "unknown", "the slot was released by unlocking")
    late = win.wait_for(lambda: r if (r := call("wallpaperSelection", clientRequestId=ticket))["state"]
                        != "loading" else None, "settlement after session change", 7)
    check(late["state"] == "cancelled" and stored() == "previous",
          ("An intervening lock must revoke the old attempt", late["state"], stored()))
    win.wait_for(lambda: call()["outputReady"] and call()["packId"] == "previous", "session recovery", 8)
    print("Rapid lock/unlock did not merge away the revocation", flush=True)

    # A legacy synchronous selection cannot monopolize the only pipe when
    # output stops responding. Report ambiguity, then service queries.
    choose_fixture_mode(call, "manual")
    call("testFirstPresent", id="manual", result="delay", delayMs=1400)
    legacy = call("selectPack", id="manual", fail=True)
    check(legacy.get("outcomeUnknown") and call()["presentation"] == "unknown", legacy)
    notify(0x007E, 32)  # WM_DISPLAYCHANGE
    win.wait_for(lambda: call()["outputReady"] and call()["packId"] == "previous", "topology recovery", 8)
    check(stored() == "previous", "retired display generation changed the saved choice")
    print("A delayed legacy selection left the pipe available during the display change", flush=True)

    hold("legacy", "previous")
    start = time.monotonic()
    check(call("stop")["stopping"], "stop request rejected")
    check(time.monotonic() - start < .4, "exit request waited for driver")
    check(win.wait(proc.handle, 0) == 258, "driver-owned resources abandoned at shutdown")
    check(win.wait_for_process(proc, 6) == 0, "shutdown did not drain")
    check(stored() == "previous", "retired generation published after stop")
    print("DX11 delay: stop acknowledged promptly, retired result could not commit", flush=True)
