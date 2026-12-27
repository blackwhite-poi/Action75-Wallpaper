"""Offline executable checks shared by the installed-update QA scenarios."""

from release_build import OUTPUTS
from release_payload import DATA_WORKER, GAME_INPUT, digest


def snapshot(app, *, legacy=False, allow_missing_data_worker=False):
    """Explicit legacy snapshots may lack previously unreleased helper binaries."""
    hashes = {}
    for relative in OUTPUTS:
        try:
            hashes[relative.as_posix()] = digest(app / relative)
        except FileNotFoundError:
            if not ((legacy and relative == GAME_INPUT) or
                    (allow_missing_data_worker and relative == DATA_WORKER)):
                raise
    return hashes


def verify_binaries(app, expected, *, legacy=False, allow_missing_data_worker=False):
    # Always inspect every known executable, even when the old installation
    # didn't have one. A newly added helper must disappear after rollback.
    actual = snapshot(app, legacy=legacy, allow_missing_data_worker=allow_missing_data_worker)
    changed = sorted(key for key in actual.keys() | expected.keys()
                     if actual.get(key) != expected.get(key))
    if changed:
        raise RuntimeError(f"Wrong executable bytes: {', '.join(changed)}")
    return actual


def verify_input_status(status, expected=True):
    # Older players omit the capability entirely. Current builds must report it.
    if status.get("gameInputAvailable", False) is not expected:
        raise RuntimeError(f"Unexpected game input availability (expected {expected})")
