"""Kills the exchange, loses its packets and sends it nonsense, then checks the books.

    python3 tests/venue.py              every test
    python3 tests/venue.py kill lose    the ones you name
    python3 tests/venue.py --seed 7     the same faults again

The traders here are written from the message layout alone and share no code with
the C++ ones. At the end the log is replayed from nothing and compared with what
each trader sent, what each was told, and what each price follower saw.
"""

import argparse
import collections
import concurrent.futures
import json
import random
import resource
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

BUILD = Path(__file__).parent.parent / "build"
COMMAND = struct.Struct("<qQQqIIHBBI")  # t id target program price qty trader act side magic
REPORT = struct.Struct("<QqQQqQqqIIHBBBBH")
CHANGE = struct.Struct("<BBBBIQIIq")
PACKET = struct.Struct("<IIQqqQqqB3sI")  # magic count first session previous since sent asked kind zero crc
Report = collections.namedtuple(
    "Report",
    "number t order request program qty session previous price open trader what why side maker magic",
)
assert (COMMAND.size, REPORT.size, CHANGE.size, PACKET.size) == (48, 80, 32, 64)
MAGIC = 0x31444D43
LIMIT, MARKET, IOC, POST_ONLY, CANCEL, REPLACE, LOGIN, BEGIN = range(8)
ACCEPTED, TRADED, CANCELED, REPLACED, REJECTED, _, WELCOME, REFUSED = range(8)
BAD_COMMAND = 7
ALREADY_DONE, NUMBER_GAP, NOT_LOGGED_IN, UNKNOWN_REPORT, TOO_MANY_TRADES, TAKEN_OVER = range(11, 17)
MOST_CONNECTIONS, MOST_TRADES = 512, 1000


def command(act, number, who, price=5000, qty=1, side=0, target=0, program=0):
    return COMMAND.pack(0, number, target, program, price, qty, who, act, side, MAGIC)


def call(port, who=0, buffer=None):
    """A plain connection, logged in if `who` is given. Has to be used at least every five seconds."""
    s = socket.socket()
    if buffer:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, buffer)
    s.settimeout(5)
    s.connect(("127.0.0.1", port))
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    if who:
        s.sendall(command(LOGIN, 0, who))
        assert hear(s).what == WELCOME
    return s


def read(s, n):
    """Exactly n bytes."""
    parts = []
    while n:
        parts.append(s.recv(min(n, 1 << 20)))
        assert parts[-1], "the exchange hung up"
        n -= len(parts[-1])
    return b"".join(parts)


def hear(s):
    return Report._make(REPORT.unpack(read(s, REPORT.size)))


def answers(s, n):
    """Reads until this many commands were answered."""
    data = b""
    while n:
        more = s.recv(1 << 20)
        assert more, "the exchange hung up"
        data += more
        whole = len(data) // REPORT.size * REPORT.size
        new = REPORT.iter_unpack(data[:whole])
        n -= sum(r[3] > 0 for r in new)
        data = data[whole:]


def free_ports(n):
    held = [socket.socket() for _ in range(n)]
    for s in held:
        s.bind(("127.0.0.1", 0))
    ports = [s.getsockname()[1] for s in held]
    for s in held:
        s.close()
    return ports


