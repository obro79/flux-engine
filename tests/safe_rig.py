"""Two machines, a witness, three traders and a price follower for tests/safe.py.

The traders and the follower are written from the message layout alone (see venue.py)
and share no code with the C++ ones.
"""

import collections
import contextlib
import gc
import json
import os
import re
import select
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
from pathlib import Path

import pair
import venue
from venue import CHANGE, NOT_LOGGED_IN, REFUSED

KILL, STOP, CONT = signal.SIGKILL, signal.SIGSTOP, signal.SIGCONT
DATA, HEARTBEAT, _, ASK_RANGE, _ = range(5)
HANDED = struct.Struct("<BH")  # Which line a packet came from, and its length.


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


def hand_on(out, *lines):
    """A program of its own, see Follower. Empties both lines at once, and hands on all of it as fast as it is taken."""
    out, lines, waiting = socket.socket(fileno=out), [socket.socket(fileno=s) for s in lines], bytearray()
    out.setblocking(False)
    while True:
        ready, _, _ = select.select([*lines, out], [out] if waiting else [], [])
        if out in ready:
            return  # It never says anything, so it is gone.
        for i, s in enumerate(lines):
            with contextlib.suppress(BlockingIOError):
                for _ in range(200):
                    m = s.recv(2048)
                    waiting += HANDED.pack(i, len(m)) + m
        with contextlib.suppress(BlockingIOError, BrokenPipeError):
            while waiting:
                del waiting[: out.send(memoryview(waiting)[: 1 << 20].tobytes())]


class Follower(threading.Thread):
    """Collects every change by number, from both lines and both repair services.

    Under full load that is too much for a thread that shares Python with three traders and all the
    lines between the machines. It fell so far behind that the changes it had missed were forgotten.
    So another program does nothing but empty the lines.

    `keeps`: how many changes the exchange has to keep. Who asks for an older one is told that it is gone, and
    then `late` says so. The exchange must not say it of one that it has to keep."""

    def __init__(self, line_ports, repair_ports, keeps=1 << 20):
        super().__init__(daemon=True)
        self.keeps, self.late = keeps, ""
        lines = [self.listen(i, p) for i, p in enumerate(line_ports)]
        self.lines, theirs = socket.socketpair()
        # Large pieces, because after each one we wait for our turn among the other threads.
        theirs.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
        self.lines.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
        fds = [s.fileno() for s in (theirs, *lines)]
        code = f"import safe_rig; safe_rig.hand_on(*{fds})"
        self.helper = subprocess.Popen([sys.executable, "-c", code], cwd=Path(__file__).parent, pass_fds=fds)
        for s in (theirs, *lines):
            s.close()
        self.lines.settimeout(0.001)
        self.half = b""  # Of what was handed on.
        self.repair_ports = repair_ports
        self.changes, self.next, self.newest = {}, 1, 0
        self.session, self.last_sent = 0, {}
        self.again = self.asked = 0
        self.from_line = collections.Counter()
        self.over, self.error, self.quiet = False, None, False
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
                self.quiet = self.drain() < 1 << 16  # There are signs of life all the time.
                if self.next <= self.newest and time.monotonic() > self.again:
                    self.again = time.monotonic() + 0.05
                    self.ask()
        except Exception as e:  # Shown by the main thread.
            self.error = e
        self.lines.close()  # And the helper ends.
        self.helper.wait()

    def drain(self):
        try:
            new = self.lines.recv(4 << 20)
        except TimeoutError:
            return 0
        assert new, "the program that empties the lines has ended"
        got = self.half + new
        at = 0
        while at + HANDED.size <= len(got):
            line, size = HANDED.unpack_from(got, at)
            if at + HANDED.size + size > len(got):
                break
            self.take(got[at + HANDED.size : at + HANDED.size + size], True)
            self.from_line[line] += 1
            at += HANDED.size + size
        self.half = got[at:]
        return len(new)

    def take(self, m, live):
        if not m:
            return  # macOS hands out an empty packet now and then when a sender was killed.
        h, body = venue.packet(m)
        kind, count, first, session, sent = h.kind, h.count, h.first, h.session, h.sent
        self.session = max(self.session, session)
        if live:
            self.last_sent[session] = max(self.last_sent.get(session, 0), sent)
        if kind == HEARTBEAT:
            self.newest = max(self.newest, first - 1)
        if kind == DATA:
            for i in range(count):
                change = body[i * CHANGE.size : (i + 1) * CHANGE.size]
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
        if answer := self.asked_of(self.repair_ports, self.next, count):
            h, _ = venue.packet(answer)
            if h.kind == venue.SNAPSHOT and h.session == self.session:
                assert self.next <= h.first - self.keeps, f"change {self.next} is gone, the newest is {h.first}, and the last {self.keeps} have to be kept"
                self.late = self.late or f". It asked too late for {self.next}: the newest was {h.first} by then, and only {self.keeps} are kept"
            self.take(answer, False)

    def asked_of(self, ports, first=1, count=1):
        """What the first of these machines to answer says when asked for some changes, or None. All at once: one
        after the other, we waited 0.1 s for the wrong one, and after a takeover under full load the right one had
        by then forgotten. A new leader says nothing until it has read that it leads, which can be a moment after its
        first prices are here. So we ask again after 5 ms, as the C++ follower does (kAgain in feed.hpp)."""
        asked, answer, end = [], None, time.monotonic() + 0.1
        ask = venue.question(ASK_RANGE, first, count, self.session)
        try:
            for port in ports:
                with contextlib.suppress(OSError):
                    asked.append(s := socket.create_connection(("127.0.0.1", port), 0.05))
                    s.sendall(ask)
            while asked and not answer and time.monotonic() < end:
                ready = select.select(asked, [], [], 0.005)[0]
                for s in asked if not ready else ():
                    with contextlib.suppress(OSError):  # It may have died.
                        s.sendall(ask)
                for s in ready:
                    asked.remove(s)
                    with s, contextlib.suppress(OSError, AssertionError):  # It hung up without a word.
                        s.settimeout(0.1)
                        answer = venue.ask(s, b"")
        finally:
            for s in asked:
                s.close()
        return answer


