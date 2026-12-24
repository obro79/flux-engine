"""Destroys machines of the exchange that runs on two, while traders trade at full speed.

    python3 tests/safe.py                       every test
    python3 tests/safe.py kill --kills 100      the ones you name
    python3 tests/safe.py takeover              time from a kill to the first new answer
    python3 tests/safe.py speed --rounds 5      against the exchange on one machine, in turn

Three traders and a price follower stand outside. They are written from the message
layout alone (see venue.py) and share no code with the C++ ones. What they check:
  each report a trader was told is in the final log, with the same number and content;
  each command is in the final log once, as it was sent;
  both machines end with the same log, and a change of prices has one number and one
  content, whichever machine sent it, before and after any takeover;
  an old leader does not call its prices fresh once another one leads.
The two machines are really this one computer.
"""

import argparse
import json
import os
import random
import resource
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import types
import zlib
from pathlib import Path

import pair
import venue
from venue import CHANGE, NOT_LOGGED_IN, PACKET, REFUSED

BUILD = venue.BUILD
KILL, STOP, CONT = signal.SIGKILL, signal.SIGSTOP, signal.SIGCONT
DATA, HEARTBEAT, _, ASK_RANGE, _ = range(5)
PACKET_MAGIC = 0x31544B50


class Trader(venue.Trader):
    """Tries the other machine when it is refused, cut off, or hears nothing for a moment."""

    heard = {}  # When anybody first heard of something that happened in a session.

    def __init__(self, *args):
        super().__init__(*args)
        self.patience = 0.25

    def next(self):
        r = super().next()
        if r.what == REFUSED and r.why == NOT_LOGGED_IN:
            raise ConnectionError("this machine does not lead")
        if r.number and r.session not in self.heard:
            self.heard[r.session] = time.monotonic()
        return r


class Follower(threading.Thread):
    """Collects every change by number, from both lines and both repair services."""

    def __init__(self, line_ports, repair_ports):
        super().__init__(daemon=True)
        self.lines = [self.listen(i, p) for i, p in enumerate(line_ports)]
        self.repair_ports, self.asking = repair_ports, {}
        self.changes, self.next, self.newest = {}, 1, 0
        self.session, self.last_sent = 0, {}
        self.again = self.asked = 0
        self.over, self.error = False, None
        self.start()

    def listen(self, line, port):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        s.bind((f"239.192.7.{1 + line}", port))
        s.setsockopt(
            socket.IPPROTO_IP,
            socket.IP_ADD_MEMBERSHIP,
            socket.inet_aton(f"239.192.7.{1 + line}") + socket.inet_aton("127.0.0.1"),
        )
        s.setblocking(False)
        return s

    def run(self):
        try:
            while not self.over:
                if not any([self.drain(s) for s in self.lines]):
                    time.sleep(0.001)
                if self.next <= self.newest and time.monotonic() > self.again:
                    self.again = time.monotonic() + 0.05
                    self.ask()
        except Exception as e:  # Shown by the main thread.
            self.error = e

    def drain(self, s):
        for n in range(200):
            try:
                self.take(s.recv(2048), True)
            except BlockingIOError:
                return n
        return 200

    def take(self, m, live):
        if not m:
            return  # macOS hands out an empty packet now and then when a sender was killed.
        magic, count, first, session, _, _, sent, _, kind, _, crc = PACKET.unpack_from(m)
        assert magic == PACKET_MAGIC and zlib.crc32(m[:60] + bytes(4) + m[64:]) == crc, "a damaged packet"
        self.session = max(self.session, session)
        if live:
            self.last_sent[session] = max(self.last_sent.get(session, 0), sent)
        if kind == HEARTBEAT:
            self.newest = max(self.newest, first - 1)
        if kind == DATA:
            for i in range(count):
                change = m[64 + i * 32 : 96 + i * 32]
                assert self.changes.setdefault(first + i, change) == change, f"change {first + i} came in two versions"
            self.newest = max(self.newest, first + count - 1)
            while self.next in self.changes:
                self.next += 1

    def ask(self):
        """Asks both machines for the first hole. Only the one that leads answers."""
        self.asked += 1
        count = 1
        while count < 4096 and self.next + count <= self.newest and self.next + count not in self.changes:
            count += 1
        q = PACKET.pack(PACKET_MAGIC, count, self.next, self.session, 0, 0, 0, 0, ASK_RANGE, b"", 0)
        q = q[:60] + struct.pack("<I", zlib.crc32(q))
        for port in self.repair_ports:
            try:
                with socket.create_connection(("127.0.0.1", port), 0.05) as s:
                    s.settimeout(0.03)
                    s.sendall(q)
                    head = venue.read(s, 64)
                    self.take(head + venue.read(s, PACKET.unpack(head)[1] * 32), False)
            except (OSError, AssertionError):
                pass


