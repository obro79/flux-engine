"""How long does a killed exchange take to answer again, with snapshots and without?

    python3 tests/snapshot_speed.py                      1 and 10 million commands, 7 runs each
    python3 tests/snapshot_speed.py --millions 1.39 --runs 5 --cold

The log is made once by the real programs: four traders send orders, cancels and
replaces as fast as they are answered. About one order in five stays open, so the book
grows, and from some 20 million commands on it is full: 4,194,304 orders, the most it
can hold and the largest a snapshot of it gets. New orders are then refused. Then the exchange is started on it, over and
over, taking turns between the two ways. The clock runs from just before the program
is started until a trader who was logged in nowhere has the answer to one new order,
which is a refusal if the book is full.
Then it is killed. --cold first empties the system's memory of files, as after a power
cut (Linux, and only for root).

Memory is what the program itself takes (without the log files that it maps, which the
system can take back at any time): the most until 3 seconds after the answer.
"""

import argparse
import json
import re
import socket
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

from venue import ACCEPTED, BUILD, LIMIT, LOGIN, REJECTED, WELCOME, command, free_ports, hear


def start(folder, *options):
    ports = free_ports(4)
    names = ("--port", "--repair-port", "--feed-port-a", "--feed-port-b")
    line = [str(x) for pair in zip(names, ports, strict=True) for x in pair]
    with open(folder / "stderr", "w") as errors:
        venue = subprocess.Popen([BUILD / "venue", "--dir", folder / "log", *line, *options], stderr=errors)
    return venue, ports[0], line


def make_log(folder, commands):
    venue, _, line = start(folder)
    load = [BUILD / "venue_client", "--role", "load", *line, "--count", str(commands // 4)]
    traders = [subprocess.Popen([*load, "--trader", str(t), "--seed", str(t)], stdout=subprocess.DEVNULL) for t in range(1, 5)]
    assert all(p.wait() == 0 for p in traders)
    time.sleep(3)  # For the last snapshot.
    venue.kill()
    venue.wait()


def open_orders(folder):
    out = subprocess.run([BUILD / "venue", "--dir", folder / "log", "--audit", folder / "truth"], capture_output=True, check=True)
    for f in folder.glob("truth.*"):
        f.unlink()
    return json.loads(out.stdout)["resting"]


def memory(pid):
    """In MB: the program's own, and what it has mapped of files."""
    status = Path(f"/proc/{pid}/status").read_text()
    return [int(re.search(rf"{key}:\s+(\d+)", status)[1]) / 1024 for key in ("RssAnon", "RssFile")]


def once(folder, snapshots, cold):
    if cold:
        subprocess.run(["sync"], check=True)
        Path("/proc/sys/vm/drop_caches").write_text("3")
    began = time.perf_counter()
    venue, port, _ = start(folder, "--snapshots", snapshots)
    while True:  # It listens at once, and answers when it is ready.
        try:
            s = socket.create_connection(("127.0.0.1", port))
            break
        except ConnectionRefusedError:
            assert venue.poll() is None, (folder / "stderr").read_text()
            time.sleep(0.0005)
    program = time.time_ns()
    s.sendall(command(LOGIN, 0, 9, program=program))
    hello = hear(s)
    assert hello.what == WELCOME, hello
    number = hello.order + 1
    s.sendall(command(LIMIT, number, 9, price=1, program=program))
    while (answer := hear(s)).request != number:  # First come the answers to earlier runs.
        pass
    took = time.perf_counter() - began
    assert answer.what in (ACCEPTED, REJECTED), answer
    own = files = 0
    while time.perf_counter() - began < took + 3:
        now = memory(venue.pid)
        own, files = max(own, now[0]), max(files, now[1])
        time.sleep(0.02)
    s.close()
    venue.kill()
    venue.wait()
    ready = re.search(r"ready after (\d+) records, (\d+) of them from a snapshot", (folder / "stderr").read_text())
    return {"seconds": took, "own_mb": own, "mapped_mb": files, "records": int(ready[1]), "from_snapshot": int(ready[2])}


def spread(values, digits):
    return {"median": round(statistics.median(values), digits), "least": round(min(values), digits), "most": round(max(values), digits)}


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--millions", type=float, nargs="*", default=[1, 10])
    parser.add_argument("--runs", type=int, default=7)
    parser.add_argument("--cold", action="store_true")
    options = parser.parse_args()
    for millions in options.millions:
        with tempfile.TemporaryDirectory(prefix="flux-speed-") as folder:
            folder = Path(folder)
            make_log(folder, int(millions * 1e6))
            runs = {"yes": [], "no": []}
            for _ in range(options.runs):
                for snapshots, done in runs.items():
                    done.append(once(folder, snapshots, options.cold))
            size = sum(f.stat().st_size for f in (folder / "log").glob("*.snapshot"))
            print(
                json.dumps(
                    {
                        "commands": int(millions * 1e6),
                        "runs": options.runs,
                        "cold": options.cold,
                        "open_orders": open_orders(folder),
                        "snapshot_files_mb": round(size / 1e6, 1),
                    }
                ),
                flush=True,
            )
            for snapshots, done in runs.items():
                print(json.dumps({"snapshots": snapshots, "records": done[-1]["records"], "from_snapshot": done[-1]["from_snapshot"],
                                  "seconds": spread([r["seconds"] for r in done], 3), "own_mb": spread([r["own_mb"] for r in done], 0),
                                  "mapped_mb": spread([r["mapped_mb"] for r in done], 0)}), flush=True)  # fmt: skip
