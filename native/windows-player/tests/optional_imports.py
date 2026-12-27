"""Check actual startup import directories, excluding delay imports, without launching either EXE."""
from pathlib import Path
import re
import subprocess
import sys


def check(linker, image):
    text = subprocess.check_output([linker, "/dump", "/dependents", image]).decode(errors="replace")
    # Each of the direct/delay dependency lists is a block of consecutive DLL names.
    # Select the direct block using kernel32 instead of localized dumpbin headings.
    groups = [set(re.findall(r"(?im)^[ \t]+([\w.-]+\.dll)[ \t]*$", block.lower()))
              for block in re.split(r"\n\s*\n", text.replace("\r", ""))]
    direct, = [group for group in groups if "kernel32.dll" in group]
    unexpected = direct.intersection({"mfplat.dll", "mf.dll", "d3dcompiler_47.dll"})
    if unexpected:
        raise RuntimeError(f"{Path(image).name} requires optional DLLs at startup: {sorted(unexpected)}")


if __name__ == "__main__":
    for binary in sys.argv[2:]:
        check(sys.argv[1], binary)