class Archive(threading.Thread):
    """Gives every file of the released log a second name, so that it stays when a machine deletes it or is
    lost. At the end there is one log from the first record on, to judge everything by."""

    def __init__(self, machines, folder):
        super().__init__(daemon=True)
        self.machines, self.dir, self.seen, self.files = machines, folder, set(), {}
        self.filled = {}
        self.over, self.error, self.lock = False, None, threading.Lock()
        folder.mkdir()
        self.start()

    def run(self):
        try:
            while not self.over:
                self.scan()
                time.sleep(0.05)
        except Exception as e:  # Shown by the main thread.
            self.error = e

    def scan(self):
        with self.lock:
            self.scan_now()

    def scan_now(self):
        for path in [p for m in self.machines for p in m.glob("R-*.log")]:
            try:
                inode = path.stat().st_ino
                if inode not in self.seen:
                    os.link(path, copy := self.dir / f"{path.stem}.{inode}")
                    self.seen.add(inode)  # No other file gets this number while we hold it.
                    self.files.setdefault(path.name, []).append(copy)
            except FileNotFoundError:
                pass
        for name, copies in self.files.items():
            gone = [c for c in copies if c.stat().st_nlink == 1]
            if len(copies) > 1 and gone:  # The best one of those that no machine has is enough.
                for c in gone:
                    if c not in self.filled:  # Nobody writes to it any more.
                        self.filled[c] = self.used(c)
                best = max(gone, key=self.filled.get)
                for c in gone:
                    if c != best or self.filled[c] == 0:
                        self.seen.discard(c.stat().st_ino)
                        del self.filled[c]  # A new file may get the same number, and so the same name here.
                        c.unlink()
                        copies.remove(c)

    @staticmethod
    def used(path):
        """How much of it is filled from its first byte on."""
        data = path.read_bytes()
        return len(data.rstrip(b"\0")) if any(data[:8]) else 0

    def link_all(self, folder):
        """The whole log, in a folder of its own."""
        self.over = True
        self.join()
        self.scan()
        for name, copies in self.files.items():
            if not copies:  # Spare files that nobody used. Both machines have fewer now, so all of that name went.
                continue
            best = max(copies, key=self.used)
            if self.used(best):
                (folder / name).symlink_to(best)