class Rig:
    def __init__(self, build):
        self.dir, self.build = Path(tempfile.mkdtemp(prefix="flux-venue-")), build
        self.port, *others = free_ports(4)
        self.ports = ["--port", self.port]
        for name, port in zip(("--repair-port", "--feed-port-a", "--feed-port-b"), others, strict=True):
            self.ports += [name, port]
        self.errors = open(self.dir / "stderr", "w")
        self.watchers = {}
        self.start()

    def run(self, program, *options, files="-Sn 256", **kw):
        # 256 open files is what macOS gives a program unless told otherwise.
        command = ["sh", "-c", f'ulimit {files}; exec "$@"', "sh", self.build / program, *self.ports, *options]
        return subprocess.Popen([str(x) for x in command], stderr=self.errors, **kw)

    def start(self, *options):
        self.venue = self.run("venue", "--dir", self.dir / "log", "--file-mb", 1, *options)

    def ready(self):
        while True:
            try:
                return socket.create_connection(("127.0.0.1", self.port), 5).close()
            except ConnectionRefusedError:
                assert self.venue.poll() is None, f"the exchange stopped: {self.log()}"
                time.sleep(0.01)

    def kill(self):
        self.venue.kill()
        assert self.venue.wait() == -signal.SIGKILL, f"the exchange stopped by itself: {self.log()}"

    def watch(self, name, *options):
        out = open(self.dir / f"{name}.json", "w")
        self.watchers[name] = self.run(
            "venue_client", "--role", "watch", "--record", self.dir / name, *options, stdout=out
        )

    def log(self):
        self.errors.flush()
        return (self.dir / "stderr").read_text()[-2000:]

    def audit(self):
        """Replays the log from nothing, with the exchange gone."""
        command = [self.build / "venue", "--dir", self.dir / "log", "--audit", self.dir / "truth"]
        out = subprocess.run(command, capture_output=True, text=True)
        assert out.returncode == 0, out.stderr
        read = lambda name: (self.dir / f"truth.{name}").read_bytes()  # noqa: E731
        self.commands = collections.defaultdict(list)
        for c in COMMAND.iter_unpack(read("commands")):
            self.commands[c[6]].append(c)
        self.reports = collections.defaultdict(list)
        for r in map(Report._make, REPORT.iter_unpack(read("reports"))):
            self.reports[r.trader].append(r)
        self.changes = read("md")
        self.book = [list(map(int, line.split())) for line in read("book").decode().splitlines()]
        return json.loads(out.stdout)

    def close(self, keep):
        for p in [self.venue, *self.watchers.values()]:
            if p.poll() is None:
                p.kill()
                p.wait()
        self.errors.close()
        if keep:
            print(f"  kept {self.dir}")
        else:
            shutil.rmtree(self.dir)


