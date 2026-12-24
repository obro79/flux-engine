"""Attacks on the real pair programs that FAIL today.

    python3 tests/pair_attack.py [rejoin unsynced torn big silent_witness] [--keep]
    python3 tests/pair_attack.py real --real DIR   copy a real recorder's log (needs one)
"""

import argparse
import json
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import reference
from pair import BUILD, KILL, Rig


def released(rig, i):
    return [(r[0], r[-1]) for r in reference.records(rig.dir / str(i), "R")]


def rejoin(rig):
    """Replace the follower's disk quickly, then lose the leader's program. Its disk is fine."""
    rig.begin("--rate", 5000, "--count", 20000, "--give-up-s", 4)
    time.sleep(1.5)
    a = rig.leader()
    b = 1 - a
    rig.signal(b, KILL)
    shutil.rmtree(rig.dir / str(b))
    rig.start(b, rejoin=True)
    time.sleep(0.05)
    rig.signal(a, KILL)
    before = released(rig, a)
    time.sleep(1)
    blank_led = rig.leader() == b
    rig.start(a)
    time.sleep(1)
    rig.load.wait()
    if blank_led:  # A new client is served as if nothing had ever happened.
        rig.begin("--client", 4, "--rate", 1000, "--count", 100, "--size", 50, "--give-up-s", 5)
        rig.load.wait()
    time.sleep(0.5)
    now = released(rig, b)
    rig.signal(a, KILL)
    rig.start(a)
    time.sleep(0.3)
    kept = re.findall(r"with (\d+) records", (rig.dir / f"stderr{a}").read_text())[-1]
    assert not blank_led, (
        f"the blank copy took over. {len(before)} records had been released. Now the new leader has {len(now)}, "
        f"number 1 is {'the same' if now[:1] == before[:1] else 'a DIFFERENT record'}, and the old leader's good copy was cut to {kept}"
    )


def power_cut(rig, i, gap=False):
    """Kill the program and take away what its disk was never told to keep.
    With `gap` the drive had written a later part of that but not an earlier one."""
    if rig.up[i].poll() is None:
        rig.signal(i, KILL)
    journal = rig.dir / str(i) / "journal"
    synced = int((rig.dir / str(i) / "journal.synced").read_text())
    data = bytearray(journal.read_bytes())
    if gap:
        assert len(data) - synced > 3000, "nothing was waiting for the disk"
        data[synced : synced + 1500] = bytes(1500)
    else:
        del data[synced:]
    journal.write_bytes(data)


def unsynced(rig):
    """The witness is killed while the disk is storing the note "only A may lead". It restarts,
    reads the note from the system's memory and confirms it. Then the room loses power."""
    rig.begin("--rate", 5000, "--count", 50000, "--give-up-s", 5)
    time.sleep(1)
    a, w = rig.leader(), 2
    b = 1 - a
    hang = rig.dir / "2" / "journal.hang"
    hang.touch()
    size = (rig.dir / "2" / "journal").stat().st_size
    rig.signal(b, KILL)
    rig.wait("the note to be written", lambda: (rig.dir / "2" / "journal").stat().st_size > size)
    rig.signal(w, KILL)
    hang.unlink()
    rig.start(w)
    time.sleep(1.5)
    on_disk, in_file = int((rig.dir / "2" / "journal.synced").read_text()), (rig.dir / "2" / "journal").stat().st_size
    before = released(rig, a)
    power_cut(rig, w)
    power_cut(rig, a)
    rig.start(w)
    rig.start(b)
    time.sleep(2)
    b_leads = rig.leader() == b
    rig.start(a)
    time.sleep(1)
    rig.load.wait()
    now = released(rig, b)
    assert not b_leads, (
        f"the witness let A lead alone with {in_file - on_disk} bytes of its journal not on disk. {len(before)} records had been "
        f"released. After the power cut the other copy leads with {len(now)}. The client says: {rig.load.stderr.read().strip()}"
    )


def torn(rig):
    """Both machines lose power while storing. Each drive kept a later part of the last write, not an earlier one."""
    rig.begin("--rate", 20000, "--count", 200000, "--give-up-s", 5)
    time.sleep(1)
    for i in range(2):
        (rig.dir / str(i) / "journal.hang").touch()
    time.sleep(0.1)
    for i in range(3):
        rig.signal(i, KILL)
    for i in range(2):
        (rig.dir / str(i) / "journal.hang").unlink()
        power_cut(rig, i, gap=True)
    for i in range(3):
        rig.start(i)
    time.sleep(1)
    dead = [i for i in range(2) if rig.up[i].poll() is not None]
    assert not dead, f"copies {dead} refuse to start, though nothing they promised is missing: {(rig.dir / 'stderr0').read_text().splitlines()[-1]}"


def big(rig):
    """One record as big as the real Coinbase snapshots (4.2 MB). A recorder allows 64 MB."""
    rig.begin("--rate", 100, "--count", 5, "--size", 4_200_000, "--give-up-s", 5)
    rig.load.wait()
    said = rig.log()
    assert rig.load.returncode == 0, f"it was never accepted, everything behind it waits forever, and the pair printed nothing about it: {said!r}"


def silent_witness(rig):
    """Without a witness nobody can take over. Does anything say so?"""
    rig.signal(2, KILL)
    time.sleep(3)
    said = rig.log()
    a = rig.leader()
    rig.signal(a, KILL)
    time.sleep(3)
    assert "witness" in said or rig.leader() != a, "the witness was dead for 3 s, no program said so, and then the leader's death stopped the service"


def real(rig, log):
    """The stated use: copy a real recorder's log."""
    rig.begin("--from", log, "--count", 1000, "--give-up-s", 5)
    rig.load.wait()
    assert rig.load.returncode == 0, f"{rig.load.stderr.read().strip()}, only {len(released(rig, rig.leader()))} of 1000 records copied, and the pair itself said: {rig.log()}"


TESTS = {"rejoin": rejoin, "unsynced": unsynced, "torn": torn, "big": big, "silent_witness": silent_witness}


def watched_build():
    """pair.cpp again, with slow_sync.h watching its disk syncs."""
    root, out = Path(__file__).parent.parent, BUILD / "watched"
    out.mkdir(exist_ok=True)
    subprocess.run(["c++", "-std=c++20", "-O2", "-pthread", "-march=native", "-include", root / "tests/slow_sync.h", root / "src/pair.cpp", "-o", out / "pair"], check=True)
    shutil.copy(BUILD / "pair_load", out)
    return out


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*")
    parser.add_argument("--real", type=Path, help="directory of a real recorder's log A")
    parser.add_argument("--keep", action="store_true")
    options = parser.parse_args()
    if options.real:
        TESTS["real"] = lambda rig: real(rig, options.real)
    failed, build = False, watched_build()
    for name in options.tests or TESTS:
        rig = Rig(proxies=False, build=build)
        try:
            TESTS[name](rig)
            print(json.dumps({"test": name, "passed": True}))
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}))
            if options.keep: print(rig.log())
        rig.close(options.keep)
    sys.exit(failed)
