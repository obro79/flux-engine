"""A second, separate crowd for the exchange on two machines: many traders and a price
listener in one loop, written from the message layout in venue_proto.hpp alone. Shares
nothing with venue.py and safe_rig.py except the proxy that stands for a cable.
"""

import os
import random
import re
import selectors
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import zlib
from pathlib import Path

import pair

BUILD = Path(__file__).parent.parent / "build"
KILL, STOP, CONT, TERM = signal.SIGKILL, signal.SIGSTOP, signal.SIGCONT, signal.SIGTERM
CMD = struct.Struct("<qQQqIIHBBI")
REP = struct.Struct("<QqQQqQqqIIHBBBBH")
PKT = struct.Struct("<IIQqqQqqB3sI")
LOGIN, WELCOME, REFUSED = 6, 6, 7
WHY = {11: "AlreadyDone", 12: "NumberGap", 13: "NotLoggedIn", 14: "UnknownReport", 16: "TakenOver"}


def cmd(act, number, who, program, price=0, qty=0, side=0, target=0):
    return CMD.pack(0, number, target, program, price, qty, who, act, side, 0x31444D43)


class Trader:
    """Does what TraderNode in feed.hpp does: 50 ms of silence means log in again, a second
    one means try the other machine. `patience` can be changed."""

    def __init__(self, crowd, who, program, window=20, patience=0.05, most=10**9, rate=10**9):
        self.crowd, self.who, self.program, self.window, self.patience = crowd, who, program, window, patience
        self.rnd = random.Random(program)
        self.at, self.sock = 0, None
        self.asked, self.told, self.answered = [], [], 0
        self.base = None  # How many commands the programs before this one had done. Known at the first welcome.
        self.most, self.over = most, None
        self.rate, self.born = rate, time.monotonic()  # Commands a second, at the most.
        self.inside = False  # Welcomed on this connection.
        self.welcomes = self.moves = 0
        self.last_news = 0.0  # The last new report.
        self.connect()

    def connect(self):
        self.drop()
        self.sock = s = socket.socket()
        s.setblocking(False)
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.connect_ex(("127.0.0.1", self.crowd.ports[self.at]))
        self.data, self.out, self.inside, self.silent = b"", b"", False, 0
        self.crowd.select.register(s, selectors.EVENT_READ | selectors.EVENT_WRITE, self)
        self.login()

    def drop(self):
        if self.sock:
            self.crowd.select.unregister(self.sock)
            self.sock.close()
        self.sock, self.inside = None, False

    def move(self):
        self.at = (self.at + 1) % len(self.crowd.ports)
        self.moves += 1
        self.drop()
        self.due = time.monotonic() + 0.01  # Then connect again.

    def login(self):
        session = self.told[-1][6] if self.told else 0
        self.out += cmd(LOGIN, len(self.told), self.who, self.program, target=session)
        self.due = time.monotonic() + self.patience

    def push(self):
        try:
            while self.out:
                self.out = self.out[self.sock.send(self.out) :]
        except BlockingIOError:
            pass
        want = selectors.EVENT_READ | (selectors.EVENT_WRITE if self.out else 0)
        self.crowd.select.modify(self.sock, want, self)

    def ready(self, events):
        if not self.sock:
            return  # kqueue names a socket twice when it can be read and written.
        try:
            if events & selectors.EVENT_READ:
                more = self.sock.recv(1 << 18)
                if not more:
                    return self.move()
                self.data += more
                whole = len(self.data) // REP.size * REP.size
                for r in REP.iter_unpack(self.data[:whole]):
                    self.hear(r)
                    if not self.sock or self.over:
                        return None
                self.data = self.data[whole:]
            self.trade()
            self.push()
        except OSError:
            self.move()

    def tick(self, now):
        if self.over:
            return
        if self.rate < 10**9 and self.inside:
            idle = self.answered == len(self.asked)
            self.trade()
            if idle and self.answered < len(self.asked):
                self.due = now + self.patience
            try:
                self.push()
            except OSError:
                return self.move()
        if now < self.due:
            return
        if self.sock and self.inside and self.answered == len(self.asked) and self.rate < 10**9:
            self.due = now + self.patience
            return
        if not self.sock:
            return self.connect()
        if self.inside and self.answered == len(self.asked) and len(self.asked) >= self.most:
            self.login()  # Idle: look in now and then.
            self.due = now + 1
            return self.push()
        self.silent += 1
        if self.silent > 1 or not self.inside:
            return self.move()
        self.inside = False
        self.login()
        try:
            self.push()
        except OSError:
            self.move()

    def hear(self, r):
        number, t, order, request, program, qty, session, previous, price, open_, who, what, why, *_, magic = r
        assert magic == 0x5052 and who == self.who, r
        if what == WELCOME:
            assert request >= len(self.told), (
                f"trader {who} knows {len(self.told)} reports, was welcomed with {request}"
            )
            if self.base is None:
                self.base, self.answered = order, 0
            assert order >= self.base + self.answered, (
                f"trader {who}: command {self.base + self.answered} was forgotten"
            )
            self.inside, self.silent = True, 0
            self.welcomes += 1
            self.crowd.welcomed(self)
            self.due = time.monotonic() + self.patience
            self.out += b"".join(self.asked[order - self.base :])
            return
        if what == REFUSED:
            self.crowd.refusals[WHY[why]] = self.crowd.refusals.get(WHY[why], 0) + 1
            if why == 13:
                return self.move()
            if why in (14, 16):
                self.over = WHY[why]
                self.drop()
            return
        if number <= len(self.told):  # Said twice, for example after two logins. It must be the same.
            assert self.told[number - 1] == r, f"report {number} of trader {who} came in two versions"
            return
        assert number == len(self.told) + 1, f"trader {who}: report {number} after {len(self.told)}"
        assert previous == (self.told[-1][6] if self.told else 0), "the chain of sessions is broken"
        self.told.append(r)
        now = time.monotonic()
        self.last_news = now
        self.crowd.heard_session(session, now)
        self.silent, self.due = 0, now + self.patience
        if request and request > self.base:  # The others are history, from before this program.
            assert program == self.program, f"trader {who}: told of a command of another program after its welcome"
            assert request == self.base + self.answered + 1, (
                f"answer to {request}, wanted {self.base + self.answered + 1}"
            )
            self.answered += 1

    def trade(self):
        allowed = 1 + (time.monotonic() - self.born) * self.rate
        while (
            len(self.asked) < allowed
            and self.inside
            and len(self.asked) - self.answered < self.window
            and len(self.asked) < self.most
        ):
            n, r = self.base + len(self.asked) + 1, self.rnd
            act = r.choice([0] * 5 + [2, 3] + [4] * 3 + [5])
            side = r.randint(0, 1)
            price = 9000 + r.randint(0, 30) - (10 if side else 20)
            target = max(0, n - r.randint(1, 20)) if act in (4, 5) else 0
            c = cmd(act, n, self.who, self.program, price, r.randint(1, 50), side, target)
            self.asked.append(c)
            self.out += c


