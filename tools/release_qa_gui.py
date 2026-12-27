"""Run the installed controller on a Windows desktop that is never activated."""

from contextlib import contextmanager
import ctypes as C
from ctypes import wintypes as W
from pathlib import Path
import re
import subprocess
import sys
import time
import uuid


def api(dll, name, result, *args):
    fn = getattr(dll, name)
    fn.restype = result
    fn.argtypes = args
    return fn


def checked(result):
    if not result:
        raise C.WinError(C.get_last_error())
    return result


class Startup(C.Structure):
    _fields_ = [
        ("cb", W.DWORD), ("reserved", W.LPWSTR), ("desktop", W.LPWSTR), ("title", W.LPWSTR),
        *[(field, W.DWORD) for field in ("x", "y", "width", "height", "cols", "rows", "fill", "flags")],
        ("show", W.WORD), ("reserved_bytes", W.WORD), ("reserved_ptr", C.c_void_p),
        ("stdin", W.HANDLE), ("stdout", W.HANDLE), ("stderr", W.HANDLE),
    ]


class Process(C.Structure):
    _fields_ = [("handle", W.HANDLE), ("thread", W.HANDLE), ("pid", W.DWORD), ("tid", W.DWORD)]


USER = C.WinDLL("user32", use_last_error=True)
KERNEL = C.WinDLL("kernel32", use_last_error=True)
VISIT = C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
create_desktop = api(USER, "CreateDesktopW", W.HANDLE, W.LPCWSTR, W.LPCWSTR,
                     C.c_void_p, W.DWORD, W.DWORD, C.c_void_p)
close_desktop = api(USER, "CloseDesktop", W.BOOL, W.HANDLE)
enum_desktop = api(USER, "EnumDesktopWindows", W.BOOL, W.HANDLE, VISIT, W.LPARAM)
enum_children = api(USER, "EnumChildWindows", W.BOOL, W.HWND, VISIT, W.LPARAM)
window_title = api(USER, "GetWindowTextW", C.c_int, W.HWND, W.LPWSTR, C.c_int)
window_class = api(USER, "GetClassNameW", C.c_int, W.HWND, W.LPWSTR, C.c_int)
window_owner = api(USER, "GetWindowThreadProcessId", W.DWORD, W.HWND, C.POINTER(W.DWORD))
client_rect = api(USER, "GetClientRect", W.BOOL, W.HWND, C.POINTER(W.RECT))
window_dpi = api(USER, "GetDpiForWindow", W.UINT, W.HWND)
thread_dpi = api(USER, "SetThreadDpiAwarenessContext", W.HANDLE, W.HANDLE)
visible = api(USER, "IsWindowVisible", W.BOOL, W.HWND)
enabled = api(USER, "IsWindowEnabled", W.BOOL, W.HWND)
post = api(USER, "PostMessageW", W.BOOL, W.HWND, W.UINT, W.WPARAM, W.LPARAM)
send_timeout = api(USER, "SendMessageTimeoutW", W.LPARAM, W.HWND, W.UINT,
                   W.WPARAM, W.LPARAM, W.UINT, W.UINT, C.POINTER(C.c_size_t))
spawn = api(KERNEL, "CreateProcessW", W.BOOL, W.LPCWSTR, W.LPWSTR, C.c_void_p, C.c_void_p,
            W.BOOL, W.DWORD, C.c_void_p, W.LPCWSTR, C.POINTER(Startup), C.POINTER(Process))
wait = api(KERNEL, "WaitForSingleObject", W.DWORD, W.HANDLE, W.DWORD)
terminate = api(KERNEL, "TerminateProcess", W.BOOL, W.HANDLE, W.UINT)
close = api(KERNEL, "CloseHandle", W.BOOL, W.HANDLE)
exit_code = api(KERNEL, "GetExitCodeProcess", W.BOOL, W.HANDLE, C.POINTER(W.DWORD))


