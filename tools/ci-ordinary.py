"""Run Windows player checks with the same non-elevated token as the desktop app."""

from pathlib import Path
import subprocess
import sys

from release_qa_gui import use_ordinary_privileges


if __name__ == "__main__":
    if len(sys.argv) < 2 or sys.argv[1] not in ("release_build.py", "verify-wallpaper-behavior.py"):
        raise SystemExit("Expected a player verification script")
    use_ordinary_privileges()
    script = Path(__file__).with_name(sys.argv[1])
    raise SystemExit(subprocess.call([sys.executable, "-B", script, *sys.argv[2:]]))
