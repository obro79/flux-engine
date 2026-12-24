"""Two things that hold on 252a014, but that no other test would notice if they broke.

    python3 tests/attack_safe_real_gaps.py

store_change  A pair that ran with --store memory runs with --store disk from now on, and
              trades. Power is lost on both machines. The journals were synced, so all is there.
              Breaks if safe.cpp leaves the file not-synced behind.
written       With --store memory a machine may say "I have it" only once the bytes have left
              the program. The programs here are built with a write() that waits 3 ms first, or
              the moment is too short to hit. All three are killed at once, and the machine that
              followed starts first. Breaks if Journal::flush() returns before write_out().
"""

import os
import random
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from attack_safe_real_rig import BUILD, KILL, TERM, Rig

HERE = Path(__file__).parent


def store_change(_):
    rig = Rig("memory")
    try:
        rig.begin()
        for who in range(1, 4):
            rig.crowd.add(who, 1000 + who, rate=500)
        rig.crowd.run(0.3)
        rig.store = "disk"
        for number, how in ((TERM, "changed"), (KILL, "restarted")):
            known = set(rig.crowd.sessions)
            for p in rig.up.values():
                p.send_signal(number)
            for i, p in rig.up.items():
                p.wait()
                if how == "restarted" and i < 2:
                    rig.reboot(i)
            for i in range(3):
                rig.start(i)
            rig.wait(f"trades, {how}", lambda k=known: set(rig.crowd.sessions) - k)
            rig.wait("both to agree", rig.whole)
            rig.crowd.run(0.3)
        rig.compare()
    finally:
        rig.close()


def written(build):
    shutil.copytree(HERE.parent / "src", build / "src")
    files, line = build / "src/pair_files.hpp", "ssize_t n = write(fd_, waiting_"
    text = files.read_text()
    assert text.count(line) == 1, "the line to change is gone"
    files.write_text(text.replace(line, "usleep(3000);\n      " + line))
    for name in ("safe", "pair"):
        command = ["c++", "-std=c++20", "-O2", "-pthread", "-march=native", build / f"src/{name}.cpp"]
        subprocess.run([*command, "-o", build / name], check=True)
    shutil.copy(BUILD / "venue", build)
    rig, rnd = Rig("memory", build=build), random.Random(3)
    try:
        rig.begin()
        for who in range(1, 4):
            rig.crowd.add(who, 1000 + who)
        for _ in range(12):
            rig.wait("both to agree", rig.whole)
            rig.crowd.run(rnd.uniform(0.05, 0.2))
            old, known = rig.leader(), set(rig.crowd.sessions)
            for p in rig.up.values():
                os.kill(p.pid, KILL)
            for p in rig.up.values():
                p.wait()
            rig.start(1 - old)
            rig.start(2)
            rig.crowd.run(0.6)
            rig.start(old)
            rig.wait("news", lambda k=known: set(rig.crowd.sessions) - k or any(t.over for t in rig.crowd.traders))
            assert not any(t.over for t in rig.crowd.traders), "a trader was told something that is gone"
        rig.compare()
    finally:
        rig.close()


if __name__ == "__main__":
    failed = 0
    for test in (store_change, written):
        build = Path(tempfile.mkdtemp(prefix="flux-attack-safe-real-build-"))
        try:
            test(build)
            print(test.__name__, "passed", flush=True)
        except AssertionError as error:
            failed += 1
            print(test.__name__, "FAILED:", str(error)[:500], flush=True)
        finally:
            shutil.rmtree(build)
    sys.exit(failed > 0)
