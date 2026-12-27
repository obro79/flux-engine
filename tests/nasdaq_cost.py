"""What do Nasdaq's formats cost? One tape, played in our own format and through nasdaq_gate, in turns.

    python3 tests/nasdaq_cost.py                           three turns of each, about eight minutes
    python3 tests/nasdaq_cost.py --what chain most         only these two, one and a half minutes
    python3 tests/nasdaq_cost.py --against other/build     and the gateway of another build, in turns with this one

Best on a computer that does nothing else. Two copies in memory and the witness in both, and nobody follows the prices.
Only numbers of the same computer and the same hour can be compared, so each row ends with a ratio to our own format.

    many      How long from when an order was due until its answer? A made-up day of 300 stocks, 5,000 orders a second
    one       The same, on a made-up day with one stock, 1,800 a second. There an account often has to wait for the
              answer of the other one, because OUCH has a connection for each account and nobody promises an order
              between two
    chain     Orders a second, if all of the first day are due at once. The accounts wait for each other as before, so
              thousands of answers have to come one after the other. It is the time of an answer again, not what fits
    most      The same, but nobody waits. So this is how many the gateway and the exchange can do. The trades are other
              ones than on the tape, which is why no judge is asked
"""

import argparse
import json
import os
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

TOP = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(TOP / "day"), str(TOP / "tests")]
import nasdaq_run  # noqa: E402
import notes  # noqa: E402
import run as runs  # noqa: E402
import scenario  # noqa: E402
import tape as tapes  # noqa: E402

BUILD = TOP / "build"
KINDS = {"flux": runs.Run, "nasdaq": nasdaq_run.Run}
WHAT = {"many": 780, "one": 1, "chain": 0, "most": 0}  # How much faster than the tape's own time. 0: at once.
UNITS = {"half_us": "half in {:,.0f} us", "99_us": "99% in {:,.0f} us", "orders_a_second": "{:,.0f} orders a second"}


def play(folder, speak, tape, speed, wait=True, build=BUILD):
    """What the player said, and orders a second from the first that was due to the last answer."""
    folder.mkdir()
    kind, guard = KINDS[speak], runs.Guard(None)
    machines = kind.MACHINES(build, folder, scenario.parse("tape made-up, seed 1\nsetup two copies, memory\n"), guard, tape.lines)
    try:
        player = BUILD / kind.PLAYER
        if speak == "nasdaq":
            subprocess.run([str(x) for x in (player, "--tape", tape.path, "--setup", folder / "setup")], check=True)
        machines.begin()
        ports = machines.soup if speak == "nasdaq" else machines.ports
        command = [player, "--tape", tape.path, "--notes", folder / "notes", "--speed", speed, "--port", ",".join(map(str, ports))]
        command += [] if wait or speak == "flux" else ["--wait", "no"]
        said = json.loads(subprocess.run([str(x) for x in command], check=True, capture_output=True, text=True).stdout)
        assert said["finished"], said
        heard = kind.ANSWERS(folder / "notes" / kind.HEARD)
        heard.read()
        said["a_second"] = (tape.lines - tape.standing) / ((heard.when[-1] - said["start"]) / 1e9)
        return said
    finally:
        machines.close()
        guard.close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--turns", type=int, default=3)
    parser.add_argument("--what", nargs="+", choices=WHAT, default=list(WHAT))
    parser.add_argument("--against", type=Path, help="the folder of another build")
    o = parser.parse_args()
    ways = {"flux": ("flux", BUILD), "nasdaq": ("nasdaq", BUILD)}
    if o.against:
        ways["nasdaq, the other build"] = ("nasdaq", o.against.resolve())
    with tempfile.TemporaryDirectory(prefix="flux-cost-") as d:
        d = Path(d)
        many = tapes.many_stocks(d / "many", BUILD, 7, 300) if set(o.what) != {"one"} else None
        one = tapes.made_up(d / "one", 7, 30) if "one" in o.what else None
        for what in o.what:
            speed, got = WHAT[what], {way: [] for way in ways}
            for turn in range(o.turns):
                for way in list(ways)[:: 1 if turn % 2 else -1]:
                    load = os.getloadavg()[0]
                    with tempfile.TemporaryDirectory(dir=d) as folder:
                        said = play(Path(folder) / "run", ways[way][0], one if what == "one" else many, speed, what != "most", ways[way][1])
                    a = said["answer"]
                    row = {"half_us": a["p50"] / 1e3, "99_us": a["p99"] / 1e3} if speed else {"orders_a_second": round(said["a_second"])}
                    got[way].append(row)
                    more = {k: said[k] for k in ("waited", "queries", "opened") if k in said}
                    print(json.dumps({"what": what, "way": way, "turn": turn + 1, **row, "stood_still_ms": said["stood_still_ms"], **more, "load": round(load, 1)}), flush=True)
            middle = {way: {k: statistics.median(r[k] for r in rows) for k in rows[0]} for way, rows in got.items()}
            for way, row in middle.items():
                times = ", ".join(f"{(middle['flux'][k] / v if k == 'orders_a_second' else v / middle['flux'][k]):.2f}" for k, v in row.items())
                print(f"  {what}, {way}: " + ", ".join(UNITS[k].format(v) for k, v in row.items()) + f". Times our own format: {times}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
