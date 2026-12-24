"""Fills a real, small disk while everything runs, then prunes. macOS only.

    python3 tests/full_disk.py

Pruning is the way out of a full disk, so it must work on one.
"""

import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import break_it
from power_cut import new_disk, run


def main():
    work = Path(tempfile.mkdtemp(prefix="flux-full-"))
    disk, image = work / "disk", work / "disk.dmg"
    disk.mkdir()
    new_disk(image, "40m")
    run("hdiutil", "attach", "-nobrowse", "-mountpoint", disk, image)
    try:
        tempfile.tempdir = str(disk)
        rig = break_it.Rig(200_000, 3_000, seed=5, file_mb=1)
        try:
            time.sleep(4)  # Into the third file, with a checkpoint in it.
            for block in (1 << 16, 1 << 12):
                with open(disk / f"filler{block}", "wb", buffering=0) as filler:
                    try:
                        while filler.write(bytes(block)) == block:
                            pass
                    except OSError:
                        pass
            out = subprocess.run([rig.build / "tool", "prune", "--dir", rig.dir], capture_output=True, text=True)
            result = "FAIL" if out.returncode else "ok  "
            print(result, "a full disk can be pruned:", (out.stdout or out.stderr).strip())
            return out.returncode
        finally:
            rig.close(False)
    finally:
        subprocess.run(["hdiutil", "detach", "-force", disk], capture_output=True)
        shutil.rmtree(work)


if __name__ == "__main__":
    sys.exit(main())