def use_ordinary_privileges():
    """Run installer QA under the same account with ordinary permissions."""
    import win32api
    import win32event
    import win32process
    import win32security as security

    current = win32api.GetCurrentProcess()
    token = security.OpenProcessToken(current, security.TOKEN_QUERY)
    try:
        if not security.GetTokenInformation(token, security.TokenElevation):
            return
    finally:
        token.Close()
    access = (security.TOKEN_QUERY | security.TOKEN_DUPLICATE |
              security.TOKEN_ASSIGN_PRIMARY | security.TOKEN_ADJUST_DEFAULT)
    token = security.OpenProcessToken(current, access)
    try:
        limited = security.CreateRestrictedToken(token, 0x5, [], [], [])  # LUA_TOKEN | DISABLE_MAX_PRIVILEGE
    finally:
        token.Close()
    try:
        user, _ = security.GetTokenInformation(limited, security.TokenUser)
        system = security.CreateWellKnownSid(security.WinLocalSystemSid, None)
        acl = security.ACL()
        for sid in (user, system):
            acl.AddAccessAllowedAce(security.ACL_REVISION, 0x10000000, sid)  # GENERIC_ALL
        security.SetTokenInformation(limited, security.TokenOwner, user)
        security.SetTokenInformation(limited, security.TokenDefaultDacl, acl)
        medium = security.CreateWellKnownSid(67, None)  # WinMediumLabelSid
        security.SetTokenInformation(limited, security.TokenIntegrityLevel, (medium, 0x20))
        if security.GetTokenInformation(limited, security.TokenElevation):
            raise RuntimeError("Windows did not create an ordinary token for installer QA")
        command = subprocess.list2cmdline([sys.executable, *sys.orig_argv[1:]])
        process, thread, _, _ = win32process.CreateProcessAsUser(
            limited, sys.executable, command, None, None, False, 0, None, None, win32process.STARTUPINFO()
        )
    finally:
        limited.Close()
    try:
        win32event.WaitForSingleObject(process, win32event.INFINITE)
        raise SystemExit(win32process.GetExitCodeProcess(process))
    finally:
        process.Close()
        thread.Close()


def wait_for(callback, condition, seconds=12):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if result := callback():
            return result
        time.sleep(0.06)
    raise TimeoutError(f"Timed out waiting for {condition}")


def text_of(reader, window):
    text = C.create_unicode_buffer(256)
    reader(window, text, len(text))
    return text.value


def matching_windows(enumerate_windows, parent, predicate):
    windows = []

    @VISIT
    def collect(window, _):
        if predicate(window):
            windows.append(window)
        return True

    enumerate_windows(parent, collect, 0)
    return windows


def spawn_on_desktop(command, app, name):
    process = Process()
    process.desktop = name
    startup = Startup(cb=C.sizeof(Startup), desktop=name)
    command_line = C.create_unicode_buffer(subprocess.list2cmdline(command))
    checked(spawn(str(command[0]), command_line, None, None, False, 0, None, str(app),
                  C.byref(startup), C.byref(process)))
    return process


@contextmanager
def installer_on_desktop(command, app, panel):
    process = spawn_on_desktop(command, app, panel.desktop)
    try:
        yield process
    finally:
        if wait(process.handle, 0) != 0:
            terminate(process.handle, 1)
            wait(process.handle, 5000)
        close(process.thread)
        close(process.handle)


def wait_for_process(process, seconds):
    if wait(process.handle, seconds * 1000) != 0:
        raise TimeoutError(f"Test process {process.pid} did not exit")
    code = W.DWORD()
    checked(exit_code(process.handle, C.byref(code)))
    return code.value


@contextmanager
def manager_session(manager, app, *args):
    name = "Action75ReleaseQA-" + uuid.uuid4().hex
    desktop = checked(create_desktop(name, None, None, 0, 0x01FF, None))
    process = Process()
    try:
        process = spawn_on_desktop([manager, "--root", app, *args], app, "WinSta0\\" + name)
        process.qa_desktop = desktop

        def windows(title, class_name=None):
            def matches(window):
                owner = W.DWORD()
                window_owner(window, C.byref(owner))
                return (owner.value == process.pid and title in text_of(window_title, window)
                        and (class_name is None or text_of(window_class, window) == class_name))

            return matching_windows(enum_desktop, desktop, matches)

        yield process, windows
    finally:
        if process.handle:
            if wait(process.handle, 0) != 0:
                for window in windows("Action75 Wallpaper"):
                    post(window, 0x0010, 0, 0)  # WM_CLOSE on the test controller
                if wait(process.handle, 8_000) != 0:
                    terminate(process.handle, 1)
                    wait(process.handle, 5_000)
            close(process.thread)
            close(process.handle)
        close_desktop(desktop)


