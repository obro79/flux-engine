"""Plants the bugs of pair_bugs.py that are in the rules, and says which of them every_order finds.

    python3 tests/every_order_bugs.py             every bug: 43 minutes on 4 cores
    python3 tests/every_order_bugs.py vote note   only bugs whose name has one of these words

UNSEEN says which it cannot find, and why. This fails if that list is wrong, either way.
"""

import re
import shutil
import subprocess
import sys

sys.dont_write_bytecode = True
from pair_bugs import BUGS, RULES, plant  # noqa: E402

# every_order found a hole in the rules themselves. Until src/ has this change, it is made
# in each copy here, or every bug would seem to be found.
HOLE = "if (blank_) lose_place(), write_note(w, me_);"
CLOSED = "lose_place();\n      if (blank_) write_note(w, me_);"
SLOWER = "It can only make things slower or stop them, and every_order does not look at that. "
UNSEEN = {
    "does not look at a newer note that is shown": SLOWER + "A voter says no more often, as if its vote was lost.",
    "a dropped record cannot come again": "From reading only: to do harm it needs two records of one client, one of the other, and three terms.",
    "synced mark written before the sync": "The mark is only for finding damage on a disk, and here no disk is damaged.",
    "all new disks get the same name": "It needs two blank disks and four notes. `every_order 2 4 1 0 2 0` finds it, in 16 minutes.",
    "does not notice that a new disk was replaced again": "It needs two blank disks. `every_order 2 3 1 0 2 0` does not find it, and more notes did not fit in 14 GB.",
    "does not store that the disk was refilled": SLOWER + "The copy does not vote or lead for longer than it has to.",
    "helps to replace a leader it can hear": SLOWER + "And no poll is sent here: a copy may stand for election at any moment.",
    "what a silent copy confirmed before still counts": "It needs a disk that loses what it said it had synced. Here only a blank disk does.",
    "takes any answer for a sign that a batch was lost": SLOWER + "Here a leader may take a batch for lost at any moment.",
    "never notices that a batch was lost": SLOWER + "Here a leader may take a batch for lost at any moment.",
    "waits for a batch from an earlier lead": SLOWER + "Here a leader may take a batch for lost at any moment.",
}


def run(box):
    """[(case, what was wrong or None, states)], or one line if the program did not get to its end."""
    try:
        ran = subprocess.run([box / "build/every_order"], capture_output=True, text=True, timeout=900)
    except subprocess.TimeoutExpired:
        return [("all", "not done after 15 minutes", 0)]
    if ran.returncode not in (0, 1):
        return [("all", "the program crashed", 0)]
    cases = re.findall(r"^(\d)\. [^:]*: (.*)\n  limits.*\n  (\d+) states", ran.stdout, re.M)
    return [(case, None if "nothing wrong" in said else said, int(states)) for case, said, states in sorted(cases)]


def main():
    wrong = 0
    bugs = [b for b in BUGS if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    for name, file, right, bad in bugs:
        box = plant(name, file, right, bad or ";" if right.endswith(";") else bad)  # A loop needs a body.
        rules = box / "src" / RULES
        rules.write_text(rules.read_text().replace(HOLE, CLOSED))
        flags = "FLAGS=-std=c++20 -O2 -pthread -march=native"  # Without -Werror: a bug often leaves something unused.
        subprocess.run(["make", "-s", flags, "build/every_order"], cwd=box, check=True, capture_output=True)
        cases = run(box)
        shutil.rmtree(box)
        found = [(states, case, said) for case, said, states in cases if said]
        print(name)
        for states, case, said in sorted(found):
            print(f"    case {case}, {states:,} states: {said}")
        if not found:
            print(f"    not found in {sum(c[2] for c in cases):,} states. {UNSEEN.get(name, 'WHY?')}")
        sys.stdout.flush()
        wrong += bool(found) == (name in UNSEEN)
    return wrong


if __name__ == "__main__":
    sys.exit(main() != 0)