class Trader(threading.Thread):
    """Sends random orders and remembers all it was told. Reconnects by itself."""

    def __init__(self, port, who, seed, count):
        super().__init__(daemon=True)
        self.port, self.who, self.count = port, who, count
        self.program = seed * 1000 + who
        self.rnd = random.Random(self.program)
        self.asked, self.told = [], []
        self.answered = self.refused = self.logins = 0
        self.sock, self.error = None, None

    def run(self):
        try:
            while self.answered < self.count:
                try:
                    self.talk()
                except (ConnectionError, socket.timeout):
                    time.sleep(0.005)
        except Exception as e:  # Shown by the main thread.
            self.error = e

    def talk(self):
        with socket.create_connection(("127.0.0.1", self.port), 5) as self.sock:
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.data = b""
            session = self.told[-1].session if self.told else 0
            self.sock.sendall(command(LOGIN, len(self.told), self.who, target=session))
            hello = self.next()
            while hello.number:
                self.hear(hello)
                hello = self.next()
            assert hello.what == WELCOME, hello
            assert hello.request >= len(self.told), "the exchange forgot reports it had sent"
            assert hello.order >= self.answered, "the exchange forgot a command it had answered"
            self.logins += 1
            # Send again everything without an answer. Some may already be done, on purpose.
            again = self.asked[self.answered if self.rnd.random() < 0.5 else hello.order :]
            self.sock.sendall(b"".join(again))
            while self.answered < self.count:
                n = min(self.rnd.randint(1, 30), self.count - len(self.asked), 100 - (len(self.asked) - self.answered))
                new = [self.invent(len(self.asked) + 1 + i) for i in range(n)]
                self.asked += new
                self.sock.sendall(b"".join(new))
                self.hear(self.next())
                while len(self.data) >= REPORT.size:
                    self.hear(self.next())

    def invent(self, number):
        r = self.rnd
        act = r.choice([LIMIT] * 5 + [IOC, MARKET, POST_ONLY] + [CANCEL] * 3 + [REPLACE] * 2)
        side = r.randint(0, 1)
        price = 0 if act == MARKET else 5000 + r.randint(0, 20) - (5 if side else 15)
        target = max(0, number - r.randint(1, 20)) if act in (CANCEL, REPLACE) else 0
        return command(act, number, self.who, price, r.randint(0, 50), side, target, self.program)

    def next(self):
        while len(self.data) < REPORT.size:
            more = self.sock.recv(65536)
            if not more:
                raise ConnectionError
            self.data += more
        r, self.data = Report._make(REPORT.unpack_from(self.data)), self.data[REPORT.size :]
        return r

    def hear(self, r):
        if r.number == 0:
            assert r.what == REFUSED and r.why in (ALREADY_DONE, NUMBER_GAP), r
            self.refused += 1
            return
        assert r.number == len(self.told) + 1, f"report {r.number} after {len(self.told)}"
        assert r.previous == (self.told[-1].session if self.told else 0)
        self.told.append(r)
        if r.request:
            assert r.request == self.answered + 1, "a command was answered twice or out of turn"
            assert r.program == self.program, "an answer names the wrong program"
            self.answered = r.request

    def check(self, rig):
        sent = [COMMAND.unpack(c)[1:] for c in self.asked]
        assert [c[1:] for c in rig.commands[self.who]] == sent, "the log does not hold each command once"
        mine = rig.reports[self.who]
        # Told is a beginning of the truth: a fill can come after the trader stopped listening.
        assert mine[: len(self.told)] == self.told, "a trader was told something the log does not support"
        # Where every unit went. The names follow the order through replacements.
        order = {}
        for r in mine:
            if r.what == ACCEPTED:
                order[r.order] = [r.qty, 0]
            elif r.what == TRADED:
                order[r.order][1] += r.qty
                assert order[r.order][0] - order[r.order][1] == r.open >= 0, f"quantity is wrong: {r}"
            elif r.what == REPLACED:
                order[r.request] = [r.qty, order.pop(r.order)[1]]
            elif r.what == CANCELED:
                qty, done = order.pop(r.order)
                assert qty - done == r.qty or r.why == 4, f"canceled the wrong amount: {r}"


def play(rig, rnd, count, during, traders=3):
    crowd = [Trader(rig.port, 1 + i, rnd.randint(1, 10**6), count) for i in range(traders)]
    for t in crowd:
        t.start()
    while any(t.is_alive() for t in crowd):
        during()
        for t in crowd:
            if t.error:
                raise t.error
        assert rig.venue.poll() in (None, -signal.SIGKILL), f"the exchange stopped: {rig.log()}"
    for t in crowd:
        if t.error:
            raise t.error
    return crowd