class Rig:
    def __init__(self, build):
        self.dir, self.build = Path(tempfile.mkdtemp(prefix="flux-safe-")), build
        self.peers, self.ports, self.repair, self.lines = (venue.free_ports(n) for n in (3, 2, 2, 2))
        self.proxy = {(i, j): pair.Proxy(self.peers[j]) for i in range(3) for j in range(3) if i != j}
        self.up, self.loads, self.crowd = {}, [], []
        self.errors = [open(self.dir / f"stderr{i}", "a") for i in range(4)]
        self.follower = Follower(self.lines, self.repair)
        for i in range(3):
            self.start(i, "--new", "yes")
        self.whole()

    def client_ports(self):
        both = lambda ports: ",".join(map(str, ports))  # noqa: E731
        lines = ["--feed-port-a", self.lines[0], "--feed-port-b", self.lines[1]]
        return ["--port", both(self.ports), "--repair-port", both(self.repair), *lines]

    def start(self, i, *options):
        self.errors[i].write(f"pair {i}: term 0 starts\n")  # What it said in its last life is over.
        self.errors[i].flush()
        ports = [self.proxy[i, j].port if (i, j) in self.proxy else self.peers[j] for j in range(3)]
        command = [self.build / ("pair" if i == 2 else "safe"), "--id", i, "--dir", self.dir / str(i), "--file-mb", 16]
        command += ["--listen", f"127.0.0.1:{self.peers[i]}", "--peers", ",".join(f"127.0.0.1:{p}" for p in ports)]
        if i < 2:
            command += ["--port", self.ports[i], "--repair-port", self.repair[i]]
            command += ["--feed-port-a", self.lines[0], "--feed-port-b", self.lines[1]]
        # A group of its own, so that a kill takes the whole side.
        command = [str(x) for x in [*command, *options]]
        self.up[i] = subprocess.Popen(command, stderr=self.errors[i], start_new_session=True)

    def signal(self, i, number):
        assert self.up[i].poll() is None, f"machine {i} died by itself: {self.log()}"
        os.killpg(self.up[i].pid, number)
        if number == KILL:
            self.up[i].wait()

    roles, leader, alone, log, wait = (pair.Rig.roles, pair.Rig.leader, pair.Rig.alone, pair.Rig.log, pair.Rig.wait)

    def whole(self):
        self.wait("both machines to agree", lambda: not self.alone())

    def heal(self):
        for p in self.proxy.values():
            p.mode = "open"
        for i, p in self.up.items():
            if p.poll() is None:
                os.killpg(p.pid, CONT)
            else:
                assert p.returncode == -KILL, f"machine {i} died by itself: {self.log()}"
                self.start(i)

    def trade(self, rnd, loads=2):
        """Three traders of our own, and more load from the C++ client."""
        Trader.heard = {}
        self.crowd = [Trader(self.ports, 1 + i, rnd.randint(1, 10**6), 10**9) for i in range(3)]
        for t in self.crowd:
            t.start()
        for i in range(loads):
            command = [self.build / "venue_client", "--role", "load", "--trader", 10 + i, "--seed", i + 1]
            command += ["--window", 200, "--count", 10**9, *self.client_ports()]
            self.loads.append(subprocess.Popen([str(x) for x in command], stderr=self.errors[3]))
        with open(self.dir / "watch.json", "w") as out:
            command = [self.build / "venue_client", "--role", "watch", *self.client_ports()]
            self.watch = subprocess.Popen([str(x) for x in command], stdout=out, stderr=self.errors[3])

    def look(self):
        for t in [*self.crowd, self.follower]:
            if t.error:
                raise t.error
        for p in self.loads:
            assert p.poll() is None, (
                f"a load client stopped, {p.returncode}: {(self.dir / 'stderr3').read_text()[-500:]}"
            )

    def rest(self, seconds):
        time.sleep(seconds)
        self.look()

    def finish(self):
        """Heals everything, lets the traders finish, and compares everything."""
        self.heal()
        self.whole()
        self.look()
        while self.loads:
            self.loads[-1].kill()
            self.loads.pop().wait()
        for t in self.crowd:
            t.count = len(t.asked) + 200
        for t in self.crowd:
            t.join(60)
            assert not t.is_alive(), f"trader {t.who} never got all its answers: {self.log()}"
        self.look()
        time.sleep(1)  # For the last of the prices.
        self.watch.terminate()
        assert self.watch.wait(20) == 0
        self.follower.over = True
        self.follower.join()
        self.look()
        for i in range(3):
            self.signal(i, signal.SIGTERM)
            assert self.up[i].wait(20) == 0, self.log()
        truths = [self.audit(i) for i in range(2)]
        for what in ("commands", "md", "reports", "book"):
            a, b = ((t.dir / f"truth.{what}").read_bytes() for t in truths)
            assert a == b, f"the two machines ended with different {what}: {len(a)} and {len(b)} bytes"
        truth, f = truths[0], self.follower
        for t in self.crowd:
            t.check(truth)
        assert f.next == truth.changes_count + 1, f"the follower has {f.next - 1} of {truth.changes_count} changes"
        assert b"".join(f.changes[n] for n in range(1, f.next)) == truth.changes, "the follower saw a wrong change"
        seen = json.loads((self.dir / "watch.json").read_text())
        assert seen["next"] == f.next and seen["book"] == truth.book, "the C++ follower ended with another book"
        # Each session is named by a time after its leader won. On one computer all clocks agree.
        for old, new in zip(truth.sessions, truth.sessions[1:], strict=False):
            assert f.last_sent.get(old, 0) < new, "an old leader called its prices fresh after another one won"
        reports = sum(len(t.told) for t in self.crowd)
        return {
            "commands": truth.count,
            "sessions": len(truth.sessions),
            "reports_checked": reports,
            "changes_checked": f.next - 1,
            "asked_for_repair": f.asked,
        }

    def audit(self, i):
        t = types.SimpleNamespace(build=self.build, dir=self.dir / f"truth{i}")
        t.dir.mkdir()
        (t.dir / "log").symlink_to(self.dir / str(i))
        out = venue.Rig.audit(t)
        t.count, t.changes_count = out["commands"], len(t.changes) // CHANGE.size
        t.sessions = [c[0] for c in venue.COMMAND.iter_unpack((t.dir / "truth.commands").read_bytes()) if c[6] == 0]
        return t

    def close(self, keep):
        for p in [*self.up.values(), *self.loads, getattr(self, "watch", None)]:
            if p and p.poll() is None:
                p.kill()
                p.wait()
        self.follower.over = True
        for t in self.crowd:
            t.count = 0
        for p in self.proxy.values():
            p.over = True
        for f in self.errors:
            f.close()
        print(f"  kept {self.dir}") if keep else shutil.rmtree(self.dir)


