"""Stories for real programs in which something must not happen, and which say so when it does.

    python3 tests/closely.py               every story
    python3 tests/closely.py lied_pair     the ones you name

pair.py and safe.py have most of these too, but there a program that wrongly goes on is only waited for until
time is up, and that could also be a busy computer. Here the test sees what it does instead. `parts` is
new: safe.py forget counts the parts of the journal too, but there each snapshot from the other machine
begins one as well, so a journal that never begins one by itself could pass.
"""

import argparse
import json
import random
import shutil
import subprocess
import sys
import time
from pathlib import Path

import pair
import reference
import safe
import safe_rig
import venue
from pair import KILL


def stops(rig, i, went_on, what):
    """Machine i must end with an error. If it does `went_on` instead, that is seen at once."""
    rig.wait("it to stop, or to go on", lambda: rig.up[i].poll() is not None or went_on())
    assert rig.up[i].poll() == 1, what


def lies(rig, i, change):
    """The disk of machine i forgets all that comes in `change`, and that machine leads."""
    rig.signal(i, KILL)
    path = rig.dir / str(i) / "journal"
    kept = path.read_bytes()
    rig.start(i)
    rig.wait("the pair to form again", lambda: not rig.alone())
    change()
    for k in (i, 1 - i):
        rig.signal(k, KILL)
    path.write_bytes(kept)
    rig.start(i)
    rig.wait("it to lead", lambda: rig.leader() == i)


def refuses_to_follow(rig, i):
    before = list(reference.records(rig.dir / str(i), "R"))
    rig.start(i)
    stops(rig, i, lambda: not rig.alone(), "it follows a leader that has other records in the place of those it had released")
    assert any(w in rig.log(4000) for w in ("asked to replace a released record", "two leaders in one term")), rig.log()
    assert list(reference.records(rig.dir / str(i), "R")) == before, "its released log was changed"
    return {"it_had_released": len(before)}


def lied_pair(rig, rnd):
    """pair.py lied: one disk forgets, and its machine leads. The other one had released what is gone."""
    pair.load(rig, "--client", 3, "--rate", 5000, "--count", 100)
    b = 1 - rig.led()

    def more():
        pair.load(rig, "--client", 4, "--rate", 5000, "--count", 1000)
        rig.wait("both logs to catch up", lambda: all(rig.released(i) == 1100 for i in range(2)))

    lies(rig, b, more)
    pair.load(rig, "--client", 5, "--rate", 5000, "--count", 3000)
    return refuses_to_follow(rig, 1 - b)


def lied_safe(rig, rnd):
    """safe.py lied: the same with the exchange."""

    def trade(who, orders):
        s = safe.login(rig, who, who, patience=1)
        for n in range(1, orders + 1):
            s.sendall(venue.command(venue.LIMIT, n, who, price=1000 * who + n, stock=n, program=who))
            assert venue.hear(s).what == venue.ACCEPTED

    b = 1 - rig.led_agreed()
    trade(4, 10)
    rig.whole()
    lies(rig, b, lambda: (trade(5, 50), rig.whole()))
    trade(6, 100)
    return refuses_to_follow(rig, 1 - b)