def settle(rig, crowd):
    """Gives the followers a moment, kills the exchange without warning, and compares everything."""
    if rig.venue.poll() is not None:
        rig.start()
    time.sleep(1)
    rig.kill()
    truth = rig.audit()
    for t in crowd:
        t.check(rig)
    sides = collections.Counter()
    for r in (r for rs in rig.reports.values() for r in rs if r.what == TRADED):
        sides[r.side, r.maker] += r.qty
    assert sides[0, 0] == sides[1, 1] and sides[1, 0] == sides[0, 1], "bought and sold differ"
    truth["traded"] = sides[0, 0] + sides[1, 0]
    assert truth["traded"] > 0
    truth["watchers"] = {}
    for name, p in rig.watchers.items():
        p.terminate()
        assert p.wait(10) == 0, rig.log()
        seen = json.loads((rig.dir / f"{name}.json").read_text())
        assert seen["next"] == truth["changes"] + 1, f"{name} stopped at {seen['next']} of {truth['changes']}"
        assert seen.pop("book") == rig.book, f"{name} ended with another book"
        record = (rig.dir / name).read_bytes()
        numbers, at, jumps = [], None, -1  # The first snapshot is joining, not jumping.
        for i in range(0, len(record), 40):
            (n,), change = struct.unpack_from("<Q", record, i), record[i + 8 : i + 40]
            if change[1] == 255:
                # The same number again is fine: it missed two quick restarts and nothing traded.
                assert at is None or n >= at, f"{name} went back to a snapshot from the past"
                at, jumps = n, jumps + 1
                continue
            assert at is not None and n == at + 1, f"{name} saw change {n} after {at}"
            assert change == rig.changes[(n - 1) * 32 : n * 32], f"{name} saw a wrong change {n}"
            at = n
            numbers.append(n)
        assert jumps == seen["jumps"]
        truth["watchers"][name] = {k: seen[k] for k in ("used", "repeated", "thrown", "asked", "jumps")}
        truth["watchers"][name]["from"] = numbers[0] if numbers else 0
    return truth


def kill(rig, rnd):
    """Kill the exchange at random moments and at exact points, over and over."""
    rig.watch("follower")
    how = collections.Counter()

    def during():
        if rnd.random() < 0.5:
            time.sleep(rnd.uniform(0.02, 0.12))
            if rig.venue.poll() is None:
                rig.kill()
                how["random"] += 1
        else:
            try:
                rig.venue.wait(0.3)
            except subprocess.TimeoutExpired:
                return
            how[point[0]] += 1
        time.sleep(rnd.uniform(0, 0.03))
        point[0] = rnd.choice(["before-log", "after-log", "after-send"])
        rig.start("--die-at", point[0], "--die-on", rnd.randint(1, 3000))

    point = [""]
    crowd = play(rig, rnd, 150_000, during)
    assert len(how) == 4, how
    counts = {"kills": how, "logins": sum(t.logins for t in crowd), "refused": sum(t.refused for t in crowd)}
    return {**counts, **settle(rig, crowd)}


def lose(rig, rnd):
    """Lose packets on one line, on both at once, and all of one line. Join late."""
    rig.watch("clean")
    rig.watch("lossy_a", "--lose-a", 300)
    rig.watch("no_a", "--lose-a", 1000, "--lose-b", 20)
    rig.watch("lossy_both", "--lose-a", 100, "--lose-b", 100, "--lose-both", 50)

    def during():
        time.sleep(0.2)
        if len(rig.watchers) < 9:
            rig.watch(f"late_{len(rig.watchers)}", "--lose-both", 20)

    truth = settle(rig, play(rig, rnd, 60_000, during))
    seen = truth["watchers"]
    assert seen["clean"]["thrown"] == 0 and seen["no_a"]["thrown"] > 0 and seen["lossy_both"]["asked"] > 0
    late = [w["from"] for n, w in seen.items() if n.startswith("late")]
    assert late and max(late) > 1000, f"nobody joined late: {late}"
    return truth