def _control_query(hwnd, message, capacity=0, pointer=0):
    result = C.c_size_t()
    checked(send_timeout(hwnd, message, capacity, pointer, 2, 2_000, C.byref(result)))
    return result.value


def _control_text(hwnd):
    # GetWindowText cannot read the contents of another process's edit.
    value = C.create_unicode_buffer(65536)
    _control_query(hwnd, 0x000D, len(value), C.addressof(value))  # WM_GETTEXT
    return value.value


def _verify_license_text(captions, source):
    expected = source.read_text("utf-8-sig").strip()
    if not expected or not any(s.replace("\r", "").strip() == expected for s in captions):
        raise RuntimeError("License page does not display the complete candidate EULA")


def verify_setup_agreement(installer, source, qa_id, language):
    """Exercise the interactive wizard on a private desktop. Never click Next."""
    if language not in ("english", "chinesesimp") or not re.fullmatch("[a-f0-9]{32}", qa_id):
        raise ValueError("Invalid language or isolated QA ID")
    if not installer.name.startswith("Action75-Wallpaper-QA-Setup-"):
        raise ValueError("Use a private QA installer")
    name = "Action75ReleaseQA-" + uuid.uuid4().hex
    desktop = checked(create_desktop(name, None, None, 0, 0x01FF, None))
    session = Process()
    session.desktop = "WinSta0\\" + name
    target = installer.parent / name
    command = [installer, "/SP-", f"/LANG={language}", "/NORESTART", "/NOCLOSEAPPLICATIONS",
               "/NOICONS", f"/DIR={target}"]
    try:
        with installer_on_desktop(command, installer.parent, session) as setup:
            wizard = wait_for(lambda: matching_windows(
                enum_desktop, desktop,
                lambda w: visible(w) and text_of(window_class, w) == "TWizardForm"
                and qa_id in text_of(window_title, w)), "license page on the private desktop", 30)[0]
            try:
                controls = matching_windows(enum_children, wizard, visible)
                captions = {hwnd: _control_text(hwnd) for hwnd in controls}
                _verify_license_text(captions.values(), source)
                radios = [h for h in controls if text_of(window_class, h) == "TNewRadioButton"]
                assert len(radios) == 2, [text_of(window_class, h) for h in controls]
                declined, = [h for h in radios if re.search(r"not accept|不", captions[h])]
                agree, = [h for h in radios if h != declined]
                next_button, = [h for h in controls if captions[h].replace("&", "").startswith(("Next", "下一步"))]
                assert _control_query(declined, 0x00F0) == 1 and not enabled(next_button)
                checked(post(agree, 0x00F5, 0, 0))
                wait_for(lambda: enabled(next_button) and _control_query(agree, 0x00F0) == 1,
                         "accepting the EULA to enable Next")
                checked(post(declined, 0x00F5, 0, 0))
                wait_for(lambda: not enabled(next_button) and _control_query(declined, 0x00F0) == 1,
                         "declining the EULA to block Next again")
            finally:
                checked(post(wizard, 0x0010, 0, 0))  # WM_CLOSE
                def close_prompt():
                    if wait(setup.handle, 0) == 0:
                        return True
                    for dialog in matching_windows(enum_desktop, desktop, lambda w:
                            visible(w) and text_of(window_class, w) == "#32770"):
                        post(dialog, 0x0111, 6, 0)  # IDYES on Inno's exit confirmation
                    return False
                wait_for(close_prompt, "cancellation of the QA setup wizard")
            code = wait_for_process(setup, 5)
            assert code != 0 and not target.exists()
            return dict(language=language, fullTextVerified=True, defaultDeclined=True,
                        acceptEnablesNext=True, declineBlocksNext=True, cancelExitCode=code,
                        installationCreated=False)
    finally:
        close_desktop(desktop)


