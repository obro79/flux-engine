"""Plays many made-up days of many stocks in Nasdaq's published formats, each with faults by chance.

    python3 day/many_days.py --days 20              seeds 1 to 20, each 40 seconds with 12 faults
    python3 day/many_days.py --days 1 --seed 17     day 17 again: the same orders and the same faults

Machines are killed and frozen, the leader dies while the other one stands still, the gateway of the leader is killed
alone, and prices are lost on one line or both. Both judges have to say KEPT: the one with the logs of both machines, and
the one from outside that has only what the accounts and the public got.

A day that is not KEPT is NOT KNOWN if the player itself came late, because this computer was busy. Such a day counts for
nothing here, but its two judges must say KEPT all the same. Everything else is kept, with all that is needed to look at it.
"""

import argparse
import collections
import json
import random
import shutil
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import run as runs  # noqa: E402
import scenario  # noqa: E402
import tape as tapes  # noqa: E402

DAY = 6.5 * 3600  # Seconds from 9:30 to 16:00.


def plan(seed, seconds, faults, kinds):
    rnd = random.Random(f"day {seed}")
    minutes = [(int(b[:2]) - int(a[:2])) * 60 + int(b[3:]) - int(a[3:]) for a, b in tapes.BUSY]
    chance = ""
    for i, (first, last) in enumerate(tapes.BUSY):
        n = max(1, round(faults * minutes[i] / sum(minutes)))
        chance += f"random {n} faults, seed {10 * seed + i}, between {first} and {last}, only {kinds}\n"
    return f"""tape made-up, seed {seed}, {rnd.randrange(30, 300)} stocks
setup two copies, memory
speed {DAY / seconds:.0f}
speak nasdaq
allow trading stops for 5 s
{chance}"""


def sorts(faults):
    """How many of each kind. A leader that is killed while its follower is frozen is a double fault."""
    out, before = collections.Counter(), None
    for f in faults:
        kind = "gateway" if f["to"].endswith("gateway") else f["what"]
        if kind == "kill" and " later" in f["line"] and before == "freeze":
            out["freeze"] -= 1
            kind = "double"
        out[kind] += 1
        before = kind
    return +out


def main():
    parser = argparse.ArgumentParser(description="Many made-up days in Nasdaq's published formats, with faults by chance.")
    parser.add_argument("--days", type=int, default=20)
    parser.add_argument("--seed", type=int, default=1, help="of the first day. The next ones count up")
    parser.add_argument("--seconds", type=int, default=40, help="that each day takes")
    parser.add_argument("--faults", type=int, default=12, help="in each day")
    parser.add_argument("--only", default="kill freeze lose double gateway", help="kinds of faults")
    parser.add_argument("--build", type=Path, default=HERE.parent / "build")
    o = parser.parse_args()
    runs.stop_on_signals()
    words, seen, orders, bad = collections.Counter(), collections.Counter(), 0, 0
    try:
        for seed in range(o.seed, o.seed + o.days):
            began, lines = time.monotonic(), []
            folder = Path(tempfile.mkdtemp(prefix="flux-days-"))
            result = {"word": "did not start", "why": []}
            try:
                result = runs.once(scenario.parse(plan(seed, o.seconds, o.faults, o.only)), o.build, folder / "day", lines.append)
            finally:
                judges = [result.get("judge", {}).get(side, {}).get("word") for side in ("inside", "outside")]
                late = result["word"] == runs.NOT_KNOWN and all("the player itself was" in w for w in result["why"])
                good = judges == [runs.KEPT] * 2 and (result["word"] == runs.KEPT or late)
                if good or result["word"] == "did not start":
                    shutil.rmtree(folder, ignore_errors=True)
            words["the player was late" if late else result["word"]] += 1
            here = sorts(result.get("faults", []))
            row = {"seed": seed, "word": result["word"], "judges": judges, "orders": result["judge"].get("lines", 0), "faults": dict(here)}
            print(json.dumps(row | {"seconds": round(time.monotonic() - began)}), flush=True)
            if not good:
                bad += 1
                (folder / "said.txt").write_text("\n".join(lines))
                print("  " + "\n  ".join([*result["why"][:3], f"kept {folder}"]), flush=True)
            elif not late:
                seen += here
                orders += row["orders"]
    except runs.Refused as why:
        print(f"stopped: {why}", file=sys.stderr)
        return 4
    except runs.Stopped:
        print("stopped, and everything is cleaned up", file=sys.stderr)
        return 130
    print("Days: " + ", ".join(f"{n} {word}" for word, n in words.items()))
    print(f"In those that were KEPT: {orders:,} orders, and " + ", ".join(f"{n} {kind}" for kind, n in sorted(seen.items())))
    return bad > 0


if __name__ == "__main__":
    sys.exit(main())
