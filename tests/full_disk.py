"""Fills a real, small disk while everything runs, then prunes. macOS only.

    python3 tests/full_disk.py

Pruning is the way out of a full disk, so it must work on one, also after both
recorders have used up their spare files and stopped. Then they must go on.
"""

import argparse
import contextlib
import json
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import break_it
from power_cut import new_disk, run


def main(options):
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
                with contextlib.suppress(OSError), open(disk / f"filler{block}", "wb", buffering=0) as filler:
                    while filler.write(bytes(block)) == block:
                        pass
            try:
                (disk / "one-more").write_bytes(bytes(1 << 16))
                raise AssertionError("the disk is not full")
            except OSError as error:
                print("the disk:", error.strerror)
            time.sleep(options.wait)
            stopped = [name for name in ("A", "B") if rig.up[name].poll() is not None]
            out = subprocess.run([rig.build / "tool", "prune", "--dir", rig.dir], capture_output=True, text=True)
            print("a full disk was pruned:", (out.stdout or out.stderr).strip(), "recorders that had stopped:", stopped)
            assert out.returncode == 0 and json.loads(out.stdout)["deleted"] > 0
            for name in stopped:
                rig.start(name)
            before = rig.view()["seq"]
            rig.wait("both logs to grow again", lambda: min(map(int.__sub__, rig.view()["seq"], before)) > 1_000)
            return 0
        finally:
            rig.close(False)
    finally:
        subprocess.run(["hdiutil", "detach", "-force", disk], capture_output=True)
        shutil.rmtree(work)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--wait", type=float, default=5, help="how long the disk stays full before anybody looks")
    sys.exit(main(parser.parse_args()))
