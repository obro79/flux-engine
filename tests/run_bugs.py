"""Runs whole lists of planted bugs, and goes on where it was if it was stopped.

    python3 tests/run_bugs.py                      every list
    python3 tests/run_bugs.py pair judge --jobs 2  only these lists
    python3 tests/run_bugs.py judge --redo word    the bugs with this word in the name once more

What found each bug goes into tests/NAME_bugs.txt after each bug. Whatever is in that file already
is not done again, so delete the file for a run from the start. A bug that is noticed only because
something took too long is not noticed: a busy machine does that too. The files say why each was noticed,
because a test can also fail for a reason that has nothing to do with the bug.

Bugs that need real programs, sockets and clocks come last, one at a time.
"""

import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import traceback
from pathlib import Path

sys.dont_write_bytecode = True
import day  # noqa: E402
import every_order_bugs  # noqa: E402
import judge_planted  # noqa: E402
import pair_bugs  # noqa: E402
import player_bugs  # noqa: E402
import safe_bugs  # noqa: E402
import sim_planted  # noqa: E402
import snapshot_bugs  # noqa: E402

HERE = Path(__file__).parent
RECORDS = Path(os.environ.get("RECORDS", HERE))  # Another folder, so that a long run does not change the checkout all the time.


def pair(bug):
    box = pair_bugs.plant(*bug[:4])
    try:
        return pair_bugs.for_real(box, bug[4]) if bug[4:] else pair_bugs.forgets(box) if bug in pair_bugs.FORGETS else pair_bugs.simulated(box)
    finally:
        shutil.rmtree(box)


def safe(bug):
    said = safe_bugs.check(bug)
    return said, said


def player(bug):
    said = player_bugs.check(bug)
    return said, said


def snapshot(bug):
    return (said := snapshot_bugs.check(bug)[1]), said


def simulator(plant):
    with tempfile.TemporaryDirectory(prefix="sim-planted-") as work:
        said = sim_planted.attempt(plant, work, 600)
    return said and said.startswith("caught"), said


def a_day(bug):
    """As day.bugs() does it, for one bug."""
    with tempfile.TemporaryDirectory(prefix="day-bug-") as name:
        folder = Path(name)
        program, by_hand = day.build(folder, bug), folder / "day_rules"
        day.compile(folder / "src", HERE / "day_rules.cpp", by_hand)
        try:
            code, _, err = day.run(by_hand)
            day.need(code == 0, "day_rules: " + err.split("/")[-1].strip())
            day.everything(program, folder / "src")
        except AssertionError as e:
            return True, str(e).splitlines()[0]
    return False, ""


def in_time(program, *words):
    """day.run, but a program that has no end does not hold up all the others."""
    done = subprocess.run([program, *map(str, words)], capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=600)
    return done.returncode, done.stdout, done.stderr


day.run = in_time
REAL = lambda bug: bug in pair_bugs.REAL or bug in safe_bugs.REAL and bug[4] not in ("shelf", "feed") or bug in snapshot_bugs.REAL or bug[1] == player_bugs.PROGRAM  # noqa: E731
LISTS = {  # name: the bugs, where the name of a bug is, how one is tried
    "sim": (list(sim_planted.read_plants()), 0, simulator),
    "judge": (judge_planted.PLANTS, 1, judge_planted.attempt),
    "day": (day.BUGS, 0, a_day),
    "snapshot": (snapshot_bugs.BUGS + snapshot_bugs.REAL, 0, snapshot),
    "pair": (pair_bugs.BUGS + pair_bugs.FORGETS + pair_bugs.REAL, 0, pair),
    "safe": (safe_bugs.BUGS + safe_bugs.FORGETS + safe_bugs.ONE + safe_bugs.REAL, 0, safe),
    "player": (player_bugs.BUGS, 0, player),
    "every_order": (pair_bugs.BUGS + pair_bugs.FORGETS, 0, every_order_bugs.check),
}
NOT = "NOT NOTICED."


def names(bugs, at):
    """Two bugs of one list may have the same name. Then the second is called so."""
    seen = {}
    for bug in bugs:
        seen[bug[at]] = seen.get(bug[at], 0) + 1
        yield bug[at] if seen[bug[at]] == 1 else f"{bug[at]} ({seen[bug[at]]})"


class Record:
    def __init__(self, name, bugs, at):
        self.name, self.order, self.path = name, list(names(bugs, at)), RECORDS / f"{name}_bugs.txt"
        self.said, self.lock = {}, threading.Lock()
        if self.path.exists():
            for one, said in re.findall(r"^(\S.*)\n((?:    .*\n?)+)", self.path.read_text(), re.M):
                self.said[one] = said.replace("\n    ", "\n").strip()

    def missed(self):
        return [n for n in self.order if self.said.get(n, "").startswith(NOT)]

    def add(self, one, said):
        with self.lock:
            self.said[one] = said
            done = [n for n in self.order if n in self.said]
            head = f"Written by tests/run_bugs.py {self.name}: {len(done)} of {len(self.order)} bugs tried, {len(done) - len(self.missed())} noticed, and by what.\n\n"
            if self.name == "every_order":  # That one search is not meant to find them all. See UNSEEN there.
                found = sum(self.said[n].startswith("case") for n in done)
                head = f"Written by tests/run_bugs.py every_order: {len(done)} of {len(self.order)} bugs tried. {found} found by every_order, {len(done) - found - len(self.missed())} not, as expected and with the reason, {len(self.missed())} not as expected.\n\n"
            body = "".join(f"{n}\n    " + self.said[n].replace("\n", "\n    ") + "\n" for n in done)
            new = self.path.with_suffix(".new")
            new.write_text(head + body)
            new.rename(self.path)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("lists", nargs="*", help=" ".join(LISTS))
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--redo", nargs="*", default=[], help="words in the names of bugs to try again")
    parser.add_argument("--without-real", action="store_true", help="leave out what needs real programs")
    a = parser.parse_args()
    assert not set(a.lists) - set(LISTS), f"the lists are {' '.join(LISTS)}"

    def one(record, name, bug, how):
        try:
            found, said = how(bug)
            said = str(said or "").strip()
        except subprocess.TimeoutExpired as e:
            found, said = False, f"{e}"
        except Exception:
            found, said = False, traceback.format_exc(limit=-3)
        clean = re.sub(r"\S*/flux-[a-z-]*bug-\w+/", "", said)  # Names of folders differ each time.
        clean = re.sub(r"/tmp/\S*", "...", re.sub(r"/tmp/\S*/flux-[a-z-]+\w+/", "", clean))  # The second is one that was cut off.
        record.add(name, ("" if found else NOT + " ") + (re.sub(r"\n\s*", "\n", clean)[:600] or "Every test passed."))
        print(f"{record.name}: {name}\n    {record.said[name]}", flush=True)

    todo = []
    for name in a.lists or LISTS:
        bugs, at, how = LISTS[name]
        record = Record(name, bugs, at)
        for own, bug in zip(record.order, bugs, strict=True):
            if own not in record.said or any(word in own for word in a.redo):
                todo.append((record, own, bug, how))
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        list(pool.map(lambda t: one(*t), [t for t in todo if not REAL(t[2])]))
    for t in todo if not a.without_real else ():
        if REAL(t[2]):
            one(*t)
    missed = 0
    for name in a.lists or LISTS:
        record = Record(name, *LISTS[name][:2])
        missed += len(record.missed()) + len(record.order) - len(record.said)
        print(f"{name}: {len(record.said)} of {len(record.order)} tried, not noticed: {record.missed() or 'none'}")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
