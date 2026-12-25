"""Every program behind the live page, in one group and one temporary folder, and facts about them.

The market data side is demo/programs.py as it is. Added here: the exchange on two
machines with its witness, the test traders, and look.cpp, which watches one coin.
Nothing here decides what the page says. That is show.py.
"""

import contextlib
import json
import re
import subprocess
import sys
import tempfile
import threading
import time
from collections import deque
from pathlib import Path
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent / "demo"), str(HERE.parent / "tests")]
import faults  # noqa: E402
import programs  # noqa: E402
import safe_rig  # noqa: E402
import venue  # noqa: E402

RATE = 5000  # Messages a second from the fake exchange.
FILE_MB = 16  # Of the exchange's log.
MACHINES = ("machine1", "machine2")
PYTHON = [sys.executable, "-u"]
SAID = re.compile(r"^pair ([01]): term (\d+) (.*)$", re.M)


class Released(programs.Log):
    """Follows the numbered log of one machine of the exchange."""

    newest = 0  # When its last entry was taken by the exchange.

    def note(self, _kind, _market, _number, t):
        self.newest = t


class Reports(threading.Thread):
    """Reads what one of our helpers prints, a line of JSON at a time."""

    def __init__(self, program, use):
        super().__init__(daemon=True)
        self.program, self.use = program, use
        self.start()

    def run(self):
        for line in self.program.stdout:
            self.use(json.loads(line))


class Prices:
    """One stock's public prices, put together from the numbered changes that came by multicast. They come
    for all stocks in one row, but our traders trade only this one."""

    def __init__(self, lines, repair, stock=1):
        self.stock = stock
        self.follower = safe_rig.Follower(lines, repair)
        self.at = 1  # The next change to use.
        self.book = ({}, {})
        self.trades = deque(maxlen=12)
        self.level = 0  # When no change was missing.

    def read(self):
        f = self.follower
        if f.error:
            raise f.error
        if f.next > f.newest:
            self.level = programs.now_ns()
        changes = [venue.CHANGE.unpack(f.changes[n]) for n in range(self.at, f.next)]
        # Several changes can come from one order. Up to the last of them the book is half way.
        while changes and not changes[-1][2]:
            changes.pop()
        for kind, side, _, _, price, quantity, _, stock, _, t in changes:
            if stock != self.stock:
                pass
            elif kind:
                self.trades.appendleft({"id": self.at, "t": t, "side": side, "price": price, "quantity": quantity})
            elif quantity:
                self.book[side][price] = quantity
            else:
                self.book[side].pop(price, None)
            self.at += 1
        for n in range(self.at - 60_000, self.at - 50_000):  # Long done with. A copy can not come this late.
            f.changes.pop(n, None)

    def behind_ms(self):
        """Since every change that the exchange had sent was here."""
        return (programs.now_ns() - self.level) / 1e6

    def age_ms(self):
        """Since the machine that leads last said that it does."""
        return (programs.now_ns() - max(self.follower.last_sent.values(), default=0)) / 1e6