def choose_update_agreement(panel, source, *, accept):
    """Respond only on the manager's private test desktop, never the active one.

    The Inno loader creates a separate process, so the manager's PID filter
    cannot see this particular dialog.
    """
    if not panel.desktop.startswith("WinSta0\\Action75ReleaseQA-"):
        raise ValueError("An isolated QA desktop is required")
    labels = {
        "Action75 Wallpaper - License Agreement": ("I accept the agreement", "Continue update", "Cancel update"),
        "Action75 Wallpaper - 软件许可协议": ("我同意本协议", "继续更新", "取消更新"),
    }
    dialogs = wait_for(lambda: matching_windows(
        enum_desktop, panel.qa_desktop,
        lambda hwnd: visible(hwnd) and text_of(window_title, hwnd) in labels),
        "update license on the private desktop", seconds=45)
    assert len(dialogs) == 1
    title = text_of(window_title, dialogs[0])
    accept_label, continue_label, cancel_label = labels[title]

    children = matching_windows(enum_children, dialogs[0], visible)
    controls = {_control_text(hwnd): hwnd for hwnd in children}
    checkbox, proceed, cancel = (controls[label] for label in (accept_label, continue_label, cancel_label))
    _verify_license_text(controls, source)
    assert _control_query(checkbox, 0x00F0) == 0 and not enabled(proceed) and enabled(cancel)  # BM_GETCHECK
    if accept:
        checked(post(checkbox, 0x00F5, 0, 0))  # BM_CLICK
        wait_for(lambda: enabled(proceed) and _control_query(checkbox, 0x00F0) == 1,
                 "agreement checkbox to enable the update")
    checked(post(proceed if accept else cancel, 0x00F5, 0, 0))
    return {"accepted": accept, "title": title, "fullTextVerified": True, "initiallyUnchecked": True}


def screenshot(manager, app, image, *args):
    with manager_session(manager, app, "--screenshot", str(image), "--exit-after-screenshot", *args) as (process, _):
        if wait(process.handle, 40_000) != 0:
            raise TimeoutError(f"Screenshot did not finish: {image.name}")
        code = W.DWORD()
        checked(exit_code(process.handle, C.byref(code)))
        if code.value or not image.is_file():
            raise RuntimeError(f"Controller screenshot failed with exit code {code.value}: {image.name}")


@contextmanager
def per_monitor_coordinates():
    previous = checked(thread_dpi(C.c_void_p(-4)))  # PER_MONITOR_AWARE_V2
    try:
        yield
    finally:
        checked(thread_dpi(previous))


