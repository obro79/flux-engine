"""Kills the leader again and again, unattended, and says how much a zero is worth.

    python3 day/many_kills.py --runs 20              1,000 plain and 1,000 double kills, in 40 days of 50
    python3 day/many_kills.py --runs 1 --kills 5     a small try

Two kinds, half of the days each:
  plain    the leader is killed
  double   the follower is frozen first, and 20 to 100 ms later the leader is killed

The second kind is there because the first is too kind. What a killed program had handed to the
system still arrives. An exchange that answers before the other copy has the order can pass
every plain kill. Only when the other copy stands still does such an answer turn out to be a lie.

No loss in n kills does not mean that there is none in the next. The limit says how often a kill
could still lose something, with 95% confidence, if all kills are alike and independent. It
always stands beside the zero. Only days that end in KEPT or STOPPED count: in both, all that
was said is true. A day that ends in BROKEN is kept, with everything needed to look at it.
"""

import argparse
import json
import random
import statistics
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run as runs  # noqa: E402
import scenario  # noqa: E402
import tape as tapes  # noqa: E402

MS, SECOND = runs.MS, runs.SECOND
APART = 3  # Seconds from one kill to the next: time to take over, come back and hold the same log again.
KINDS = ("plain", "double")


def plan(kind, kills, seed, silence=None, allow=2 * SECOND):
    """A made-up day with this many kills. Two days with the same numbers are the same."""
    rnd, groups = random.Random(f"{kind} {seed}"), []
    for i in range(kills):
        at = int(tapes.FIRST / MS + (5 + i * APART + rnd.random()) * 1000) * MS
        back = (300 + int(rnd.random() * 500)) * MS
        if kind == "plain":
            groups.append([scenario.Fault("kill", scenario.LEADER, at, lasts=back)])
        else:
            wait = (20 + int(rnd.random() * 80)) * MS
            groups.append(scenario.double(at, wait=wait, frozen=wait + 200 * MS, back=back))
    faults = scenario.in_order(groups)
    return scenario.Scenario(seed=seed, seconds=max(12, 8 + kills * APART), silence=silence, allow=allow, faults=faults)


def limit(n):
    """With no loss in n kills: how often could one lose something, at most? (95% confidence)"""
    return 1 - 0.05 ** (1 / n) if n else 1


def share(part):
    return f"{part:.2%}" if part < 0.01 else f"{part:.1%}"


def kills_in(result):
    """The kills that surely happened, while orders were due."""
    faults = result.get("faults", [])
    return [n for n in faults if n["what"] == "kill" and n["proof"] and n["orders_due"]]


class Tally:
    def __init__(self, kind):
        self.kind, self.kills, self.again, self.words = kind, 0, [], {}

    def add(self, result):
        word = result["word"]
        self.words[word] = self.words.get(word, 0) + 1
        if word in (runs.KEPT, runs.STOPPED):
            mine = kills_in(result)
            self.kills += len(mine)
            self.again += [n["answers_again_ms"] for n in mine if "answers_again_ms" in n]

    def text(self):
        days = ", ".join(f"{n} {word}" for word, n in self.words.items()) or "no day"
        if self.words.get(runs.BROKEN):
            return f"{self.kind:<7} BROKEN. {days}. {self.kills} other kills lost nothing"
        out = f"{self.kind:<7} {self.kills} kills, 0 broke a promise. "
        out += f"That still allows up to {share(limit(self.kills))} for each kill (95% limit). Days: {days}"
        if self.again:
            out += f"\n        next answer after {statistics.median(self.again):.0f} ms in the middle, {max(self.again):.0f} ms at most"
        return out


def main():
    parser = argparse.ArgumentParser(description="Many days with many kills each.")
    parser.add_argument("--runs", type=int, default=1, help="days of each kind")
    parser.add_argument("--kills", type=int, default=50, help="in each day")
    parser.add_argument("--kind", choices=KINDS, help="only this one")
    parser.add_argument("--seed", type=int, default=1, help="of the first day. The next ones count up")
    parser.add_argument("--build", type=Path, default=HERE.parent / "build")
    parser.add_argument("--write", type=Path, help="add one JSON line for each day to this file")
    options = parser.parse_args()
    if options.runs < 1 or not 1 <= options.kills <= 500:
        parser.error("at least one day, and 1 to 500 kills in it")
    runs.stop_on_signals()
    kinds = [options.kind] if options.kind else KINDS
    tallies, code = {kind: Tally(kind) for kind in kinds}, 0
    try:
        for i in range(options.runs):
            for kind in kinds:  # In turns, so that both see the same good and bad hours of this computer.
                code |= one(kind, options, options.seed + i, tallies[kind])
    except runs.Refused as why:
        print(f"stopped: {why}", file=sys.stderr)
        code = 4
    except runs.Stopped:
        print("stopped, and everything is cleaned up", file=sys.stderr)
        code = 130
    for tally in tallies.values():
        print(tally.text())
    print("Both copies ran on this one computer.")
    return code


def one(kind, options, seed, tally):
    began, lines = time.monotonic(), []
    folder = Path(tempfile.mkdtemp(prefix="flux-kills-")) / "day"
    said = {"word": "did not start"}
    try:
        said = runs.once(plan(kind, options.kills, seed), options.build, folder, lines.append)
    finally:
        broken = said["word"] == runs.BROKEN
        if not broken:
            runs.shutil.rmtree(folder.parent, ignore_errors=True)
    tally.add(said)
    print(f"{kind}, seed {seed}: {said['word']}, {len(kills_in(said))} kills, {time.monotonic() - began:.0f} s", flush=True)
    if said["word"] != runs.KEPT:
        print("  " + "\n  ".join(said["why"][:3]), flush=True)
    if broken:
        (folder / "said.txt").write_text("\n".join(lines))
        print(f"  kept {folder}", flush=True)
    if options.write:
        row = {k: said.get(k) for k in ("word", "why", "scenario", "faults", "late", "lost", "answered")}
        with open(options.write, "a") as f:
            f.write(json.dumps({"kind": kind, "seed": seed} | row) + "\n")
    return broken


if __name__ == "__main__":
    sys.exit(main())