def rude(rig, rnd):
    """Nonsense, stolen names, old connections and readers who never read."""

    def say(s, act, number, who=9, target=0):
        s.sendall(command(act, number, who, target=target))

    rig.ready()
    a = call(rig.port)
    say(a, LIMIT, 1)
    assert hear(a).why == NOT_LOGGED_IN
    say(a, LOGIN, 0)
    assert hear(a).what == WELCOME
    say(a, LIMIT, 2)
    assert hear(a).why == NUMBER_GAP
    say(a, LIMIT, 1)
    first = hear(a)
    assert first.what == ACCEPTED and first.session
    say(a, LIMIT, 1)
    assert hear(a).why == ALREADY_DONE
    b = call(rig.port)
    say(b, LOGIN, 1, target=first.session + 1)
    assert hear(b).why == UNKNOWN_REPORT
    say(b, LOGIN, 5, target=first.session)
    assert hear(b).why == UNKNOWN_REPORT, "a trader who knows more than the log was let in"
    say(b, LOGIN, 0)
    assert hear(b).what == WELCOME and hear(b).what == ACCEPTED
    say(a, LIMIT, 2)
    assert hear(a).why == TAKEN_OVER, "an old connection could still trade"
    say(a, LOGIN, 0)
    assert hear(a).why == TAKEN_OVER, "an old connection could take the trader number back"
    for number, act in ((2, BEGIN), (3, LOGIN + 2), (4, 255)):  # The first is the exchange's own mark for a start.
        say(b, act, number)
        r = hear(b)
        assert (r.request, r.what, r.why) == (number, REJECTED, BAD_COMMAND), r
        say(b, act, number)
        assert hear(b).why == ALREADY_DONE
    say(b, LIMIT, 1 << 40, who=0)  # Not a trader. No answer, and no harm.
    c = call(rig.port)
    c.sendall(rnd.randbytes(4000))
    try:
        assert c.recv(1) == b"", "nonsense was answered"
    except ConnectionResetError:
        pass
    # Asks for its whole history again and again, and never reads a byte of it.
    lazy = call(rig.port, buffer=4096)
    say(lazy, LOGIN, 0, who=1)
    crowd = play(rig, rnd, 20_000, lambda: time.sleep(0.05))
    truth = settle(rig, crowd)
    assert len(rig.commands[0]) == 1 and len(rig.commands[9]) == 4, "a session mark that the exchange did not write"
    return truth


def crowd(rig, rnd):
    """More idle connections than the exchange will hold, on both ports, while it goes on trading and changing log files."""
    rig.ready()
    trader, number = call(rig.port, 1), 0
    idle = [call(port) for port in (rig.port, rig.ports[3]) for _ in range(MOST_CONNECTIONS + 50)]
    began, worst = time.time(), 0
    while time.time() - began < 3:  # Long enough for the log to be saved twice.
        t = time.time()
        trader.sendall(b"".join(command(LIMIT, number + i, 1) for i in range(1, 101)))
        answers(trader, 100)
        number += 100
        worst = max(worst, (time.time() - t) * 1000)
        assert rig.venue.poll() is None, rig.log()
    files = len(list((rig.dir / "log").glob("V-*.log")))
    assert files > 6, "the log never had to open another file"
    turned_away = 0
    for s in idle:
        s.setblocking(False)
        try:
            turned_away += s.recv(1) == b""
        except BlockingIOError:
            pass
    assert turned_away >= 100, turned_away
    while time.time() - began < 7:  # The silent ones are closed, and then there is room again.
        time.sleep(0.5)
        number += 1
        trader.sendall(command(LIMIT, number, 1))
        answers(trader, 1)
    late = call(rig.port, 2)
    late.sendall(command(LIMIT, 1, 2))
    answers(late, 1)
    rig.kill()
    truth = rig.audit()
    # Where even asking for more is not allowed, it must not start.
    poor = rig.run("venue", "--dir", rig.dir / "other", files="-n 300")
    assert poor.wait(10) == 1 and "may not open" in rig.log()
    return {"open": len(idle), "turned_away": turned_away, "log_files": files, "slowest_100_ms": round(worst, 1), "commands": truth["commands"]}


def question(kind, first=0, count=0, session=0):
    h = [0x31544B50, count, first, session, 0, 0, 1, 0, kind, b"\0\0\0", 0]
    h[-1] = zlib.crc32(PACKET.pack(*h))
    return PACKET.pack(*h)