class Prices:
    """Keeps every packet's worth of changes, and when each session last called itself fresh."""

    def __init__(self, crowd, ports):
        self.changes, self.newest, self.sent = {}, 0, {}
        for i, port in enumerate(ports):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
            s.bind((f"239.192.7.{i + 1}", port))
            member = socket.inet_aton(f"239.192.7.{i + 1}") + socket.inet_aton("127.0.0.1")
            s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, member)
            s.setblocking(False)
            crowd.select.register(s, selectors.EVENT_READ, lambda _, s=s: self.ready(s))

    def ready(self, s):
        for _ in range(100):
            try:
                m = s.recv(2048)
            except BlockingIOError:
                return
            if not m:
                continue
            magic, count, first, session, _, _, sent, _, kind, _, crc = PKT.unpack_from(m)
            assert magic == 0x31544B50 and zlib.crc32(m[:60] + bytes(4) + m[64:]) == crc
            self.sent[session] = max(self.sent.get(session, -(1 << 62)), sent)
            self.newest = max(self.newest, first - 1 if kind == 1 else first + count - 1)
            for i in range(count if kind == 0 else 0):
                c = m[64 + 32 * i : 96 + 32 * i]
                assert self.changes.setdefault(first + i, c) == c, f"change {first + i} came in two versions"


