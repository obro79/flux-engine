"""What do Nasdaq's formats cost? One tape, played in our own format and through nasdaq_gate, in turns.

    python3 tests/nasdaq_cost.py                three turns each, about seven minutes. Best on a computer that does nothing else

Two copies in memory and the witness in both, and nobody follows the prices. Three questions:

    many stocks   How long from when an order was due until its answer? A made-up day of 300 stocks, 1,700 orders a second
    one stock     The same, on a made-up day with one stock. There an account often has to wait for the answer of the
                  other one, because OUCH has a connection for each account and nobody promises an order between two
    full speed    Orders a second, if all of the first day are due at once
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


def play(folder, speak, tape, speed):
    """What the player said, and orders a second from the first that was due to the last answer."""
    folder.mkdir()
    kind, guard = KINDS[speak], runs.Guard(None)
    machines = kind.MACHINES(BUILD, folder, scenario.parse("tape made-up, seed 1\nsetup two copies, memory\n"), guard, tape.lines)
    try:
        player = BUILD / kind.PLAYER
        if speak == "nasdaq":
            subprocess.run([str(x) for x in (player, "--tape", tape.path, "--setup", folder / "setup")], check=True)
        machines.begin()
        ports = machines.soup if speak == "nasdaq" else machines.ports
        command = [player, "--tape", tape.path, "--notes", folder / "notes", "--speed", speed, "--port", ",".join(map(str, ports))]
        said = json.loads(subprocess.run([str(x) for x in command], check=True, capture_output=True, text=True).stdout)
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
    o = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="flux-cost-") as d:
        d = Path(d)
        many, one = tapes.many_stocks(d / "many", BUILD, 7, 300), tapes.made_up(d / "one", 7, 30)
        for what, tape, speed in (("many stocks", many, 260), ("one stock", one, 1), ("full speed", many, 0)):
            got = {speak: [] for speak in KINDS}
            for turn in range(o.turns):
                for speak in list(KINDS)[:: 1 if turn % 2 else -1]:
                    load = os.getloadavg()[0]
                    with tempfile.TemporaryDirectory(dir=d) as folder:
                        said = play(Path(folder) / "run", speak, tape, speed)
                    a = said["answer"]
                    row = {"half_us": a["p50"] / 1e3, "99_us": a["p99"] / 1e3} if speed else {"orders_a_second": round(said["a_second"])}
                    got[speak].append(row)
                    more = {k: said[k] for k in ("waited", "queries", "opened") if k in said}
                    print(json.dumps({"what": what, "speak": speak, "turn": turn + 1, **row, "stood_still_ms": said["stood_still_ms"], **more, "load": round(load, 1)}), flush=True)
            for speak, rows in got.items():
                print(f"  {what}, {speak}: " + ", ".join(f"{k} {statistics.median(r[k] for r in rows):,.0f}" for k in rows[0]), flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
