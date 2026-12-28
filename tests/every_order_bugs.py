"""Plants the bugs of pair_bugs.py that are in the rules, and says which of them every_order finds.

    python3 tests/every_order_bugs.py             every bug: about 90 minutes on 4 cores
    python3 tests/every_order_bugs.py vote note   only bugs whose name has one of these words

The bugs in how records are forgotten get only the cases in which they are, 7 to 12.
UNSEEN says which it cannot find, and why. This fails if that list is wrong, either way.
"""

import re
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
from pair_bugs import BUGS, FORGETS, plant  # noqa: E402

SLOWER = "It can only make things slower or stop them, and every_order does not look at that. "
DAMAGE = "It needs a snapshot that has gone bad, and here none does. "
FORGOT = "It needs a disk that loses what it said it had synced. Here only a blank disk does. "
UNSEEN = {
    "does not look at a newer note that is shown": SLOWER + "A voter says no more often, as if its vote was lost.",
    "a dropped record cannot come again": "From reading only: to do harm it needs two records of one client, one of the other, and three terms.",
    "synced mark written before the sync": "The mark is only for finding damage on a disk, and here no disk is damaged.",
    "all new disks get the same name": "It needs two blank disks and four notes. `every_order 2 4 1 0 2 0` finds it, in 16 minutes.",
    "does not notice that a new disk was replaced again": "It needs two blank disks. `every_order 2 3 1 0 2 0` does not find it, and more notes did not fit in 14 GB.",
    "does not store that the disk was refilled": SLOWER + "The copy does not vote or lead for longer than it has to.",
    "helps to replace a leader it can hear": SLOWER + "And no poll is sent here: a copy may stand for election at any moment.",
    "what a silent copy confirmed before still counts": FORGOT,
    "logs that differ under one term are taken for the same": FORGOT,
    "says only me though it hears nobody": SLOWER + "Alone it releases nothing before the witness agrees.",
    "does not listen again after a silence of both": SLOWER + "And here a clock may say anything.",
    "excuses a dead copy after each silence of the witness": SLOWER + "And here a clock may say anything.",
    "takes its own sleep for the silence of the others": SLOWER + "And here a clock may say anything.",
    "excuses each of its own sleeps": SLOWER + "And here a clock may say anything.",
    "its patience for the votes begins before its own is stored": SLOWER + "And here a clock may say anything.",
    "takes any answer for a sign that a batch was lost": SLOWER + "Here a leader may take a batch for lost at any moment.",
    "never notices that a batch was lost": SLOWER + "Here a leader may take a batch for lost at any moment.",
    "waits for a batch from an earlier lead": SLOWER + "Here a leader may take a batch for lost at any moment.",
    "never sends a snapshot": SLOWER + "The other copy stays behind for ever.",
    "old storage goes with the newest snapshot, not the one before": DAMAGE + "Only then is the one before it used.",
    "old storage goes before the disk has the note of the snapshot": DAMAGE + "After a power cut the disk still names the one before, and that one is good.",
    "takes a snapshot that is older than what it has": "The search has no end: the copy takes the same snapshot over and over.",
    "begins with a snapshot that has gone bad": DAMAGE,
    "a snapshot comes with the clients' numbers at the end of the log": SLOWER + "A client's next record is refused for ever.",
    "a blank disk counts as full once it has a snapshot": "It needs two records and a blank disk. `every_order 2 3 2 0 1 1 1` finds it, in 7 minutes. Without the bug that has no end in 20.",
    "still counts on a snapshot that has gone bad": DAMAGE,
    "holds more for a copy that is away than fits in the log": SLOWER + "The log is full until the other copy is back.",
    "holds on to a snapshot that was half sent": "It only keeps files for ever.",
    "sends a bad snapshot again and again": DAMAGE,
    "begins no new part of the storage while much is waiting": "It only keeps files for ever.",
    "a snapshot may replace what was released": FORGOT + "Otherwise no leader has a snapshot of anything else. `forget` tells the story.",
    "two leaders of one term look the same": FORGOT + "Only a forgotten vote makes two leaders in one term.",
    "does not say that other records are in the place of forgotten ones": FORGOT + "Otherwise no leader has other records in the place of released ones.",
    "begins with the older snapshot, and says it was the newest": DAMAGE + "The older one is as good as the newer, and the log still goes on from it.",
}


def run(box, only=(), limit=900):
    """[(case, what was wrong or None, states)], or one line if the program did not get to its end."""
    try:
        ran = subprocess.run([box / "build/every_order", *only], capture_output=True, text=True, timeout=limit)
    except subprocess.TimeoutExpired:
        return [("all", None, 0)]  # Which proves nothing.
    if ran.returncode not in (0, 1):
        return [("all", "the program crashed", 0)]
    cases = re.findall(r"^(\d+)\. [^:]*: (.*)\n  limits.*\n  (\d+) states", ran.stdout, re.M)
    return [(case, None if "nothing wrong" in said else said, int(states)) for case, said, states in sorted(cases)]


def check(bug):
    """(whether UNSEEN is right about it, what each case said)."""
    name, file, right, bad = bug
    box = plant(name, file, right, bad)
    flags = "FLAGS=-std=c++20 -O2 -pthread -march=native"  # Without -Werror: a bug often leaves something unused.
    subprocess.run(["make", "-s", flags, "build/every_order"], cwd=box, check=True, capture_output=True)
    cases = run(box) if bug in BUGS else []
    for case in range(7, 13) if not cases else ():
        # Some bugs give one case no end. Another case may still find them, and when it does that takes seconds.
        cases += run(box, [str(case)], 60 if any(not states for *_, states in cases) else 900)
        if any(said and states for _, said, states in cases):
            break
    shutil.rmtree(box)
    found = [(states, case, said) for case, said, states in cases if said]
    lines = [f"case {case}, {states:,} states: {said}" for states, case, said in sorted(found)]
    if not found:
        lines = [f"not found in {sum(c[2] for c in cases):,} states. {UNSEEN.get(name, 'WHY?')}"]
    return bool(found) != (name in UNSEEN), "\n    ".join(lines)


def main():
    wrong = 0
    for bug in BUGS + FORGETS:
        if not sys.argv[1:] or any(word in bug[0] for word in sys.argv[1:]):
            as_told, said = check(bug)
            print(f"{bug[0]}\n    {said}", flush=True)
            wrong += not as_told
    return wrong


if __name__ == "__main__":
    sys.exit(main() != 0)