class Rig:
    def __init__(self, build, store="disk", proxies=True, more=()):
        # The lines between the machines are threads of this program. To look for garbage Python
        # stops them all, for up to a second once it has millions of reports to look through. Each
        # machine then hears nothing from the others. We make no garbage that needs this.
        gc.disable()
        self.collections = gc.get_stats()[2]["collections"]
        self.dir, self.build, self.store = Path(tempfile.mkdtemp(prefix="flux-safe-")), build, store
        ports = venue.free_ports(9)  # In one go. Two calls could give the same one.
        self.peers, self.ports, self.repair, self.lines = ports[:3], ports[3:5], ports[5:7], ports[7:]
        self.proxy = {(i, j): pair.Proxy(self.peers[j]) for i in range(3) for j in range(3) if i != j and proxies}
        self.up, self.loads, self.crowd, self.more = {}, [], [], more
        self.errors = [open(self.dir / f"stderr{i}", "a") for i in range(4)]
        self.follower = Follower(self.lines, self.repair, more[more.index("--keep-changes") + 1] if "--keep-changes" in more else 1 << 20)
        for i in range(3):
            (self.dir / str(i)).mkdir()
        self.archive = Archive([self.dir / str(i) for i in range(2)], self.dir / "archive")
        for i in range(3):
            self.start(i, "--new", "yes")
        self.whole()

    def client_ports(self):
        both = lambda ports: ",".join(map(str, ports))  # noqa: E731
        lines = ["--feed-port-a", self.lines[0], "--feed-port-b", self.lines[1]]
        return ["--port", both(self.ports), "--repair-port", both(self.repair), *lines]

    def command(self, i, *options):
        ports = [self.proxy[i, j].port if (i, j) in self.proxy else self.peers[j] for j in range(3)]
        command = [self.build / ("pair" if i == 2 else "safe"), "--id", i, "--dir", self.dir / str(i), "--file-mb", 16]
        command += ["--listen", f"127.0.0.1:{self.peers[i]}", "--peers", ",".join(f"127.0.0.1:{p}" for p in ports)]
        if i < 2:
            command += ["--port", self.ports[i], "--repair-port", self.repair[i]]
            command += ["--feed-port-a", self.lines[0], "--feed-port-b", self.lines[1]]
            command += ["--store", self.store, *self.more]
        return [str(x) for x in [*command, *options]]

    def start(self, i, *options, room=None):
        """With `room`, no file of it can grow past so many bytes. For the program that is a full disk."""
        self.errors[i].write(f"pair {i}: term 0 starts\n")  # What it said in its last life is over.
        self.errors[i].flush()
        # A group of its own, so that a kill takes the whole side.
        command = self.command(i, *options)
        if room:  # Python ignores the signal that comes with it, and so does what it turns into.
            limit = f"import os, resource as r, sys; r.setrlimit(r.RLIMIT_FSIZE, ({room}, {room}))"
            limit += "; os.execv(sys.argv[1], sys.argv[1:])"
            command = [sys.executable, "-c", limit, *command]
        self.up[i] = subprocess.Popen(command, stderr=self.errors[i], start_new_session=True)

    def signal(self, i, number):
        assert self.up[i].poll() is None, f"machine {i} died by itself: {self.log()}"
        os.killpg(self.up[i].pid, number)
        if number == KILL:
            self.up[i].wait()

    def lose(self, i, rnd):
        """Makes a dead machine look as if it lost its disk, or without syncs as if it lost power:
        another start of the computer, and the end of the journal is gone. So are pages of the released log and
        of the snapshots, or all of a file, because the drive was never asked to keep it. Returns how to start it."""
        self.archive.scan()
        if self.store == "disk":
            shutil.rmtree(self.dir / str(i))
            return ["--rejoin", "yes"]
        self.computer_restarted(i)
        journal = pair.newest_journal(self.dir / str(i))
        os.truncate(journal, max(0, journal.stat().st_size - rnd.randint(0, 200_000)))
        for f in sorted((self.dir / str(i)).glob("R-*")):
            data = bytearray(f.read_bytes())
            how = rnd.choice(("whole", "empty", "zeros", "holes"))
            if how == "whole" or not f.is_file():
                continue
            for at in range(0, len(data), 4096):
                if how == "zeros" or rnd.random() < 0.3:
                    data[at : at + 4096] = bytes(len(data[at : at + 4096]))
            spoiled = f.with_name("spoiled")  # A new file, because the archive has the old one under a name of its own.
            spoiled.write_bytes(b"" if how == "empty" else data)
            spoiled.rename(f)
        return []

    def computer_restarted(self, i):
        """The file names another start of the computer. The number stays, so the next one is higher, as in life."""
        boot = self.dir / str(i) / "boot"
        if boot.exists():  # The witness has none. It always syncs.
            boot.write_text(f"another-start {boot.read_text().split()[1]}\n")

    roles, leader, led, alone = pair.Rig.roles, pair.Rig.leader, pair.Rig.led, pair.Rig.alone
    log, wait = pair.Rig.log, pair.Rig.wait

    def whole(self, seconds=20):
        """Waits until both machines agree. A copy that comes back gets so long, and what the programs say that they stood
        still meanwhile, because then it could not work: GitHub's macOS computer takes 2 to 5 s from us now and then. At most
        40 s more, or a copy that never catches up could hide behind that. If it fails, it says whether the copy came closer."""
        began, before = time.monotonic(), sum(self.stalls())
        half_way = None
        while self.alone():
            waited = time.monotonic() - began
            if waited > seconds / 2 and not half_way:
                half_way = self.far()  # Not before: it reads all of the log.
            if waited > seconds:
                self.spoke(6)  # It says so only once it is over.
                still = (sum(self.stalls()) - before) / 1000
                if self.alone() and waited > seconds + min(still, 40):
                    raise AssertionError(f"timed out waiting for both machines to agree, after {waited:.0f} s, {still:.1f} of them stood still. The released logs were {half_way} MB long half way, and now {self.far()}. {self.log()}")
            time.sleep(0.005)

    def spoke(self, seconds):
        """Waits until a program says that it stood still, or both machines agree."""
        end, had = time.monotonic() + seconds, len(self.stalls())
        while time.monotonic() < end and self.alone() and len(self.stalls()) == had:
            time.sleep(0.05)

    def far(self):
        """How far the released log of each machine goes, in MB from the first record on."""
        ends = []
        for i in range(2):
            end = 0
            for p in (self.dir / str(i)).glob("R-*.log"):
                with contextlib.suppress(FileNotFoundError):  # It may be deleted just then.
                    data = p.read_bytes().rstrip(b"\0")
                    end = max(end, bool(data) * ((int(p.stem[2:]) - 1) * p.stat().st_size + len(data)))
            ends.append(round(end / 1e6, 1))
        return ends

    def led_agreed(self):
        """Who leads, with everything on both machines. Only then does the exchange promise to survive
        its loss. On a busy computer the other machine can be late, and the leader alone for a moment."""
        self.whole()
        return self.led()

    def heal(self):
        for p in self.proxy.values():
            p.mode = "open"
        for i, p in self.up.items():
            if p.poll() is None:
                os.killpg(p.pid, CONT)
            else:
                assert p.returncode == -KILL, f"machine {i} died by itself: {self.log()}"
                self.start(i)

    def trade(self, rnd, loads=2, stocks=5, load_stocks=10_000, most=20_000):
        """Three traders of our own, and more load from the C++ client. All in thousands of stocks."""
        Trader.heard = {}
        self.crowd = [Trader(self.ports, 1 + i, rnd.randint(1, 10**6), 10**9, stocks) for i in range(3)]
        for t in self.crowd:
            t.start()
        for i in range(loads):
            command = [self.build / "venue_client", "--role", "load", "--trader", 10 + i, "--seed", i + 1]
            # A machine with a fast disk would otherwise fill its memory with the log.
            command += ["--window", 200, "--count", 10**9, "--most", most, "--stocks", load_stocks]
            command += self.client_ports()
            self.loads.append(subprocess.Popen([str(x) for x in command], stderr=self.errors[3]))
        with open(self.dir / "watch.json", "w") as out:
            command = [self.build / "venue_client", "--role", "watch", *self.client_ports()]
            self.watch = subprocess.Popen([str(x) for x in command], stdout=out, stderr=self.errors[3])

    def look(self):
        for t in [*self.crowd, self.follower, self.archive]:
            if t.error:
                raise t.error
        for p in self.loads:
            assert p.poll() is None, (
                f"a load client stopped, {p.returncode}: {(self.dir / 'stderr3').read_text()[-500:]}"
            )

    def rest(self, seconds):
        time.sleep(seconds)
        self.look()

    def finish(self, by_reference=False):
        """Heals everything, lets the traders finish, and compares everything. By reference: also with what the
        rules say, worked out in Python. That is slow."""
        assert gc.get_stats()[2]["collections"] == self.collections, "Python stopped the lines to look for garbage"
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
        self.wait("our follower to read all it got", lambda: self.follower.quiet or self.follower.error, 60)
        self.watch.terminate()
        assert self.watch.wait(20) == 0
        self.follower.over = True
        self.follower.join()
        self.look()
        for i in range(3):  # All at one moment, or the last one would take over and write that down.
            self.signal(i, signal.SIGTERM)
        for p in self.up.values():
            assert p.wait(20) == 0, self.log()
        truth, f = self.audit("all"), self.follower
        for i in range(2):
            self.compare(self.audit(i), truth, i)
        self.same_snapshots()
        for t in self.crowd:
            t.check(truth)
        assert f.next == truth.changes_count + 1, f"the follower has {f.next - 1} of {truth.changes_count} changes{f.late}"
        assert b"".join(f.changes[n] for n in range(1, f.next)) == truth.changes, "the follower saw a wrong change"
        seen = json.loads((self.dir / "watch.json").read_text())
        assert seen["next"] == f.next and seen["book"] == truth.book, "the C++ follower ended with another book"
        a, b = f.from_line.values()
        assert min(a, b) > max(a, b) / 2, f"{a} packets on one line and {b} on the other"
        # Each session is named by a time after its leader won. On one computer all clocks agree.
        for old, new in zip(truth.sessions, truth.sessions[1:], strict=False):
            assert f.last_sent.get(old, 0) < new, "an old leader called its prices fresh after another one won"
        reports = sum(len(t.told) for t in self.crowd)
        stalls = self.stalls()
        return {
            "commands": truth.count,
            "sessions": len(truth.sessions),
            "reports_checked": reports,
            "changes_checked": f.next - 1,
            "asked_for_repair": f.asked,
            "stood_still_ms": {"count": len(stalls), "worst": max(stalls, default=0)},
            **(venue.by_reference(truth) if by_reference else {}),
        }

    def stalls(self):
        """How long a machine or the witness did nothing for more than 100 ms, each time. A slow first answer with
        nothing here is the fault of the exchange. Otherwise it was the disk, or this computer was busy."""
        said = [(self.dir / f"stderr{i}").read_text() for i in range(3)]
        return [int(ms) for text in said for ms in re.findall(r"stood still for (\d+) ms", text)]

    def audit(self, i):
        t = types.SimpleNamespace(build=self.build, dir=self.dir / f"truth{i}")
        t.dir.mkdir()
        if i == "all":
            (t.dir / "log").mkdir()
            self.archive.link_all(t.dir / "log")
        else:
            (t.dir / "log").symlink_to(self.dir / str(i))
        out = venue.replay(t, whole=i == "all")
        t.count, t.changes_count = out["commands"], len(t.changes) // CHANGE.size
        t.sessions = [c[0] for c in venue.COMMAND.iter_unpack((t.dir / "truth.commands").read_bytes()) if c[6] == 0]
        return t

    @staticmethod
    def compare(mine, truth, i):
        """What one machine still has must be the end of the whole. It may begin at a snapshot."""
        for what in ("commands", "md", "book"):
            a, b = ((t.dir / f"truth.{what}").read_bytes() for t in (mine, truth))
            assert b.endswith(a) and (what != "book" or a == b), f"machine {i} ended with other {what} than the whole log says"
        assert mine.count == truth.count, f"machine {i} ends at record {mine.count} and the log at {truth.count}"
        for who, told in truth.reports.items():
            kept = mine.reports[who]
            assert kept and told[-len(kept) :] == kept, f"machine {i} has other reports for trader {who}"

    def same_snapshots(self):
        """A snapshot says the same on both machines, byte for byte, whoever took it."""
        for a in (self.dir / "0").glob("R-*.snapshot"):
            b = self.dir / "1" / a.name
            assert not b.exists() or a.read_bytes() == b.read_bytes(), f"{a.name} differs"

    def snapshots_taken_over(self):
        """How often a machine got a snapshot from the other one."""
        return sum((self.dir / f"stderr{i}").read_text().count("took a snapshot from the other") for i in range(2))

    def close(self, keep):
        for p in [*self.up.values(), *self.loads, getattr(self, "watch", None)]:
            if p and p.poll() is None:
                p.kill()
                p.wait()
        self.follower.over = self.archive.over = True
        self.archive.join()  # It works in the folder that goes away below.
        for t in self.crowd:
            t.count = 0
        for p in self.proxy.values():
            p.over = True
        for f in self.errors:
            f.close()
        print(f"  kept {self.dir}") if keep else shutil.rmtree(self.dir)