def by_snapshot(rig, rnd):
    """safe.py rewritten: two of three disks forget, and the two go on so far that all the third machine can get
    is a snapshot, of other records than it had released."""

    def orders(who, n):
        client = [rig.build / "venue_client", "--role", "load", "--trader", who, "--seed", who, "--window", 200, "--count", n]
        subprocess.run([str(x) for x in [*client, *rig.client_ports()]], check=True, stdout=subprocess.DEVNULL, timeout=60)

    orders(10, 20_000)
    odd = rig.led_agreed()
    others = (1 - odd, 2)
    for i in others:  # One after the other, so that `odd` goes on leading.
        rig.signal(i, KILL)
        shutil.copytree(rig.dir / str(i), rig.dir / f"before{i}")
        rig.start(i)
        rig.rest(1)
        rig.whole()
    assert rig.led() == odd, "the lead went over, so this is another story"
    orders(11, 5_000)
    for i in range(3):
        rig.signal(i, KILL)
    for i in others:
        shutil.rmtree(rig.dir / str(i))
        (rig.dir / f"before{i}").rename(rig.dir / str(i))
        rig.start(i)
    rig.wait("the two to go on", lambda: rig.leader() == 1 - odd)
    orders(13, 300_000)
    oldest = lambda: min((int(f.stem[2:]) for f in (rig.dir / str(1 - odd)).glob("R-*.snapshot")), default=0)  # noqa: E731
    rig.wait("the leader to forget all that they had in common", lambda: oldest() > 40_000)
    time.sleep(0.5)  # Not rest(): our follower rightly says that some prices came in two versions.
    return refuses_to_follow(rig, odd)


def other_folder(rig, rnd):
    """safe.py swapped: somebody mixes up the two folders."""
    for i in range(3):
        rig.signal(i, KILL)
    a, b, c = (rig.dir / name for name in ("0", "1", "between"))
    a.rename(c), b.rename(a), c.rename(b)

    for i in range(2):
        begun = (rig.dir / f"stderr{i}").stat().st_size
        said = lambda i=i, begun=begun: (rig.dir / f"stderr{i}").read_text()[begun:]  # noqa: E731
        rig.start(i)
        stops(rig, i, lambda: "started with" in said(), "it starts with the journal of the other machine")  # noqa: B023
        assert f"journal of node {1 - i}" in said(), said()


def over_4_mb(rig, rnd):
    """pair.py big: a record of more than 4 MB is allowed, so nobody may hang up on it."""
    rig.begin("--client", 3, "--rate", 100, "--count", 3, "--size", 4_200_000)
    rig.wait("the records, or a refusal", lambda: not rig.busy() or "refused" in rig.log(9999))
    assert not rig.busy(), f"a record that is allowed was refused: {rig.log()}"
    assert rig.load.returncode == 0


def parts(rig, rnd):
    """Nobody dies. The journal goes on in a new file all the same, and the old ones go."""
    rig.trade(rnd)
    newest = lambda i: max((int(p.stem[2:]) for p in (rig.dir / str(i)).glob("R-*.snapshot")), default=0)  # noqa: E731
    rig.wait("200,000 records", lambda: min(newest(i) for i in range(2)) > 200_000, 60)
    rig.look()
    files = [[p for p in (rig.dir / str(i)).glob("journal*") if p.name.removeprefix("journal-").isdigit()] for i in range(2)]
    assert rig.snapshots_taken_over() == 0, "the story needs two machines that are never behind"
    # Each record takes more than 80 bytes there, and a file ends after 1 MB, or a bit more.
    assert all(files), "the journal goes on in one file"
    last = [int(pair.newest_journal(rig.dir / str(i)).name[8:]) for i in range(2)]
    assert min(last) > 5, f"the journals are only at part {last}"
    assert max(map(len, files)) < 20, f"old parts stay: {files}"
    return {"parts": last}


STORIES = {f.__name__: f for f in (lied_pair, lied_safe, by_snapshot, other_folder, over_4_mb, parts)}
MORE = {"parts": safe.MORE["forget"], "by_snapshot": safe.MORE["forget"]}  # Options for both machines.


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("stories", nargs="*", metavar="story", help=" ".join(STORIES))
    parser.add_argument("--build", type=Path, default=venue.BUILD)
    options = parser.parse_args()
    failed = False
    for name in options.stories or STORIES:
        rig = pair.Rig(build=options.build) if name in ("lied_pair", "over_4_mb") else safe_rig.Rig(options.build, more=MORE.get(name, ()))
        try:
            print(json.dumps({"test": name, "passed": True, **(STORIES[name](rig, random.Random(1)) or {})}), flush=True)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
        rig.close(False)
    return failed


if __name__ == "__main__":
    sys.exit(main())
