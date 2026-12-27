"""First host submission when the selected import keeps the same wallpaper ID."""
import json
import shutil
import time
import uuid

from execution_choices import choose_fixture_mode


def exercise_submission_revisions(root, call, select, restart):
    # The driver adds the repository's tools directory to sys.path at startup.
    import release_qa_gui as win

    name = "author-submission"
    folder = root / "wallpapers-native" / name
    profile = root / "state/wallpaper-settings" / (name + ".json")
    history = root / "state/wallpaper-versions" / (name + ".json")

    def check(ok, detail):
        if not ok:
            raise AssertionError(detail)

    def publish(number, *, same_control=None):
        revision = f"v-{number:040x}"
        prefix = f".action75-versions/{revision}/"
        package = folder / prefix
        package.mkdir(parents=True)
        manifest = dict(version=1, id=name, name=name, kind="native", abi=2, renderer="d3d12",
                        entry="wallpaper.dll", settings="settings.json")
        (package / "manifest.json").write_text(json.dumps(manifest))
        control = dict(id=f"gain{same_control or number}", label="Gain", type="slider", default=1, min=0, max=2, step=1)
        schema = dict(version=1, presentation="layered",
                      groups=[dict(id="appearance", label="Appearance", controls=[control])])
        (package / "settings.json").write_text(json.dumps(schema))
        shutil.copyfile(folder.parent / "manual/wallpaper.dll", package / "wallpaper.dll")
        manifest.update(_action75Revision=revision, entry=prefix + "wallpaper.dll",
                        settings=prefix + "settings.json")
        wrapper = folder / "publish.json"
        wrapper.write_text(json.dumps(manifest))
        target = folder / "manifest.json"
        # Match the manager's bounded publication protocol. Windows can
        # refuse replacement while the player reads the previous wrapper.
        previous = target.read_bytes() if target.exists() else None
        for wait in (0, .01, .02, .04, .08):
            if wait:
                time.sleep(wait)
                check(target.read_bytes() == previous, "Another publisher changed this fixture")
            try:
                wrapper.replace(target)
                break
            except OSError as failure:
                if previous is None or failure.winerror not in (5, 32, 33) or wait == .08:
                    raise
        return revision

    def refresh(revision):
        choose_fixture_mode(call, name)
        listed = next(p for p in call("listPacks") if p["id"] == name)
        check(listed["supported"] and listed["importedRevision"] == revision, listed)

    def record():
        return json.loads(history.read_text(encoding="utf-8-sig"))

    def live(revision, pending=False):
        def match():
            s = call()
            return s if (s["packId"] == name and s["importedRevision"] == revision and
                         s["nativeWorkerPid"] and s["outputReady"] and
                         s["restoringWallpaper"] == pending) else None
        return win.wait_for(match, f"live revision {revision}, pending={pending}", 10)

    def verify_rollback(previous, attempted, original):
        active = live(previous)
        receipt = record()
        check(receipt["lastSuccessfulRevision"] == previous and receipt["attemptedRevision"] == attempted, receipt)
        check(not active["paused"], active)
        # Check the actual file before getPackSettings can reset a live preview.
        stored = profile.read_bytes()
        check(stored == original, ("Failed upgrade rewrote settings", previous, original, stored))
        revision = active["packSettingsRevision"]
        # The last legitimate editor must not have to reload after a
        # failed upgrade. A no-op write with the reported token is valid.
        edit = win.wait_for(lambda: call("setPackSettings", id=name, values=json.loads(original)["values"],
                                         expectedRevision=revision, retry_busy=True), "edit restored profile")
        check(edit["revision"] == revision, ("Spurious profile conflict on rollback", revision, edit))
        settings = call("getPackSettings", id=name)
        check(settings["revision"] == revision and settings["values"] == json.loads(original)["values"], settings)
        check(profile.read_bytes() == original, "Unchanged profile was rewritten")

    one = publish(1)
    refresh(one)
    first = select(name)
    check(first["playback"]["importedRevision"] == one, first)
    edited = win.wait_for(lambda: call("setPackSettings", id=name, values={"gain1": 2}, retry_busy=True),
                          "save non-default R1 settings")
    saved = profile.read_bytes()
    check(json.loads(saved)["values"] == edited["values"] == {"gain1": 2}, edited)
    two = publish(2)
    refresh(two)
    call("testFirstPresent", id=name, result="fail")
    failure = select(name, expected="failed")
    check("present failed" in failure["error"], failure)
    prior = call("wallpaperSelection", clientRequestId=first["clientRequestId"])
    check(prior["state"] == "ready" and prior["playback"]["importedRevision"] == one, prior)
    verify_rollback(one, two, saved)
    restart()
    call("testMonitor", device="A", width=640, height=360)
    verify_rollback(one, two, saved)
    print("Same-ID first submission failure preserved R1 settings and restart fallback", flush=True)

    def supersede(previous, candidate, number, *, refresh_first, old_ticket=None, action="release"):
        # Wait for binding so a check limited to background preparation cannot pass.
        original = profile.read_bytes()
        call("testFirstPresent", id=name, result="busy")
        ticket = uuid.uuid4().hex
        started = call("beginWallpaperSelection", id=name, clientRequestId=ticket)
        check(started["state"] == "loading", started)
        provisional = live(candidate, pending=True)
        check(provisional["settingsSaved"] is None and provisional["revisionSaved"] is None,
              ("A provisional profile cannot assert a disk outcome", provisional["settingsSaved"],
               provisional["revisionSaved"]))
        pending = call("wallpaperSelection", clientRequestId=ticket)
        check(pending["state"] == "loading" and record()["lastSuccessfulRevision"] == previous, pending)
        check(profile.read_bytes() == original, "Busy candidate rewrote the live profile")
        protected = call("getProtectedImportRevisions", id=name)
        check(previous in protected and candidate in protected, protected)
        if old_ticket:
            old = call("wallpaperSelection", clientRequestId=old_ticket)
            check(old["state"] == "ready" and old["playback"]["importedRevision"] == previous, old)

        replacement = publish(number)
        if refresh_first:
            refresh(replacement)
        if action == "release":
            call("testFirstPresent", result="release")
        else:
            # A deferred selection must satisfy the same revision check as
            # Present. Do not let the next draw make that decision for us.
            state = call(action)
            check(state["paused"] if action == "pause" else not state["visible"], state)

        def completed():
            result = call("wallpaperSelection", clientRequestId=ticket)
            check(result["requestId"] == started["requestId"], result)
            return result if result["state"] != "loading" else None

        stale = win.wait_for(completed, "superseded submission", 10)
        check(stale["state"] == "failed",
              ("Superseded receipt", candidate, stale["state"], stale.get("playback", {}).get("importedRevision"), record()))
        if action != "release":
            call("testFirstPresent", result="release")
            call("resume" if action == "pause" else "show")
        verify_rollback(previous, candidate, original)
        if not refresh_first:
            refresh(replacement)
        committed = select(name)
        check(committed["playback"]["importedRevision"] == replacement, committed)
        receipt = record()
        check(receipt["lastSuccessfulRevision"] == replacement and not receipt["attemptedRevision"], receipt)
        check(json.loads(profile.read_bytes())["values"] == {f"gain{number}": 1}, "Replacement profile not saved")
        check(completed() == stale, "Failure receipt changed after committing replacement")
        print(f"R{number} superseded a bound candidate on {action}, catalog refreshed={refresh_first}", flush=True)
        return committed

    live_choice = supersede(one, two, 3, refresh_first=True)
    # Publish the successor while the cached catalog still names the candidate.
    for number, action in ((5, "release"), (7, "pause"), (9, "hide")):
        candidate = publish(number - 1)
        refresh(candidate)
        live_choice = supersede(live_choice["playback"]["importedRevision"], candidate, number,
                                refresh_first=False, old_ticket=live_choice["clientRequestId"], action=action)

    # A different writer wins the profile race. The window and version file
    # can still succeed. Saving unrelated player options must not change that
    # selection's profile outcome or overwrite the other writer's document.
    ten = publish(10)
    refresh(ten)
    call("testFirstPresent", id=name, result="busy")
    ticket = uuid.uuid4().hex
    started = call("beginWallpaperSelection", id=name, clientRequestId=ticket)
    check(started["state"] == "loading", started)
    live(ten, pending=True)
    other = json.loads(profile.read_bytes())
    check(other["values"] == {"gain9": 1}, other)
    other["revision"] += 10
    other["values"]["gain9"] = 2
    external = json.dumps(other).encode("utf-8")
    replacement = profile.with_suffix(".new")
    replacement.write_bytes(external)
    replacement.replace(profile)
    call("testFirstPresent", result="release")
    live(ten)
    check(record()["lastSuccessfulRevision"] == ten, record())
    for action in (None, "setSettings", "pause", "resume"):
        if action == "setSettings":
            call(action, settings={"fps": 60})
        elif action:
            call(action)
        receipt = call("wallpaperSelection", clientRequestId=ticket)
        check(receipt["state"] == "ready" and receipt["requestId"] == started["requestId"], receipt)
        playback = receipt["playback"]
        check(playback["importedRevision"] == ten and playback["revisionSaved"], playback)
        check(profile.read_bytes() == external, ("External edit overwritten", action))
        check(not playback["settingsSaved"], ("Unsaved wallpaper settings reported saved", action))
        check(not call()["settingsSaved"], ("Player forgot unsaved wallpaper settings", action))
    print("R10 submission preserved the concurrent R9 edit and its own unsaved settings receipt", flush=True)

    # Reverse the race. Once an explicit choice is accepted while suspended,
    # publishing a newer revision never implicitly replaces it on resume.
    for number, suspend, resume in ((11, "pause", "resume"), (13, "hide", "show")):
        call(suspend)
        chosen = publish(number)
        refresh(chosen)
        selection = select(name)
        check(selection["playback"]["importedRevision"] == chosen, selection)
        # A paused visible selection may draw the new still once. A hidden
        # one cannot issue a playback receipt before being shown.
        if suspend == "hide":
            check(record()["lastSuccessfulRevision"] != chosen, record())
            check(selection["playback"]["settingsSaved"] and selection["playback"]["revisionSaved"] is None,
                  "Hidden selection conflated stored profile with a confirmed presentation")
        else:
            check(selection["playback"]["paused"], selection)
        successor = publish(number + 1)
        refresh(successor)
        call(resume)
        win.wait_for(lambda: record()["lastSuccessfulRevision"] == chosen, "deferred playback receipt", 10)
        active = live(chosen)
        check(active["settingsSaved"] and active["revisionSaved"], active)
        listed = next(p for p in call("listPacks") if p["id"] == name)
        check(listed["importedRevision"] == successor and listed["importUpdatePending"], listed)
        print(f"R{number} stayed selected across {suspend}, publication and {resume}", flush=True)

    # Same schema, new directory. A second writer preserves the numeric
    # revision, so neither a schema check nor a comparison of file revisions
    # is enough to invalidate the provisional editor's token.
    fifteen = publish(15, same_control=13)
    refresh(fifteen)
    call("testFirstPresent", id=name, result="busy")
    ticket = uuid.uuid4().hex
    call("beginWallpaperSelection", id=name, clientRequestId=ticket)
    provisional = live(fifteen, pending=True)
    token = provisional["packSettingsRevision"]
    document = json.loads(profile.read_bytes())
    check(document["values"] == {"gain13": 1}, document)
    document["values"]["gain13"] = 2
    external = json.dumps(document).encode("utf-8")
    replacement.write_bytes(external)
    replacement.replace(profile)
    call("testFirstPresent", result="release")
    committed = live(fifteen)
    check(committed["revisionSaved"] and committed["settingsSaved"] is False, committed)
    refused = win.wait_for(lambda: call("setPackSettings", id=name, values={"gain13": 0},
                                       expectedRevision=token, retry_busy=True, fail=True), "stale editor rejection")
    check("settings changed" in refused["error"].lower() and profile.read_bytes() == external, refused)
    loaded = win.wait_for(lambda: call("getPackSettings", id=name, retry_busy=True), "refresh concurrent edit")
    check(loaded["revision"] > token and loaded["values"] == {"gain13": 2}, loaded)
    print("R15 rejected the provisional editor after a same-revision external write", flush=True)