class Parts(programs.Run):
    def __init__(self, build, recording=None, coin=0):
        self.recording = recording
        super().__init__(build, seed=1)
        try:
            self.say(f"rate {RATE}")
            free = venue.free_ports(9)  # In one go. Two calls could give the same one.
            ports, repair, lines, peers = free[:2], free[2:4], free[4:6], free[6:]
            self.prices = Prices(lines, repair)
            for i in range(3):
                self.commands[f"machine{i + 1}" if i < 2 else "witness"] = [
                    "safe" if i < 2 else "pair", "--id", str(i), "--dir", self.dir / str(i), "--file-mb", str(FILE_MB),
                    "--listen", f"127.0.0.1:{peers[i]}", "--peers", ",".join(f"127.0.0.1:{p}" for p in peers),
                    *(["--port", str(ports[i]), "--repair-port", str(repair[i]), "--store", "memory",
                       "--feed-port-a", str(lines[0]), "--feed-port-b", str(lines[1])] if i < 2 else []),
                ]  # fmt: skip
            both = ",".join(map(str, ports))
            self.commands["traders"] = [*PYTHON, HERE / "traders.py", "--ports", both, "--out", self.dir]
            for name in (*MACHINES, "witness"):
                self.begin(name, "--new", "yes")
            # Other threads read these lists, so they are replaced and never changed.
            self.took = []  # How long each of the last answers to a trader took, in us.
            self.traders, self.told_at = {"heard": {}, "answered": 0}, 0  # Their newest line, and when it came.
            self.released = {}
            for name in MACHINES:
                self.follow_again(name)
            faults.wait(self, self.view, every=0.05)  # look.cpp needs a running engine.
            self.watch_coin(coin)
            self.start("traders", stdout=subprocess.PIPE)
            Reports(self.up["traders"], self.heard_from_traders)
        except BaseException:
            self.close()
            raise

    def start(self, name, **pipes):
        if name == "exchange" and self.recording:  # Something else speaks on its port.
            port = self.commands[name][2]
            self.commands[name] = [*PYTHON, HERE / "replay.py", "--dir", self.recording, "--port", port]
        super().start(name, **pipes)

    def begin(self, name, *options):
        """Starts it with options that are for this one time only."""
        command = self.commands[name]
        self.commands[name] = [*command, *options]
        self.start(name)
        self.commands[name] = command

    def watch_coin(self, coin):
        """Another coin means another look.cpp, which begins at the last checkpoint."""
        old = self.up.get("look")
        self.coin, self.looked = coin, None  # Its newest line. Not `seen`, which is what Run keeps for view().
        self.answers, self.delays = [], []  # Its last answers, and the delays of those that were measured, in us.
        self.commands["look"] = ["look", "--dir", self.dir, "--coin", str(coin)]
        self.start("look", stdout=subprocess.PIPE)
        Reports(self.up["look"], lambda line, coin=coin: self.coin == coin and self.heard_from_look(line))
        if old:
            old.kill()
            old.wait()

    def heard_from_look(self, line):
        new = line.pop("answers")
        self.answers = (self.answers + new)[-3000:]
        self.delays = (self.delays + [(seen - sent) / 1000 for sent, seen, _, measured in new if measured])[-5000:]
        # An engine with one message left to do says that it is not ready. So keep when it last was.
        old = self.looked or {"ready": 0}
        self.looked = line | {"ready": line["beat"] if line["ready"] else old["ready"]}

    def heard_from_traders(self, line):
        self.took = (self.took + line["took_us"])[-2000:]
        self.traders, self.told_at = line, time.monotonic()

    def follow_again(self, name):
        """Reads that machine's log from its beginning. One that starts again may have to write it anew."""
        self.released[name] = Released(self.dir / str(MACHINES.index(name)), "R")

    def bring_back(self, name):
        if name in MACHINES:
            self.follow_again(name)
        self.start(name)

    def read_machines(self):
        with self.reading:
            for log in self.released.values():
                log.read()
        return self.released

    def roles(self):
        """What each machine of the exchange last said about itself: (term, words)."""
        said = {}
        for i, term, words in SAID.findall((self.dir / "stderr").read_text()):
            said[MACHINES[int(i)]] = int(term), words
        return said

    def leader(self):
        """The machine that runs, said that it leads, and has the highest term. Or None."""
        said = [(term, name) for name, (term, words) in self.roles().items() if "leading" in words and self.alive(name)]
        return max(said, default=(0, None))[1]

    def whole(self):
        """Whether the leader says that both machines have everything."""
        leader = self.leader()
        return leader is not None and "both copies agree" in self.roles()[leader][1]

    def witness(self):
        """Without its vote the other machine can not take over. The leader hears it 50 times a second."""
        if not self.alive("witness"):
            return "Stopped"
        if not (leader := self.leader()):
            return "Waiting"
        return "Not answering" if "no witness" in self.roles()[leader][1].lower() else "Working"

    def sent(self):
        """How many messages the exchange sent, as far as either log shows. A market's messages have numbers."""
        a, b = self.read().values()
        return sum(map(max, a.number, b.number))

    def check_told(self, machines):
        """Was everything that a trader was told really kept?

        The files told-1 and so on hold each report as it came to the trader. `venue
        --audit` replays a machine's log from nothing and writes down every report that
        follows from it. The first must be a beginning of the second, byte for byte.
        """
        size, missing, logs = venue.REPORT.size, set(), []
        at = time.time()
        told = {int(f.name.split("-")[1]): f.read_bytes() for f in self.dir.glob("told-*")}
        time.sleep(0.2)  # A machine may answer a moment before it writes the order into this log.
        end = max(self.read_machines()[name].seq for name in machines)
        faults.wait(self, lambda: all(self.read_machines()[name].seq >= end for name in machines), every=0.05)
        for name in machines:
            with tempfile.TemporaryDirectory(dir=self.dir) as folder:
                rig = SimpleNamespace(build=self.build, dir=Path(folder))
                (rig.dir / "log").symlink_to(self.released[name].folder)
                venue.replay(rig)
                logs.append((rig.dir / "truth.commands").read_bytes())
            for who, reports in told.items():
                kept = b"".join(venue.REPORT.pack(*r) for r in rig.reports[who][: len(reports) // size])
                places = range(0, len(reports), size)
                missing |= {(who, n) for n in places if reports[n : n + size] != kept[n : n + size]}
        shortest = min(map(len, logs))
        same = all(log[:shortest] == logs[0][:shortest] for log in logs)
        return {"told": sum(map(len, told.values())) // size, "missing": len(missing), "same": same, "at": at}

    def size(self):
        with contextlib.suppress(FileNotFoundError):  # One can be deleted as we look.
            return sum(f.stat().st_size for f in self.dir.rglob("*"))
        return 0

    def close(self):
        if prices := getattr(self, "prices", None):
            prices.follower.over = True
        super().close()