def flood(rig, rnd, levels=60_000):
    """Clients ask for thousands of snapshots and read none of them. Another asks politely."""
    rig.ready()
    s = call(rig.port, 1)
    for at in range(0, levels, 1000):
        s.sendall(b"".join(command(LIMIT, at + i + 1, 1, price=1 + at + i) for i in range(1000)))
        answers(s, 1000)

    def memory():
        return int(subprocess.check_output(["ps", "-o", "rss=", "-p", str(rig.venue.pid)])) // 1024

    polite = call(rig.ports[3])

    def ask(s):
        t = time.time()
        s.sendall(question(4))
        read(s, PACKET.size + levels * CHANGE.size)
        return (time.time() - t) * 1000

    alone, before, most, waits = min(ask(polite) for _ in range(5)), memory(), 0, []
    # One answer for each would be 384 MB. Small buffers, because the machine's network memory is shared.
    bad = [call(rig.ports[3], buffer=8192) for _ in range(200)]
    for b in bad:
        ask(b)  # It reads this one. The exchange must not keep the room it took.
        ask(polite)
    most = memory()
    began = time.time()
    for b in bad:
        b.sendall(question(4) * 1000)
    while time.time() - began < 2:
        waits.append(ask(polite))
        most = max(most, memory())
        time.sleep(0.01)
    assert most - before < 200, f"the exchange grew from {before} to {most} MB"
    middle = statistics.median(waits)
    assert middle < 300, f"a polite client waited {middle:.0f} ms"
    return {"memory_mb": [before, most], "polite_ms": {"alone": round(alone, 1), "median": round(middle, 1), "worst": round(max(waits), 1)}}


def sweep(rig, rnd, orders=300_000):
    """One trader sends orders that trade with a huge number of waiting ones. How long do the others wait?"""
    rig.ready()
    s, taker, other = call(rig.port, 1), call(rig.port, 2), call(rig.port, 3)
    waits = {"before": [], "during": []}
    number = 0

    def look(when):
        nonlocal number
        number += 1
        t = time.time()
        other.sendall(command(LIMIT, number, 3, price=1))
        assert hear(other).what == ACCEPTED
        waits[when].append((time.time() - t) * 1000)

    for at in range(0, orders, 1000):
        s.sendall(b"".join(command(LIMIT, at + i + 1, 1, price=5000 + i, side=1) for i in range(1000)))
        answers(s, 1000)
        look("before")
    big = orders // MOST_TRADES
    taker.sendall(b"".join(command(MARKET, i + 1, 2, qty=orders) for i in range(big)))
    with concurrent.futures.ThreadPoolExecutor() as pool:
        # Each is accepted, trades 1000 times, and has the rest canceled.
        reading = pool.submit(read, taker, big * (MOST_TRADES + 2) * REPORT.size)
        while not reading.done():
            look("during")
        heard = [Report._make(r) for r in REPORT.iter_unpack(reading.result())]
    assert sum(r.what == TRADED for r in heard) == orders
    canceled = [r.why for r in heard if r.what == CANCELED]
    assert canceled[:-1] == [TOO_MANY_TRADES] * (big - 1), collections.Counter(canceled)
    # Counting turns and not only time, because a busy machine can pause anything.
    rig.kill()
    rig.audit()
    huge = [c[0] for c in rig.commands[2]]
    between = sum(huge[0] < c[0] < huge[-1] for c in rig.commands[3])
    assert between > 10, f"only {between} commands from another trader were taken during {big} huge orders"
    middle = {k: round(statistics.median(v), 2) for k, v in waits.items()}
    return {"taken_between": between, "median_ms": middle, "worst_ms": {k: round(max(v), 1) for k, v in waits.items()}}


TESTS = {"kill": kill, "lose": lose, "rude": rude, "crowd": crowd, "flood": flood, "sweep": sweep}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--build", type=Path, default=BUILD)
    parser.add_argument("--keep", action="store_true", help="keep each run's files")
    options = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))  # For our own sockets.
    failed = False
    for name in options.tests or TESTS:
        rig = Rig(options.build)
        try:
            result = TESTS[name](rig, random.Random(options.seed))
            print(json.dumps({"test": name, "passed": True, **result}), flush=True)
            rig.close(options.keep)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
            rig.close(True)
    sys.exit(failed)