def first_answer(rig, since, seconds=20):
    """How long after `since` a trader heard of something that a new leader did."""
    sessions = set(Trader.heard)

    def new():
        rig.look()
        return set(Trader.heard) - sessions

    rig.wait("an answer from a new leader", new, seconds)
    return (Trader.heard[min(new())] - since) * 1000


def kill(rig, rnd, times=100):
    """kill -9 the whole leading machine, again and again. Every fifth time its disk is lost too."""
    rig.trade(rnd)
    gaps = []
    for n in range(1, times + 1):
        rig.rest(rnd.uniform(0.05, 0.6))
        old = rig.leader()
        rig.signal(old, KILL)
        gaps.append(first_answer(rig, time.monotonic()))
        rig.rest(rnd.uniform(0, 0.3))
        if n % 5 == 0:
            shutil.rmtree(rig.dir / str(old))
        rig.start(old, *(["--rejoin", "yes"] if n % 5 == 0 else []))
        rig.whole()
    return {"kills": times, "disks_lost": times // 5, "first_answer_ms": pair.summary(gaps), **rig.finish()}


def freeze(rig, rnd, times=10):
    """Freeze the leader, and wake it when another one leads."""
    rig.trade(rnd)
    for _ in range(times):
        rig.rest(rnd.uniform(0.1, 0.6))
        old = rig.leader()
        rig.signal(old, STOP)
        first_answer(rig, time.monotonic())
        rig.rest(rnd.uniform(0, 0.6))
        rig.signal(old, CONT)
        rig.whole()
    return {"frozen": times, **rig.finish()}


def cut(rig, rnd, times=10):
    """Cut the leader off from the other two. Everybody outside still reaches it."""
    rig.trade(rnd)
    for _ in range(times):
        rig.rest(rnd.uniform(0.1, 0.6))
        old, mode = rig.leader(), rnd.choice(["hold", "close"])
        for link, proxy in rig.proxy.items():
            if old in link:
                proxy.mode = mode
        first_answer(rig, time.monotonic())
        rig.rest(rnd.uniform(0, 0.6))
        rig.heal()
        rig.whole()
    return {"cuts": times, **rig.finish()}


def witness(rig, rnd):
    """Without the witness trading goes on. If the leader dies too it stops, and goes on when it is back."""
    rig.trade(rnd)
    rig.rest(0.3)
    rig.signal(2, KILL)
    rig.rest(1)
    before = sum(t.answered for t in rig.crowd)
    rig.rest(1)
    assert sum(t.answered for t in rig.crowd) > before, "trading stopped when only the witness was gone"
    old = rig.leader()
    rig.signal(old, KILL)
    rig.rest(1)
    heard = len(Trader.heard)
    rig.rest(1)
    assert len(Trader.heard) == heard, "it went on without a second vote"
    rig.start(2)
    ms = first_answer(rig, time.monotonic())
    rig.start(old)
    rig.whole()
    return {"back_after_ms": round(ms), **rig.finish()}


def chaos(rig, rnd, seconds=30):
    """Kills, freezes and cuts of any of the three, on top of each other."""
    rig.trade(rnd)
    faults, end = {"kill": 0, "freeze": 0, "cut": 0, "heal": 0}, time.monotonic() + seconds
    while time.monotonic() < end:
        what, i = rnd.choice(list(faults)), rnd.randrange(3)
        if what == "heal":
            rig.heal()
        elif what == "cut":
            rnd.choice(list(rig.proxy.values())).mode = rnd.choice(["hold", "close"])
        elif rig.up[i].poll() is None:
            rig.signal(i, KILL if what == "kill" else STOP)
        faults[what] += 1
        rig.rest(rnd.uniform(0, 0.5))
    return {"faults": faults, **rig.finish()}


TESTS = {test.__name__: test for test in (kill, freeze, cut, witness, chaos)}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--kills", type=int, default=100)
    parser.add_argument("--build", type=Path, default=BUILD)
    parser.add_argument("--keep", action="store_true", help="keep each run's files")
    options = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))
    failed = False
    for name in options.tests or TESTS:
        rig = Rig(options.build)
        more = {"times": options.kills} if name == "kill" else {}
        try:
            result = TESTS[name](rig, random.Random(options.seed), **more)
            print(json.dumps({"test": name, "passed": True, **result}), flush=True)
            rig.close(options.keep)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
            rig.close(True)
    sys.exit(failed)