class Crowd:
    def __init__(self, ports, lines):
        self.ports, self.select = ports, selectors.DefaultSelector()
        self.traders, self.refusals, self.sessions, self.welcome_times = [], {}, {}, []
        self.prices = Prices(self, lines)

    def add(self, *args, **more):
        self.traders.append(Trader(self, *args, **more))
        return self.traders[-1]

    def welcomed(self, trader):
        self.welcome_times.append((time.monotonic(), trader.who))

    def heard_session(self, session, now):
        self.sessions.setdefault(session, now)

    def run(self, seconds=None, until=None):
        end = time.monotonic() + (30 if seconds is None else seconds)
        while (now := time.monotonic()) < end:
            if until and until():
                return True
            for key, events in self.select.select(0.002):
                key.data(events) if callable(key.data) else key.data.ready(events)
            for t in self.traders:
                t.tick(now)
        return not until


class Rig:
    def __init__(self, store="disk", proxies=False, build=BUILD, options=()):
        self.dir = Path(tempfile.mkdtemp(prefix="flux-attack-safe-real-"))
        self.store, self.build, self.options = store, build, list(options)
        ports = pair.free_ports(9)
        self.peers, self.ports, self.repair, self.lines = ports[:3], ports[3:5], ports[5:7], ports[7:]
        self.proxy = {(i, j): pair.Proxy(self.peers[j]) for i in range(3) for j in range(3) if i != j and proxies}
        self.up, self.extra = {}, []
        self.crowd = Crowd(self.ports, self.lines)

    def command(self, i, *options, dir=None):
        ports = [self.proxy[i, j].port if (i, j) in self.proxy else self.peers[j] for j in range(3)]
        out = [
            self.build / ("pair" if i == 2 else "safe"),
            "--id",
            i if id is None else id,
            "--dir",
            dir or self.dir / str(i),
        ]
        out += [
            "--file-mb",
            4,
            "--listen",
            f"127.0.0.1:{self.peers[i]}",
            "--peers",
            ",".join(f"127.0.0.1:{p}" for p in ports),
        ]
        if i < 2:
            out += ["--port", self.ports[i], "--repair-port", self.repair[i], "--store", self.store]
            out += ["--feed-port-a", self.lines[0], "--feed-port-b", self.lines[1]]
        for name, value in zip(options[::2], options[1::2], strict=True):  # A later one takes the place of ours.
            if name in out:
                out[out.index(name) + 1] = value
            else:
                out += [name, value]
        return [str(x) for x in [*out, *(self.options if i < 2 else [])]]

    def start(self, i, *options, **more):
        with open(self.dir / f"stderr{i}", "a") as err:
            err.write(f"pair {i}: term 0 starts\n")
            err.flush()
            p = subprocess.Popen(self.command(i, *options, **more), stderr=err, stdout=subprocess.DEVNULL)
        self.up[i] = p
        return p

    def begin(self):
        for i in range(3):
            self.start(i, "--new", "yes")
        self.wait("both to agree", self.whole)

    def say(self, i):
        return (self.dir / f"stderr{i}").read_text()

    def roles(self):
        out = {}
        for i in range(2):
            for term, words in re.findall(r": term (\d+) (.*)", self.say(i)):
                out[i] = (int(term), words)
        return out

    def leader(self):
        lead = [(term, i) for i, (term, w) in self.roles().items() if w.startswith("leading")]
        return max(lead)[1] if lead else None

    def whole(self):
        i = self.leader()
        return i is not None and "both copies agree" in self.roles()[i][1]

    def wait(self, what, test, seconds=20):
        assert self.crowd.run(seconds, test), (
            f"timed out waiting for {what}: {self.say(0)[-500:]} | {self.say(1)[-500:]}"
        )

    def signal(self, i, n):
        assert self.up[i].poll() is None, f"machine {i} stopped by itself: {self.say(i)[-500:]}"
        self.up[i].send_signal(n)
        if n == KILL:
            self.up[i].wait()

    def reboot(self, i, lose=0):
        """Makes a dead machine look as if the computer was started again, and the end of its journal is gone."""
        boot, journal = self.dir / str(i) / "boot", self.dir / str(i) / "journal"
        boot.write_text(f"another-start {boot.read_text().split()[1]}\n")
        os.truncate(journal, max(0, journal.stat().st_size - lose))

    def heal(self):
        for p in self.proxy.values():
            p.mode = "open"

    def audit(self, dir, name):
        out = self.dir / f"truth-{name}"
        r = subprocess.run([self.build / "venue", "--dir", dir, "--audit", out], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        return {w: Path(f"{out}.{w}").read_bytes() for w in ("commands", "md", "reports", "book")}

    def compare(self, dirs=None):
        """Lets everybody finish, stops all three and compares what was said with both logs."""
        self.heal()
        for t in self.crowd.traders:
            t.most = len(t.asked)
        self.wait("every answer", lambda: all(t.over or t.answered == len(t.asked) for t in self.crowd.traders), 60)
        self.wait("both to agree", self.whole)
        self.crowd.run(1)
        for p in self.up.values():
            p.send_signal(TERM)
        for i, p in self.up.items():
            assert p.wait(20) == 0, f"machine {i} ended with {p.returncode}: {self.say(i)[-300:]}"
        a, b = (self.audit((dirs or {}).get(i, self.dir / str(i)), i) for i in range(2))
        for what in a:
            assert a[what] == b[what], (
                f"the two machines ended with different {what}: {len(a[what])} and {len(b[what])} bytes"
            )
        reports, commands, programs = {}, {}, {}
        for r in REP.iter_unpack(a["reports"]):
            reports.setdefault(r[10], []).append(r)
        marks = []
        for c in CMD.iter_unpack(a["commands"]):
            marks += [c[0]] if c[6] == 0 else []
            if c[6] and c[7] != LOGIN:
                commands.setdefault(c[6], []).append(c[1:])
            if c[6]:
                order = programs.setdefault(c[6], [])
                assert c[3] in order[-1:] or c[3] not in order, f"trader {c[6]}: a replaced program came back"
                order += [c[3]] if c[3] not in order else []
        for t in self.crowd.traders:
            mine = reports.get(t.who, [])
            assert mine[: len(t.told)] == t.told, f"trader {t.who} was told something that the log does not hold"
            done = [c for c in commands.get(t.who, []) if c[2] == t.program]
            asked = [CMD.unpack(c)[1:] for c in t.asked]
            assert done == asked[: len(done)] and len(done) >= t.answered, f"trader {t.who}: not each command once"
            if t.over is None:
                assert len(done) == len(asked), f"trader {t.who}: {len(done)} of {len(asked)} commands"
                assert len(mine) == len(t.told), f"trader {t.who} heard {len(t.told)} of {len(mine)} reports"
        seen = self.crowd.prices
        for n, c in seen.changes.items():
            assert a["md"][32 * n - 32 : 32 * n] == c, f"a price change {n} that is not in the log"
        assert seen.newest <= len(a["md"]) // 32, "numbers of changes that never happened"
        assert set(seen.sent) <= set(marks), "prices under a session that is not in the log"
        for old, new in zip(marks, marks[1:], strict=False):
            assert seen.sent.get(old, 0) < new, "an old leader called its prices fresh after the next session began"
        for who, c in commands.items():
            assert [x[0] for x in c] == list(range(1, len(c) + 1)), f"trader {who}: a hole in the numbers"
        return {
            "commands": sum(map(len, commands.values())),
            "reports": sum(map(len, reports.values())),
            "sessions": len(marks),
        }

    def close(self, keep=False):
        for p in [*self.up.values(), *self.extra]:
            if p.poll() is None:
                p.send_signal(CONT)
                p.kill()
                p.wait()
        for p in self.proxy.values():
            p.over = True
        for t in self.crowd.traders:
            t.drop()
        if not keep:
            shutil.rmtree(self.dir)
        else:
            print("kept", self.dir)


def raise_file_limit():
    import resource

    hard = resource.getrlimit(resource.RLIMIT_NOFILE)[1]
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, hard))
