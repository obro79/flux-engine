"""The three tests of pair.py and safe.py that hold back a disk sync, or take away what was never
synced. There they run on macOS only, because slow_sync.h watches the syncs of macOS.

    python3 tests/power_linux.py                 all three
    python3 tests/power_linux.py unsynced torn   two copies: a note, or a big write, on its way to the disk
    python3 tests/power_linux.py power           the exchange on two machines, power is lost everywhere

The tests are the same. Only the programs are built with slow_sync_linux.h instead.
"""

import argparse
import json
import os
import random
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).parent
sys.path.insert(0, str(HERE))
import pair  # noqa: E402
import safe  # noqa: E402

BUILD = HERE.parent / "build"
PROGRAMS = {"unsynced": ("pair", "pair_load"), "torn": ("pair", "pair_load"), "power": ("safe", "pair", "venue", "venue_client")}


def watched(test):
    out = BUILD / f"watched-{test}"
    out.mkdir(parents=True, exist_ok=True)
    for name in PROGRAMS[test]:
        if name in ("pair", "safe"):
            flags = ["-std=c++20", "-O2", "-pthread", "-march=native", "-w", "-include", HERE / "slow_sync_linux.h"]
            subprocess.run([os.environ.get("CXX", "c++"), *flags, HERE.parent / f"src/{name}.cpp", "-o", out / name], check=True)
        else:
            shutil.copy(BUILD / name, out)
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=" ".join(PROGRAMS))
    parser.add_argument("--seed", type=int, default=1)
    options = parser.parse_args()
    assert sys.platform == "linux" and not set(options.tests) - set(PROGRAMS), f"on Linux, the tests are {' '.join(PROGRAMS)}"
    failed = False
    for name in options.tests or PROGRAMS:
        build = watched(name)
        rig = safe.Rig(build, "disk", more=()) if name == "power" else pair.Rig(options=[], build=build)
        try:
            said = (safe if name == "power" else pair).TESTS[name](rig, random.Random(options.seed))
            print(json.dumps({"test": name, "passed": True, **said}), flush=True)
            rig.close(False)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
            rig.close(True)
    return failed


if __name__ == "__main__":
    sys.exit(main())
