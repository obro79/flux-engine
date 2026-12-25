"""Plants the bugs of pair_bugs.py that are in the rules, and says which of them every_order finds.

    python3 tests/every_order_bugs.py             every bug: about an hour on 4 cores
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
UNSEEN = {}


def run(box):
    """[(case, what was wrong or None, states)], or one line if the program did not get to its end."""
    try:
        ran = subprocess.run([box / "build/every_order"], capture_output=True, text=True, timeout=1200)
    except subprocess.TimeoutExpired:
        return [("all", "not done after 20 minutes", 0)]
    if ran.returncode not in (0, 1):
        return [("all", "the program crashed", 0)]
    cases = re.findall(r"^(\d)\. [^:]*: (.*)\n  limits.*\n  (\d+) states", ran.stdout, re.M)
    return [(case, None if "nothing wrong" in said else said, int(states)) for case, said, states in sorted(cases)]


def main():
    wrong = 0
    bugs = [b for b in BUGS if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    for name, file, right, bad in bugs:
        box = plant(name, file, right, bad)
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