def import_wallpaper(manager, app, source, published, ready_image, *, click=None,
                     execution_mode=None, consent_click=None):
    if execution_mode not in (None, "sandbox", "ordinary"):
        raise ValueError("Invalid QA execution mode")
    args = ["--screenshot-size", "1380", "880", "--screenshot", str(ready_image)]
    modal_image = ready_image.with_name(ready_image.stem + "-execution-choice.png")
    modal_log = app / "logs/manager.log"
    if execution_mode:
        # Capture the gallery independently; the second session will capture
        # the actual rendered consent modal instead of a static gallery.
        screenshot(manager, app, ready_image, "--screenshot-size", "1380", "880")
        args = ["--screenshot-size", "1380", "880", "--screenshot", str(modal_image),
                "--screenshot-tab", "execution-choice"]
    with per_monitor_coordinates(), manager_session(manager, app, *args) as (_, windows):
        window = wait_for(lambda: windows("Action75 Wallpaper"), "the test controller")[0]
        if execution_mode:
            wait_for(lambda: visible(window), "the visible private gallery")
            time.sleep(2)
        else:
            wait_for(ready_image.is_file, "the first gallery frame", seconds=20)
        prior_log = modal_log.read_bytes() if modal_log.exists() else b""
        prior_modal_count = prior_log.count(b"external execution choice modal shown source=import")
        prior_geometry_count = prior_log.count(b"execution-choice screenshot geometry")
        client = W.RECT()
        checked(client_rect(window, C.byref(client)))
        scale = window_dpi(window) / 96
        # The inspector is folded. Position relative to the gallery's right edge in logical pixels.
        zip_file = source.is_file() and source.suffix.lower() == ".zip"
        media_file = source.is_file() and not zip_file
        button_inset = 172
        logical_x, logical_y = click or (client.right / scale - button_inset, 96 if client.bottom / scale >= 760 else 85)
        def click_at(lx, ly):
            point = (round(ly * scale) << 16) | round(lx * scale)
            for message, argument, position in (
                (0x0086, 1, 0), (0x0006, 1, 0), (0x0007, 0, 0),
                (0x0200, 0, point - 2), (0x0200, 0, point), (0x0201, 1, point), (0x0202, 0, point),
            ):
                checked(post(window, message, argument, position))
        click_at(logical_x, logical_y)
        time.sleep(.25)
        click_at(logical_x, logical_y + (31 if media_file else 97 if zip_file else 123))

        def pickers():
            title = "选择视频或图片" if media_file else "选择互动壁纸 ZIP" if zip_file else "选择要导入"
            return windows(title, "#32770")

        dialog = wait_for(
            pickers, f"the import folder picker at logical position {logical_x}, {logical_y}"
        )[0]
        edits = wait_for(lambda: matching_windows(
            enum_children, dialog, lambda hwnd: visible(hwnd) and text_of(window_class, hwnd) == "Edit"),
            "the folder picker input")
        value = C.create_unicode_buffer(str(source))
        outcome = C.c_size_t()
        checked(send_timeout(edits[-1], 0x000C, 0, C.addressof(value), 2, 2_000, C.byref(outcome)))
        checked(outcome.value)
        checked(post(dialog, 0x0111, 1, 0))  # IDOK, scoped to this picker's PID and desktop
        time.sleep(0.35)
        if pickers():
            checked(post(dialog, 0x0111, 1, 0))
        if execution_mode:
            def fresh_modal():
                return (modal_log.exists() and
                        modal_log.read_bytes().count(b"external execution choice modal shown source=import")
                        > prior_modal_count)
            wait_for(fresh_modal, "the imported revision's actual execution choice", seconds=20)
            wait_for(modal_image.is_file, "rendered execution choice screenshot", seconds=20)
            assert not published.exists(), "Unaccepted executable import was already published"
            # Before pressing an actual button, ensure no executable trial
            # has launched in this private installation. Do not inspect
            # command lines belonging to other installations.
            import psutil
            for proc in psutil.process_iter(["name"]):
                if (proc.info["name"] or "").casefold() != "action75native.exe":
                    continue
                try:
                    if not Path(proc.exe()).resolve().is_relative_to(app.resolve()):
                        continue
                    assert "--import-trial" not in proc.cmdline(), "Unaccepted executable trial launched"
                except (psutil.NoSuchProcess, psutil.AccessDenied):
                    continue
            if consent_click is None:
                # Actual response rect from the opt-in real rendered frame,
                # not a guessed control ID or application-side approval.
                matches = re.findall(
                    rb"execution-choice screenshot geometry sandbox_x_px=(\d+) sandbox_y_px=(\d+) ordinary_x_px=(\d+) ordinary_y_px=(\d+) pixels_per_point=([0-9.]+)",
                    modal_log.read_bytes())
                if len(matches) <= prior_geometry_count:
                    raise RuntimeError(f"Review real modal screenshot {modal_image}; pass --execution-click X Y for {execution_mode}")
                sx, sy, ox, oy, pixels_per_point = matches[-1]
                from struct import unpack
                header = modal_image.read_bytes()[:24]
                assert header[:8] == b"\x89PNG\r\n\x1a\n", "Screenshot did not contain PNG"
                width, height = unpack(">II", header[16:24])
                px, py = map(int, (sx, sy) if execution_mode == "sandbox" else (ox, oy))
                assert 0 <= px < width and 0 <= py < height, (px, py, width, height)
                client = W.RECT()
                checked(client_rect(window, C.byref(client)))
                assert 0 <= px < client.right and 0 <= py < client.bottom, (px, py)
                consent_click = (px / scale, py / scale)
            click_at(*consent_click)
        # A cold DX12 trial alone may take 33 seconds, before publication.
        wait_for(published.is_file, "the imported wallpaper manifest", seconds=45)
