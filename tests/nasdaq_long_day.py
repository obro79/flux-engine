"""A longer day in Nasdaq's formats, with snapshots on the way and many faults. Not part of the checks.

    python3 tests/nasdaq_long_day.py [--seed 3] [--events 300000]
"""

import argparse
import random
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import nasdaq_day
from nasdaq_day import BUILD, HEAD, make_itch_day, runs


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seed", type=int, default=3)
    parser.add_argument("--events", type=int, default=300_000)
    parser.add_argument("--faults", type=int, default=12)
    a = parser.parse_args()
    rnd = random.Random(a.seed)
    with tempfile.TemporaryDirectory(prefix="flux-long-day-") as name:
        folder = Path(name)
        day, _ = make_itch_day.make(rnd.randrange(10**6), 20, a.events, rare=False)
        (folder / "itch").write_bytes(day.out)
        cut = [BUILD / "day", "cut", "--file", folder / "itch", "--out", folder / "day.tape", "--from", "09:30", "--minutes", 390, "--made-up", "yes"]
        subprocess.run([str(x) for x in cut], check=True, capture_output=True)
        text, t = f"tape file {folder / 'day.tape'}\nspeed 600\n{HEAD}\n", 9.75
        for _ in range(a.faults):
            t += rnd.uniform(0.25, 0.45)
            what = rnd.choice(["kill the leader, back after 1 s", "kill the follower, back after 500 ms", "kill the leader's gateway, back after 300 ms", "freeze the leader, for 400 ms", "lose 30% of prices on both lines, for 1 s", "kill the leader's gateway, back after 50 ms"])
            text += f"{int(t):02}:{int(t % 1 * 60):02}:00 {what}\n"
        print(text)
        began = time.monotonic()
        result, notes = nasdaq_day.play(folder, "run", text)
        judge = result["judge"]
        logs = [sorted(p.name for p in (notes / str(i)).glob("R-*")) for i in (0, 1)]
        states = [sorted(p.name for p in (notes / str(i) / "streams").glob("state-*")) for i in (0, 1)]
        print(f"{result['word']}, {result['why']}. By the logs {judge['inside']['word']}, from outside {judge['outside']['word']}. {judge['lines']} lines, {judge['trades']} trades, {time.monotonic() - began:.0f} s")
        print("logs and snapshots:", logs, "states:", states)
        print("\n".join(result["words"]) if isinstance(result["words"], list) else result["words"])


if __name__ == "__main__":
    main()
