"""Why does a takeover take a quarter of a second, and not less? A table that answers it.

    python3 day/timeout.py                              200, 100, 50, 20 and 10 ms
    python3 day/timeout.py --ms 200 50 --kills 3 --seconds 15    a small try

A copy that hears nothing from the leader for this long wants to lead. A shorter time makes a
shorter stop after a kill. But a leader that was only slow for a moment then looks dead, and is
replaced for no reason. So each time gets two days:

  with kills     how long until the next answer
  without any    how often the lead changed although nobody broke anything

The heartbeat is always a tenth of it. The numbers belong to this computer and to what else it
was doing, so run this on a quiet one.
"""

import argparse
import statistics
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import many_kills  # noqa: E402
import run as runs  # noqa: E402
import scenario  # noqa: E402

MS, SECOND = runs.MS, runs.SECOND


def changes(result):
    """How often the lead changed, less the times that a kill or a freeze explains. None: not known."""
    if "judge" not in result or result["word"] == runs.BROKEN:
        return None
    caused = sum(1 for n in result["faults"] if n["what"] == "kill" and "answers_again_ms" in n)
    return max(0, result["judge"]["sessions"] - 1 - caused)


def main():
    parser = argparse.ArgumentParser(description="The stop after a kill, and takeovers for no reason, for each timeout.")
    parser.add_argument("--ms", type=int, nargs="+", default=[200, 100, 50, 20, 10])
    parser.add_argument("--kills", type=int, default=20)
    parser.add_argument("--seconds", type=int, default=180, help="how long the day without faults is")
    parser.add_argument("--speed", type=float, default=1, help="of the day without faults. More is more load")
    parser.add_argument("--build", type=Path, default=HERE.parent / "build")
    options = parser.parse_args()
    if min(options.ms) < 10:
        parser.error("a heartbeat is a whole number of milliseconds, so 10 is the least")
    runs.stop_on_signals()
    print("timeout   kills   next answer after           verdict     without faults   lead changed   verdict")
    print("               (middle, longest)                                        for no reason", flush=True)
    code = 0
    try:
        for ms in options.ms:
            code |= row(ms, options)
    except runs.Refused as why:
        print(f"stopped: {why}", file=sys.stderr)
        return 4
    except runs.Stopped:
        print("stopped, and everything is cleaned up", file=sys.stderr)
        return 130
    return code


def row(ms, options):
    quiet = lambda _: None  # noqa: E731
    kills = runs.once(many_kills.plan("plain", options.kills, 1, silence=ms * MS), options.build, say=quiet)
    day = scenario.Scenario(seed=2, seconds=options.seconds, silence=ms * MS, speed=options.speed, allow=2 * SECOND)
    calm = runs.once(day, options.build, say=quiet)
    again = [n["answers_again_ms"] for n in many_kills.kills_in(kills) if "answers_again_ms" in n]
    middle = f"{statistics.median(again):.0f} ms, {max(again):.0f} ms" if again else "-"
    lead = changes(calm)
    print(
        f"{ms:>4} ms {len(again):>7}   {middle:<26}  {kills['word']:<10} {options.seconds / options.speed:>10.0f} s "
        f"{'-' if lead is None else lead:>15}   {calm['word']}",
        flush=True,
    )
    for name, result in (("with kills", kills), ("without", calm)):
        if result["word"] != runs.KEPT:
            print(f"          {name}: {'. '.join(result['why'][:2])}", flush=True)
    return runs.BROKEN in (kills["word"], calm["word"])


if __name__ == "__main__":
    sys.exit(main())
