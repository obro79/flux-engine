"""The test traders of the live page. They are not a strategy, they only keep the exchange busy.

    python3 live/traders.py --ports 7101,7111 --out DIR

Each one sends an order, waits for the answer, rests a moment and sends the next.
How they log in, find the machine that leads and send an order again is in
tests/venue.py, where they are written from the message layout alone and share no
code with the exchange. New here is what the page needs:

  told-1, told-2 ...   every report a trader was told, byte for byte, as it came.
                       check_told in parts.py compares these files with the exchange's logs
  a line each 100 ms   how long each answer took, and when each session was first heard of

An answer's time runs from just before the order is sent until it was read here, so
it holds about 0.02 ms of Python too.
"""

import argparse
import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tests"))
import safe_rig  # noqa: E402
import venue  # noqa: E402

TRADERS = 4
REST = 0.03, 0.07  # Seconds. So all of them together send about 70 orders a second.
MIDDLE = 5000


class Trader(safe_rig.Trader):
    def __init__(self, ports, who, out):
        super().__init__(
            ports, who, who, 1
        )  # The second `who` seeds its random choices. 1: how many to answer for now.
        self.file = open(out / f"told-{who}", "wb", buffering=0)  # noqa: SIM115
        self.sent, self.took = 0, []

    def invent(self, number):
        """One order, most of them near the middle. Now and then one that trades at once."""
        time.sleep(self.rnd.uniform(*REST))
        side, quantity = self.rnd.randint(0, 1), self.rnd.randint(1, 40)
        away = self.rnd.randint(-1, 7)  # From the middle, in ticks. Below zero it crosses.
        act, target = venue.LIMIT, 0
        if number > 40 and self.rnd.random() < 0.45:  # Or the book would only ever grow.
            act, target = venue.CANCEL, number - self.rnd.randint(1, 40)
        price = MIDDLE + (away if side else -away)
        order = venue.command(act, number, self.who, price, quantity, side, target, self.program)
        self.sent = time.perf_counter()
        return order

    def hear(self, report):
        now = time.perf_counter()
        super().hear(report)
        if not report.number:
            return
        self.file.write(venue.REPORT.pack(*report))
        if report.request:
            self.took.append(round((now - self.sent) * 1e6))
            self.count = self.answered + 1  # One more. talk() goes on until all of these are answered.


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--ports", required=True)
    parser.add_argument("--out", type=Path, required=True)
    options = parser.parse_args()
    ports = [int(p) for p in options.ports.split(",")]
    crowd = [Trader(ports, 1 + i, options.out) for i in range(TRADERS)]
    for t in crowd:
        t.start()
    while True:
        time.sleep(0.1)
        for t in crowd:
            if t.error:
                raise t.error
        took = []
        for t in crowd:
            new, t.took = t.took, []
            took += new
        line = {"took_us": took, "heard": dict(safe_rig.Trader.heard), "answered": sum(t.answered for t in crowd)}
        print(json.dumps(line), flush=True)


if __name__ == "__main__":
    main()
