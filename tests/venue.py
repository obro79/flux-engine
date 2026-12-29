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
import fcntl
import json
import os
import random
import resource
import select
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

import reference
import reference_match

BUILD = Path(__file__).parent.parent / "build"
COMMAND = struct.Struct("<qQQqIIHBBHH")  # t id target program price qty trader act side stock magic
REPORT = struct.Struct("<QqQQqQqqIIHHBBBBH6x")
CHANGE = struct.Struct("<BBBBIQIHHq")  # kind side last zero price qty orders stock zero t
PACKET = struct.Struct("<IHBxQqqQqqQII")
Report = collections.namedtuple(
    "Report",
    "number t order request program qty session previous price open trader stock what why side maker magic",
)
Packet = collections.namedtuple("Packet", "magic count kind first session previous since sent asked spot crc head")
assert (COMMAND.size, REPORT.size, CHANGE.size, PACKET.size) == (48, 88, 32, 72)
MAGIC, PACKET_MAGIC = 0x3243, 0x32544B50
LAST_STOCK, MOST_ORDERS = 2**14 - 1, 2**22
LIMIT, MARKET, IOC, POST_ONLY, CANCEL, REPLACE, LOGIN, BEGIN = range(8)
ACCEPTED, TRADED, CANCELED, REPLACED, REJECTED, _, WELCOME, REFUSED = range(8)
BAD_COMMAND, UNKNOWN_STOCK = 7, 17
HEARTBEAT, SNAPSHOT, ASK_SNAPSHOT = 1, 2, 4
ALREADY_DONE, NUMBER_GAP, NOT_LOGGED_IN, UNKNOWN_REPORT, TOO_MANY_TRADES, TAKEN_OVER = range(11, 17)
MOST_CONNECTIONS, MOST_TRADES = 512, 1000


def command(act, number, who, price=5000, qty=1, side=0, target=0, program=0, stock=1):
    return COMMAND.pack(0, number, target, program, price, qty, who, act, side, stock, MAGIC)


def now_ns():
    """The clock of the exchange, which is this computer's too. See common.hpp."""
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW if sys.platform == "darwin" else time.CLOCK_BOOTTIME)


def call(port, who=0, buffer=None):
    """A plain connection, logged in if `who` is given. Has to be used at least every five seconds.
    Every program here that gives no name is called 0, so they all count as one program."""
    s = socket.socket()
    if buffer:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, buffer)
    s.settimeout(5)
    s.connect(("127.0.0.1", port))
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    if who:
        s.sendall(command(LOGIN, 0, who))
        hello = hear(s)
        assert hello.what == WELCOME
        assert hello.session <= hello.t <= now_ns(), "the exchange says that it is later than it is"
    return s


def come_back(port, who):
    """Logs in as a program that knows nothing. If the oldest reports are gone it is told so, and goes on without them.
    Returns the connection, the welcome and all reports that are left."""
    s = call(port)
    s.sendall(command(LOGIN, 0, who))
    hello = hear(s)
    if hello.what == REFUSED:
        assert hello.why == UNKNOWN_REPORT and hello.qty and gone(s), hello
        s = call(port)
        s.sendall(command(LOGIN, hello.qty, who, target=hello.previous))
        hello = hear(s)
    assert hello.what == WELCOME, hello
    reports = [Report._make(r) for r in REPORT.iter_unpack(read(s, (hello.request - hello.qty) * REPORT.size))]
    assert [r.number for r in reports] == list(range(hello.qty + 1, hello.request + 1))
    return s, hello, reports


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


def gone(s):
    """Whether the exchange hung up."""
    try:
        return s.recv(1) == b""
    except ConnectionError:
        return True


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


claims = None
given = collections.deque(maxlen=3000)


def free_ports(n):
    """Not the ones the system hands out: a connection to somebody else could take one meanwhile. Nor those of
    another test that runs now: its program can be dead for a moment, and wants its port back. So each port has
    a byte in a file, and who has the lock on that has the port until he ends. That does not keep a program from its own
    lock. A day in Nasdaq's formats asks twice, and now and then two of its programs had the same port. Hence `given`."""
    global claims
    claims = claims or open(f"/tmp/flux-ports-{os.getuid()}", "a+b")  # Closing it would give all of them back.
    held = []
    while len(held) < n:
        s = socket.socket()
        try:
            port = random.SystemRandom().randint(20_000, 32_000)
            if port in given:
                raise OSError
            fcntl.lockf(claims, fcntl.LOCK_EX | fcntl.LOCK_NB, 1, port)
            s.bind(("127.0.0.1", port))
            held.append(s)
            given.append(port)
        except OSError:
            s.close()
    ports = [s.getsockname()[1] for s in held]
    for s in held:
        s.close()
    return ports


class Rig:
    def __init__(self, build, options=()):
        self.dir, self.build = Path(tempfile.mkdtemp(prefix="flux-venue-")), build
        self.port, *others = free_ports(4)
        self.ports = ["--port", self.port]
        for name, port in zip(("--repair-port", "--feed-port-a", "--feed-port-b"), others, strict=True):
            self.ports += [name, port]
        self.errors = open(self.dir / "stderr", "w")
        self.watchers = {}
        self.options = options  # For the exchange, at every start, and for the replay.
        self.graves, self.closed = None, False
        self.start()

    def run(self, program, *options, files="-Sn 256", **kw):
        # 256 open files is what macOS gives a program unless told otherwise.
        command = ["sh", "-c", f'ulimit {files}; exec "$@"', "sh", self.build / program, *self.ports, *options]
        return subprocess.Popen([str(x) for x in command], stderr=self.errors, **kw)

    def start(self, *options):
        self.venue = self.run("venue", "--dir", self.dir / "log", "--file-mb", 1, *self.options, *options)

    def keep_deleted(self):
        """From here on, log files and snapshots that the exchange deletes stay in another folder."""
        self.graves = self.dir / "graves"
        self.graves.mkdir()

        def watch():
            while not self.closed:
                for f in (self.dir / "log").glob("V-*[gt]"):  # .log and .snapshot
                    grave = self.graves / f.name
                    try:
                        if not grave.exists() or not grave.samefile(f):
                            grave.unlink(missing_ok=True)
                            os.link(f, grave)
                    except FileNotFoundError:  # Deleted just now, and so not a new one.
                        pass
                time.sleep(0.01)

        threading.Thread(target=watch, daemon=True).start()

    def bring_back(self, chosen=lambda name: name.endswith(".log")):
        for grave in self.graves.iterdir() if self.graves else ():
            if chosen(grave.name) and not (self.dir / "log" / grave.name).exists():
                os.link(grave, self.dir / "log" / grave.name)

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
        self.bring_back()
        return replay(self, self.options)

    def close(self, keep):
        self.closed = True
        for p in [self.venue, *self.watchers.values()]:
            if p.poll() is None:
                p.kill()
                p.wait()
        self.errors.close()
        if keep:
            print(f"  kept {self.dir}")
        else:
            shutil.rmtree(self.dir)


def audit(rig, options=()):
    """Has the exchange's program replay the log and check every snapshot there is. Leaves what it found in truth.*"""
    command = [rig.build / "venue", "--dir", rig.dir / "log", "--audit", rig.dir / "truth", *options]
    out = subprocess.run([str(x) for x in command], capture_output=True, text=True)
    assert out.returncode == 0, out.stderr
    return json.loads(out.stdout)


def replay(rig, options=(), whole=True):
    """Replays the log from nothing, with the exchange gone. The replay also checks every snapshot there is.
    If the log is not `whole` it begins at a snapshot, and who logged in before that is not in it."""
    said = audit(rig, options)
    take_in(rig, whole)
    return said


def take_in(rig, whole=True):
    """What an audit found: rig.commands and rig.reports of each trader, rig.changes and rig.book."""
    read = lambda name: (rig.dir / f"truth.{name}").read_bytes()  # noqa: E731
    rig.commands = collections.defaultdict(list)
    programs = collections.defaultdict(list)
    for c in COMMAND.iter_unpack(read("commands")):
        if c[6] and c[3] not in programs[c[6]][-1:]:
            assert c[3] not in programs[c[6]], f"trader {c[6]}: a program that was replaced came back"
            assert c[7] == LOGIN or c[3] == 0 or not (whole or programs[c[6]]), "a new program traded without its login in the log"
            programs[c[6]].append(c[3])
        if c[7] != LOGIN or c[6] == 0:
            rig.commands[c[6]].append(c)
    rig.reports = collections.defaultdict(list)
    for r in map(Report._make, REPORT.iter_unpack(read("reports"))):
        rig.reports[r.trader].append(r)
    rig.changes = read("md")
    rig.book = [list(map(int, line.split())) for line in read("book").decode().splitlines()]


def by_reference(rig):
    """What the commands in the log mean, worked out again in Python (reference_match.py shares no code with the
    core). Every report, every change of prices and the books of all stocks have to be the same."""
    core, reports, changes = reference_match.Exchange(MOST_ORDERS), collections.defaultdict(list), []
    for c in sorted(c for who, cs in rig.commands.items() if who for c in cs):  # By time. No two have the same.
        core.apply(c)
        public = []
        for e in core.said:
            order, request, qty, price, open, trader, what, why, side, maker, stock = e
            if what == reference_match.LEVEL:
                public.append([0, side, 0, 0, price, qty, open, stock, 0, c[0]])
                continue
            reports[trader].append(e)
            if what == TRADED and not maker:
                public.append([1, side, 0, 0, price, qty, 0, stock, 0, c[0]])
        if public:
            public[-1][2] = 1
        changes += [CHANGE.pack(*x) for x in public]
    for who, mine in rig.reports.items():
        heard = [(r.order, r.request, r.qty, r.price, r.open, r.trader, r.what, r.why, r.side, r.maker, r.stock) for r in mine]
        assert heard == reports.pop(who), f"trader {who} was told something else than the rules say"
    assert not any(reports.values()), "a trader has no reports"
    assert b"".join(changes) == rig.changes, "the changes of prices are not what the rules say"
    book = [[stock, side, price, sum(o.open for o in line)] for (stock, side, price), line in core.waiting.items()]
    assert sorted(book) == rig.book, "the books are not what the rules say"
    return {"stocks_with_orders": len({x[0] for x in book}), "prices": len(book), "orders": len(core.orders)}


class Trader(threading.Thread):
    """Sends random orders and remembers all it was told. Reconnects by itself."""

    def __init__(self, port, who, seed, count, stocks=5):
        super().__init__(daemon=True)
        # Without a range of its own it trades mostly in a few stocks, and now and then in any other. So whatever a
        # test breaks, it breaks with thousands of stocks in the books.
        self.anywhere = 0 if isinstance(stocks, range) else 0.2
        self.stocks = stocks if isinstance(stocks, range) else range(LAST_STOCK - stocks + 1, LAST_STOCK + 1)
        self.stock_of = [0]  # For each command, starting at 1.
        self.ports = port if isinstance(port, list) else [port]  # More than one: tries the next after each trouble.
        self.who, self.count, self.patience = who, count, 5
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
                except (
                    OSError
                ):  # Broken connections and time-outs. macOS also says "invalid argument" for a broken one.
                    self.ports = self.ports[1:] + self.ports[:1]
                    time.sleep(0.005)
        except Exception as e:  # Shown by the main thread.
            self.error = e

    def talk(self):
        with socket.create_connection(("127.0.0.1", self.ports[0]), self.patience) as self.sock:
            self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self.data = b""
            session = self.told[-1].session if self.told else 0
            self.sock.sendall(command(LOGIN, len(self.told), self.who, target=session, program=self.program))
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
        # A cancel for the wrong stock now and then. It has to do nothing.
        stock = r.randint(1, LAST_STOCK) if r.random() < self.anywhere else r.choice(self.stocks)
        if target and r.random() < 0.95:
            stock = self.stock_of[target]
        self.stock_of.append(stock)
        return command(act, number, self.who, price, r.randint(0, 50), side, target, self.program, stock)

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


def play(rig, rnd, count, during, traders=3, stocks=5):
    crowd = [Trader(rig.port, 1 + i, rnd.randint(1, 10**6), count, stocks) for i in range(traders)]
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


def snapshot(rig, rnd):
    """Kill the exchange at every step of taking a snapshot and deleting old files, and ask for what is gone."""
    rig.kill()
    shutil.rmtree(rig.dir / "log", ignore_errors=True)
    keep = 20_000
    rig.options = ("--snapshot-ms", 0, "--delete-logs", "yes", "--keep-mb", 0, "--keep-reports", keep, "--keep-changes", 50_000)
    rig.start()
    rig.keep_deleted()
    rig.ready()
    s = call(rig.port, 9)
    for at in range(0, keep + 5000, 1000):
        s.sendall(b"".join(command(CANCEL, at + i + 1, 9) for i in range(1000)))
        answers(s, 1000)

    def ask_for_all():
        _, hello, reports = come_back(rig.port, 9)
        assert (hello.qty, hello.request) == (5000, keep + 5000), hello
        return reports

    before = ask_for_all()
    rig.watch("follower")
    how = collections.Counter()
    points = ["log-saved", "written", "saved", "named", "snapshot-deleted", "log-deleted", "after-log", "random"]

    def during():
        if point[0] == "random":
            time.sleep(rnd.uniform(0.02, 0.5))
            rig.kill()
        else:
            try:
                rig.venue.wait(0.7)
            except subprocess.TimeoutExpired:
                return
        how[point[0]] += 1
        point[0] = min(points, key=lambda p: (how[p], rnd.random()))
        die = () if point[0] == "random" else ("--die-at", point[0], "--die-on", rnd.randint(1, 3))
        rig.start(*die)

    point = ["random"]
    crowd = play(rig, rnd, 150_000, during)
    assert len(how) == len(points), how
    if rig.venue.poll() is None:
        rig.kill()  # It may still be on its way to the point where it has to die.
    rig.start()
    rig.ready()
    assert ask_for_all() == before, "a trader heard something else after the restarts"
    files = lambda: len(list((rig.dir / "log").glob("V-*.log")))  # noqa: E731
    end = time.time() + 20  # Taking the snapshots that the dead ones did not get to can take a while.
    while (left := files()) > 7 and time.time() < end:  # In use, what the last two snapshots need, and three made ahead.
        time.sleep(0.05)
    truth = settle(rig, crowd)
    made = files()
    assert left <= 7 < made / 2, f"{left} of {made} log files were still there"
    assert truth["snapshots"] > 0 and "from a snapshot" in rig.log()
    return {"kills": how, "log_files": [made, left], **truth}


def lose(rig, rnd):
    """Lose packets on one line, on both at once, and all of one line. Join late."""
    rig.watch("clean")
    rig.watch("lossy_a", "--lose-a", 300)
    rig.watch("no_a", "--lose-a", 1000, "--lose-b", 20)
    rig.watch("no_b", "--lose-a", 20, "--lose-b", 1000)
    rig.watch("lossy_both", "--lose-a", 100, "--lose-b", 100, "--lose-both", 50)

    def during():
        time.sleep(0.2)
        if len(rig.watchers) < 10:
            rig.watch(f"late_{len(rig.watchers)}", "--lose-both", 20)

    truth = settle(rig, play(rig, rnd, 60_000, during))
    seen = truth["watchers"]
    assert seen["clean"]["thrown"] == 0 and seen["lossy_both"]["asked"] > 0
    assert seen["no_a"]["thrown"] > 0 and seen["no_b"]["thrown"] > 0
    late = [w["from"] for n, w in seen.items() if n.startswith("late")]
    assert late and max(late) > 1000, f"nobody joined late: {late}"
    return truth


def rude(rig, rnd):
    """Nonsense, stolen names, replaced programs and readers who never read."""

    def say(s, act, number, who=9, target=0, program=1):
        s.sendall(command(act, number, who, target=target, program=program))

    def turned_away(act, number, why, **kw):
        s = call(rig.port)
        say(s, act, number, **kw)
        assert hear(s).why == why
        assert gone(s), "a connection that is not logged in was left open"

    rig.ready()
    turned_away(LIMIT, 1, NOT_LOGGED_IN)
    a = call(rig.port)
    say(a, LOGIN, 0)
    assert hear(a).what == WELCOME
    say(a, LIMIT, 2)
    assert hear(a).why == NUMBER_GAP
    say(a, LIMIT, 1)
    first = hear(a)
    assert first.what == ACCEPTED and first.session
    say(a, LIMIT, 1)
    assert hear(a).why == ALREADY_DONE
    turned_away(LOGIN, 1, UNKNOWN_REPORT, target=first.session + 1)
    turned_away(LOGIN, 5, UNKNOWN_REPORT, target=first.session)  # Knows more than the log.
    b = call(rig.port)
    say(b, LOGIN, 0, program=2)
    assert hear(b).what == WELCOME and hear(b).what == ACCEPTED
    say(a, LIMIT, 2)
    assert hear(a).why == TAKEN_OVER and gone(a), "a replaced program could still trade"
    turned_away(LOGIN, 0, TAKEN_OVER)
    rig.kill()
    rig.start()
    rig.ready()
    turned_away(LOGIN, 0, TAKEN_OVER)
    b = call(rig.port)
    say(b, LOGIN, 1, target=first.session, program=2)
    assert hear(b).what == WELCOME
    for number, act in ((2, BEGIN), (3, LOGIN + 2), (4, 255)):  # The first is the exchange's own mark for a start.
        say(b, act, number, program=2)
        r = hear(b)
        assert (r.request, r.what, r.why) == (number, REJECTED, BAD_COMMAND), r
        say(b, act, number, program=2)
        assert hear(b).why == ALREADY_DONE
    for number, stock in ((5, 0), (6, LAST_STOCK + 1), (7, 65535)):  # Stocks that do not exist. It says so and goes on.
        b.sendall(command(LIMIT, number, 9, program=2, stock=stock))
        r = hear(b)
        assert (r.request, r.what, r.why, r.stock) == (number, REJECTED, UNKNOWN_STOCK, stock), r
    for nonsense in (command(LIMIT, 1, 0), command(LOGIN, 0, 0), command(BEGIN, 1, 256), rnd.randbytes(4000)):
        c = call(rig.port)
        c.sendall(nonsense)
        assert gone(c), "nonsense was answered"
    # Asks for its whole history again and again, and never reads a byte of it.
    lazy = call(rig.port, buffer=4096)
    say(lazy, LOGIN, 0, who=1)
    crowd = play(rig, rnd, 20_000, lambda: time.sleep(0.05))
    truth = settle(rig, crowd)
    assert len(rig.commands[0]) == 2 and len(rig.commands[9]) == 7, "a session mark that the exchange did not write"
    return truth


def stocks(rig, rnd):
    """10,000 stocks. The exchange is killed again and again, packets are lost on both lines, and followers join late
    with a snapshot in parts. At the end the books of all stocks are the same everywhere, also in Python."""
    rig.kill()
    # So few changes are kept that whoever was away needs a snapshot.
    rig.options = ("--snapshot-ms", 50, "--keep-changes", 3000, "--keep-reports", 10**9)
    rig.start()
    rig.watch("clean")
    rig.watch("lossy", "--lose-a", 100, "--lose-b", 100, "--lose-both", 50)
    kills = 0

    def during():
        nonlocal kills
        time.sleep(rnd.uniform(0.2, 0.6))
        if len(rig.watchers) < 6:
            rig.watch(f"late_{len(rig.watchers)}", "--lose-both", 20)
        for p in rig.watchers.values():  # One of them sleeps for a while.
            p.send_signal(signal.SIGCONT)
        rnd.choice(list(rig.watchers.values())).send_signal(signal.SIGSTOP)
        rig.kill()
        kills += 1
        rig.start()
        rig.ready()  # Otherwise a slow computer would never get anything done between two kills.
        assert time.time() < end, f"after five minutes and {kills} kills the traders are not done"

    end = time.time() + 300
    crowd = play(rig, rnd, 80_000, during, traders=4, stocks=range(1, 10_001))
    for p in rig.watchers.values():
        p.send_signal(signal.SIGCONT)
    rig.ready()
    time.sleep(0.5)  # Until the new session has begun, the repair service does not answer.
    asked, parts = ask_snapshot(call(rig.ports[3]))
    truth = settle(rig, crowd)
    assert asked == rig.book, "the repair service has other books"
    truth |= by_reference(rig)
    assert truth["stocks_with_orders"] > 9_000 and parts > 2 and truth["snapshots"], truth
    assert sum(w["jumps"] for w in truth["watchers"].values()) > 0, "nobody needed a second snapshot"
    return {"kills": kills, "parts": parts, **truth}


def shards(rig, rnd):
    """Three programs side by side, each with its own stocks, log, ports and price lines. One is killed and stays
    away for a while. The other two trade on as if nothing had happened, and it goes on where it was."""
    rigs, everything = [rig], ("--keep-reports", 10**9)
    try:
        rig.ready()
        rig.kill()
        rig.options = everything
        rig.start()
        while len(rigs) < 3:
            rigs.append(Rig(rig.build, everything))
        crowds = []
        for i, r in enumerate(rigs):
            r.ready()
            r.watch("follower")
            own = range(1 + 5000 * i, 5001 + 5000 * i)
            # The same trader numbers everywhere: they mean nothing to another shard.
            crowds.append([Trader(r.port, 1 + k, rnd.randint(1, 10**6), 10**9, own) for k in range(2)])
        for t in sum(crowds, []):
            t.start()
        done = lambda: [sum(t.answered for t in crowd) for crowd in crowds]  # noqa: E731
        time.sleep(1)
        gained = []
        for _ in range(3):
            rigs[0].kill()
            time.sleep(0.2)  # What was already on its way is heard.
            before = done()
            time.sleep(1)
            after = done()
            assert after[0] == before[0], "a dead shard answered"
            assert all(b > a + 100 for a, b in zip(before[1:], after[1:], strict=True)), f"a shard stopped with another one: {before} {after}"
            gained.append([b - a for a, b in zip(before, after, strict=True)])
            rigs[0].start()
            end = time.time() + 10
            while done()[0] < after[0] + 100:
                assert time.time() < end, f"it did not go on: {rigs[0].log()}"
                time.sleep(0.01)
            time.sleep(0.3)
        for t in sum(crowds, []):
            t.count = len(t.asked) + 200
        for t in sum(crowds, []):
            t.join(30)
            assert not t.is_alive() and not t.error, t.error
        said = []
        for i, (r, crowd) in enumerate(zip(rigs, crowds, strict=True)):
            truth = settle(r, crowd) | by_reference(r)
            assert {x[0] for x in r.book} <= set(range(1 + 5000 * i, 5001 + 5000 * i)), "a stock is in the wrong shard"
            assert len(r.commands[0]) == (5 if i == 0 else 1), "a shard that nobody killed started again"
            said.append({k: truth[k] for k in ("commands", "stocks_with_orders", "orders")})
        return {"answered_while_one_was_dead": gained, "shards": said}
    finally:
        for r in rigs[1:]:
            r.close(False)


def old_command(c):
    """The same command as it was before there were stocks: one long magic number at the end."""
    return c[:44] + (0x31444D43).to_bytes(4, "little")


def version_1(rig, rnd):
    """A log, a snapshot and clients from before there were stocks. All are refused, the log with a clear message,
    and it stays as it was."""
    rig.ready()
    for port, text in ((rig.port, old_command(command(LOGIN, 0, 1))), (rig.ports[3], (0x31544B50).to_bytes(4, "little") + bytes(60))):
        s = call(port)
        s.sendall(text)
        assert gone(s), "an old client was answered"
    assert "from before there were stocks" in rig.log(), rig.log()
    rig.kill()
    rig.options = ("--snapshot-ms", 0)
    rig.start()
    rig.ready()
    s = call(rig.port, 1)
    for at in range(1, 15_001, 100):  # More than a file holds.
        s.sendall(b"".join(command(LIMIT, i, 1) for i in range(at, at + 100)))
        answers(s, 100)
    log = rig.dir / "log"
    end = time.time() + 10
    while not list(log.glob("*.snapshot")) and time.time() < end:
        time.sleep(0.01)
    rig.kill()
    records = [reference.record(old_command(r[-1]), *r[:7]) for r in reference.records(log, "V")]
    bent = bytearray(b"".join(records))
    bent[len(bent) // 2] ^= 4
    half = len(records) // 2
    logs = {  # Which files there are. A spare one is all zeros.
        "whole": {1: b"".join(records), 2: b"", 3: b""},
        "damaged": {1: bent, 2: b""},
        "damaged in its first record": {1: b"\x01" + bent[1:]},
        "the first file was deleted": {2: b"".join(records[half:]), 3: b""},
    }
    for name, files in logs.items():
        for f in log.glob("V-*.log*"):
            f.unlink()
        for number, data in files.items():
            (log / f"V-{number:08}.log").write_bytes(data + bytes((4 << 20) - len(data)))
        everything = lambda: {f.name: f.read_bytes() for f in log.iterdir()}  # noqa: E731
        before = everything()
        for more in ((), ("--snapshots", "no")):
            rig.errors.truncate(0)
            rig.start(*more)
            assert rig.venue.wait(10) == 1 and "this log is from before there were stocks" in rig.log(), f"{name}: {rig.log()}"
            assert everything() == before, f"{name}: it changed a log that it can not read"
    return {"records": len(records), "logs": list(logs)}


def crowd(rig, rnd):
    """More idle connections than the exchange will hold, on both ports. Trading and changing log files go on."""
    rig.ready()
    trader, number = call(rig.port, 1), 0
    idle = []
    for i in range(2 * (MOST_CONNECTIONS + 50)):
        idle.append(call((rig.port, rig.ports[3])[i % 2]))
        if i % 50 == 0:  # Where connecting is slow, the trader would be cut off as silent.
            number += 1
            trader.sendall(command(LIMIT, number, 1))
            answers(trader, 1)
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
    rig.venue = rig.run("venue", "--dir", rig.dir / "other", files="-n 300")
    assert rig.venue.wait(10) == 1 and "may not open" in rig.log()
    return {
        "open": len(idle),
        "turned_away": turned_away,
        "log_files": files,
        "slowest_100_ms": round(worst, 1),
        "commands": truth["commands"],
    }


def question(kind, first=0, count=0, session=0, spot=0):
    h = PACKET.pack(PACKET_MAGIC, count, kind, first, session, 0, 0, 1, 0, spot, 0, 0)[:-4]
    return h + struct.pack("<I", zlib.crc32(h))


def packet(m):
    """The head of a packet and what follows it, both checked."""
    h, body = Packet._make(PACKET.unpack_from(m)), m[PACKET.size :]
    assert h.magic == PACKET_MAGIC and zlib.crc32(m[: PACKET.size - 4]) == h.head and zlib.crc32(body) == h.crc, "a damaged packet"
    return h, body


def ask(s, q):
    """Asks a repair service, and gives its answer as bytes."""
    s.sendall(q)
    head = read(s, PACKET.size)
    return head + read(s, Packet._make(PACKET.unpack(head)).count * CHANGE.size)


def ask_snapshot(s):
    """All books, asked for in as many parts as it takes. As [stock, side, price, quantity]. And the number of parts."""
    book, spot, session, parts = [], 0, 0, 0
    while True:
        h, body = packet(ask(s, question(ASK_SNAPSHOT, session=session, spot=spot)))
        assert h.kind == SNAPSHOT and h.spot == spot, "the answer is for another question"
        session, part = h.session, [CHANGE.unpack(x) for x in batched(body, CHANGE.size)]
        book += [[c[7], c[1], c[4], c[5]] for c in part]
        parts += 1
        if not part or part[-1][2]:
            return book, parts
        stock, side, price, _ = book[-1]
        spot = (stock << 32 | side << 30 | price) + 1


def batched(data, size):
    return (data[i : i + size] for i in range(0, len(data), size))


def flood(rig, rnd, levels=60_000):
    """Clients ask for snapshots, some for thousands of them, and read none. Others ask politely, for all of the
    15 parts. Meanwhile a trader's orders are answered as always."""
    # A small rented Mac has no network memory for 400 of them. TCP then waits up to 20 s to try again.
    many = 100 if sys.platform == "darwin" and os.environ.get("CI") else 400
    rig.ready()
    s = call(rig.port, 1)
    for at in range(0, levels, 1000):
        s.sendall(b"".join(command(LIMIT, at + i + 1, 1, price=1 + at + i, stock=1 + i % 10) for i in range(1000)))
        answers(s, 1000)

    def memory():
        return int(subprocess.check_output(["ps", "-o", "rss=", "-p", str(rig.venue.pid)])) // 1024

    class Polite:
        """Cut off, it comes back and asks again, as FeedNode does. All of that counts as waiting."""

        def __init__(self):
            self.sock = call(rig.ports[3])

        def ask(self):
            t = time.time()
            while True:
                try:
                    self.sock.settimeout(20)
                    book, parts = ask_snapshot(self.sock)
                    assert (len(book), parts) == (levels, 15) and book == sorted(book)
                    return (time.time() - t) * 1000
                except (AssertionError, ConnectionError):
                    self.sock = call(rig.ports[3])

    polite = Polite()
    alone, before, waits, orders = min(polite.ask() for _ in range(5)), memory(), [], []
    # Small buffers, because the machine's network memory is shared.
    bad = [call(rig.ports[3], buffer=8192) for _ in range(many)]
    late = Polite()
    for b in bad:
        b.sendall(question(ASK_SNAPSHOT))
    last_in_line = late.ask()  # Everyone else came first and asked first.
    # Up to 400 answers for people who are cut off after 50 ms, 33 at a time, and the work of making them.
    assert last_in_line < 1500 + len(bad) * alone, f"who came last waited {last_in_line:.0f} ms"
    for b in bad:
        b.close()
    bad = []
    for _ in range(many // 2):
        b = call(rig.ports[3], buffer=8192)
        ask_snapshot(b)  # The exchange must not keep the room this took.
        polite.ask()
        bad.append(b)
    s, *_ = come_back(rig.port, 1)  # It was silent for so long that the exchange has closed it.
    most, began = memory(), time.time()
    for b in bad:
        try:
            b.sendall(question(ASK_SNAPSHOT) * 1000)
        except OSError:  # On a slow machine the first ones were silent for too long meanwhile.
            pass
    while time.time() - began < 2:
        waits.append(polite.ask())
        t = time.time()
        s.sendall(command(CANCEL, levels + len(orders) + 1, 1))  # Of nothing, so the books stay the same.
        answers(s, 1)
        orders.append((time.time() - t) * 1000)
        most = max(most, memory())
        time.sleep(0.01)
    assert most - before < 200, f"the exchange grew from {before} to {most} MB"
    middle = statistics.median(waits)
    assert middle < 300, f"a polite client waited {middle:.0f} ms"
    assert statistics.median(orders) < 20, f"an order took {statistics.median(orders):.0f} ms"
    show = {"alone": alone, "last_in_line": last_in_line, "median": middle, "worst": max(waits)}
    return {"memory_mb": [before, most], "polite_ms": {k: round(v, 1) for k, v in show.items()}, "order_ms": round(statistics.median(orders), 2)}


SPAM = """
import select, socket, sys, time
sys.path.insert(0, sys.argv[1])
from venue import LIMIT, LOGIN, call, command
port, count, logged_in = map(int, sys.argv[2:])
def open_one(i):
    s = call(port)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)  # All sockets share the machine's network memory.
    if logged_in:
        s.sendall(command(LOGIN, 0, 2 + i))
    s.setblocking(False)
    return s
line = {i: open_one(i) for i in range(count)}
text = [command(LIMIT, 0 if logged_in else 1, 2 + i % 250) * 1300 for i in range(count)]
at = [0] * count
print("ready", flush=True)
end = time.time() + 5
while time.time() < end:
    for i, s in line.items():
        try:
            try:
                while s.recv(65536):
                    pass
            except BlockingIOError:
                pass
            at[i] = (at[i] + s.send(text[i][at[i] :])) % len(text[i])
        except BlockingIOError:
            pass
        except OSError as e:
            if e.errno == 55:  # The whole machine is short of buffers.
                continue
            s.close()
            try:
                line[i], at[i] = open_one(i), 0
            except OSError:
                pass
"""


def spam(rig, rnd):
    """Hundreds of connections send commands without a pause. Half the time they never log in. Then they do,
    each as another trader, and send numbers that are used up."""
    rig.ready()
    s, number, middle = call(rig.port, 1), 0, {}
    for name, count, logged_in in (("alone", 0, 0), ("strangers", 500, 0), ("traders", 250, 1)):
        if count:
            command_line = [sys.executable, "-c", SPAM, Path(__file__).parent, rig.port, count, logged_in]
            other = subprocess.Popen([str(x) for x in command_line], stdout=subprocess.PIPE)
            other.stdout.readline()
        took, end = [], time.time() + 3
        while time.time() < end:
            number += 1
            t = time.time()
            s.sendall(command(LIMIT, number, 1))
            answers(s, 1)
            took.append((time.time() - t) * 1000)
        middle[name] = [round(x, 2) for x in (statistics.median(took), max(took))]
        if count:
            assert other.wait() == 0
        assert middle[name][0] < 20, f"an honest trader's orders took {middle}"
    return {"median_and_worst_ms": middle}


ALL_BACK = """
import json, select, sys, time
sys.path.insert(0, sys.argv[1])
from venue import LOGIN, REPORT, call, command
port, traders = map(int, sys.argv[2:])
socks = {call(port): who for who in range(1, traders + 1)}
got, first, last = [dict.fromkeys(socks.values(), x) for x in (0, b"", b"")]
print("ready", flush=True)
sys.stdin.readline()
for s, who in socks.items():
    s.sendall(command(LOGIN, 0, who))
heard = turn = time.monotonic()
longest = 0  # Of our own turns. With nothing to read one takes 5 ms, so this does not depend on what the exchange does.
while socks:
    ready = select.select(list(socks), [], [], 0.005)[0]
    now = time.monotonic()
    longest, turn = max(longest, now - turn), now
    heard = now if ready else heard
    if now - heard > 5:
        break
    for s in ready:
        who = socks[s]
        try:
            more = s.recv(1 << 20)
        except ConnectionError:
            more = b""
        got[who] += len(more)
        first[who] = first[who] or more[:REPORT.size]
        last[who] = (last[who] + more[-REPORT.size:])[-REPORT.size:]
        if not more or len(first[who]) == REPORT.size and got[who] >= (REPORT.unpack(first[who])[3] + 1) * REPORT.size:
            del socks[s]
reports = lambda who: got[who] // REPORT.size - 1
print(json.dumps([[reports(who), REPORT.unpack(last[who])[0] if reports(who) > 0 else 0, who in socks.values()] for who in got]), flush=True)
print(longest * 1000, flush=True)
"""


def all_come_back(rig, traders, history, again=4):
    """How long each order of the one at work took before and during that, how long that took, and the longest pause of those who read, in ms."""
    worker = traders + 1 + again  # Another one each time: its orders are numbered from 1.
    # Another program, or the one at work would wait for those who read, and not only for the exchange.
    command_line = [sys.executable, "-c", ALL_BACK, Path(__file__).parent, rig.port, traders]
    back = subprocess.Popen([str(x) for x in command_line], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        assert back.stdout.readline() == "ready\n", "those who come back could not connect"
        s, number, waits = call(rig.port, worker), 0, {"before": [], "during": []}

        def look(when):
            nonlocal number
            number += 1
            t = time.time()
            s.sendall(command(CANCEL, number, worker))
            answers(s, 1)
            waits[when].append((time.time() - t) * 1000)

        for _ in range(1000):
            look("before")
        began = time.time()
        back.stdin.write("go\n")
        back.stdin.flush()
        while not select.select([back.stdout], [], [], 0)[0]:
            look("during")
        took = time.time() - began
        heard, pause = json.loads(back.stdout.readline()), float(back.stdout.readline())
    finally:
        back.kill()
        back.communicate()
    assert rig.venue.poll() is None, rig.log()
    assert not any(silent for *_, silent in heard), f"nobody was told anything for 5 s: {heard}"
    cut = [n for n, *_ in heard if n < history]
    if cut and pause > 40 and again:
        return all_come_back(rig, traders, history, again - 1)
    assert not cut, f"{len(cut)} of {traders} were cut off in the middle, after {min(cut)} to {max(cut)} of {history} reports, and the longest pause of those who read was {pause:.0f} ms"
    assert heard == [[history, history, False]] * traders, heard
    return waits, took, pause


def all_back(rig, rnd, traders=40, history=100_000):
    """Many traders with a long history come back at the same moment, know nothing, and read as fast as they can. Nobody
    is cut off in the middle. While much waits to be sent, the exchange closes on who takes nothing for 50 ms (kHurry in venue_net.hpp).
    So if somebody was cut off and the program that reads was held up for as long itself, it says nothing, and they come back once more.
    How long a trader at work has to wait meanwhile is only shown: a busy machine can pause anything."""
    rig.kill()
    # With files of 1 MB most of the time goes into opening 300 of them.
    rig.options = ("--file-mb", 64, "--snapshots", "no", "--keep-reports", history)
    rig.start()
    rig.ready()
    for who in range(1, traders + 1):
        s = call(rig.port, who)
        for at in range(0, history, 1000):
            s.sendall(b"".join(command(CANCEL, at + i + 1, who) for i in range(1000)))
            answers(s, 1000)
        s.close()
    waits, took, pause = all_come_back(rig, traders, history)
    assert waits["during"], "nobody was at work meanwhile"
    middle = {k: round(statistics.median(v), 2) for k, v in waits.items()}
    show = {"seconds": round(took, 2), "answered_meanwhile": len(waits["during"])}
    return {**show, "median_ms": middle, "worst_ms": {k: round(max(v), 1) for k, v in waits.items()}}


def hung(rig, rnd):
    """A program hangs until its connection is closed. A new one takes its place. Then the old one wakes up."""
    rig.ready()
    options = ("--role", "move", "--trader", 1, "--rate", 100)
    old = rig.run("venue_client", *options, stdout=subprocess.DEVNULL)
    time.sleep(1)
    old.send_signal(signal.SIGSTOP)
    new = rig.run("venue_client", *options, stdout=subprocess.DEVNULL)
    try:
        time.sleep(6.5)
        assert new.poll() is None, "the new one never got going"
        old.send_signal(signal.SIGCONT)
        assert old.wait(5) == 1 and "another program is using" in rig.log()
        time.sleep(0.5)
        assert new.poll() is None, "the old program stopped its replacement"
    finally:
        for p in (old, new):
            p.kill()
            p.wait()
    rig.kill()
    return rig.audit()


def forgotten(rig, rnd):
    """A trader's program starts again and its oldest reports are no longer kept. It stops and says why, or, if it
    was told to, goes on without them. Then it owns orders that it never heard of, and finds and cancels them all."""
    rig.kill()
    rig.options = ("--keep-reports", 1000)
    rig.start()
    rig.ready()
    s = call(rig.port, 1)
    for at in range(1, 2001, 100):  # Far fewer at once than are kept.
        s.sendall(b"".join(command(LIMIT if i <= 30 else CANCEL, i, 1, price=i, stock=1 + i % 30 * 500) for i in range(at, at + 100)))
        answers(s, 100)
    options = ("--role", "move", "--trader", 1, "--count", 10)
    stops = rig.run("venue_client", *options, stdout=subprocess.PIPE, text=True)
    assert stops.wait(10) == 1
    why = "the exchange no longer keeps reports 1 to 1000 of this trader"
    assert why in rig.log(), rig.log()
    goes_on = rig.run("venue_client", *options, "--lost-reports", "go-on", stdout=subprocess.PIPE, text=True)
    said, _ = goes_on.communicate(timeout=10)
    assert goes_on.returncode == 0 and json.loads(said)["answered"] == 10, rig.log()
    assert "without reports 1 to 1000" in rig.log() and "canceling 30 orders" in rig.log(), rig.log()
    rig.kill()
    truth = rig.audit()
    assert rig.book == [], "an order that nobody knows of is still open"
    return truth


def other_options(rig, rnd):
    """The exchange starts again and is told to keep more reports than before, then fewer. Its old snapshots are still
    good, and the replay of the whole log says so. A damaged one is only reported: no start would use it."""
    rig.kill()
    rig.options = ("--keep-reports", 1000, "--snapshot-ms", 0)
    rig.start()
    rig.ready()
    s = call(rig.port, 1)
    for at in range(1, 15_001, 100):  # More than a file holds.
        s.sendall(b"".join(command(CANCEL, i, 1) for i in range(at, at + 100)))
        answers(s, 100)
    snapshots = lambda: sorted((rig.dir / "log").glob("*.snapshot"))  # noqa: E731
    end = time.time() + 10
    while not snapshots() and time.time() < end:
        time.sleep(0.01)
    rig.kill()
    for keep in (100_000, 10):
        rig.options = ("--keep-reports", keep)
        rig.start()
        rig.ready()
        s, hello, reports = come_back(rig.port, 1)
        # What the snapshot no longer has does not come back. From there on all are kept.
        assert len(reports) == 10 if keep == 10 else 1000 < len(reports) < 15_000, len(reports)
        s.sendall(command(CANCEL, hello.order + 1, 1))
        answers(s, 1)
        rig.kill()
        truth = rig.audit()
        assert (truth["snapshots"], truth["unused"]) == (1, 0), rig.log()
    raw = bytearray(snapshots()[0].read_bytes())
    raw[len(raw) // 2] ^= 1
    snapshots()[0].write_bytes(raw)
    truth = rig.audit()
    assert (truth["snapshots"], truth["unused"]) == (1, 1), truth
    return truth


def audited(rig, rnd):
    """The log is audited again and again while the exchange writes orders to it and takes snapshots. No good snapshot
    may be called wrong, and all that the audit writes down has to end at the same command."""
    rig.kill()
    rig.options = ("--snapshot-ms", 300)
    rig.start()
    rig.ready()
    crowd = [Trader(rig.port, 1 + i, rnd.randint(1, 10**6), 10**9) for i in range(2)]
    for t in crowd:
        t.start()
    # Of each audit: the time of its last command, when it was done, and how many snapshots it saw. It goes on until a
    # snapshot was taken meanwhile, and no longer: each snapshot makes an audit longer, and during one none is deleted.
    seen, names, end = [], set(), time.time() + 60
    while len(seen) < 3 or len(names) < 2:
        assert time.time() < end, f"after a minute there were {len(seen)} audits and {len(names)} snapshots"
        assert rig.venue.poll() is None, f"the exchange stopped: {rig.log()}"
        for t in crowd:
            if t.error:
                raise t.error
        names |= {f.name for f in (rig.dir / "log").glob("V-*.snapshot")}
        if not names:
            time.sleep(0.01)
            continue
        truth = audit(rig, rig.options)  # Fails if it says that a snapshot is wrong.
        done = now_ns()
        assert truth["snapshots"] and not truth["unused"], truth
        last = (rig.dir / "truth.commands").read_bytes()[-COMMAND.size :]
        seen.append((COMMAND.unpack(last)[0], done, truth["snapshots"]))
    for t in crowd:
        t.count = len(t.asked) + 200
    for t in crowd:
        t.join(30)
        assert not t.is_alive() and not t.error, t.error
    take_in(rig)
    by_reference(rig)  # What the last audit wrote down while the others went on.
    truth = settle(rig, crowd)
    # An audit during which nothing was written proves nothing.
    times = [c[0] for cs in rig.commands.values() for c in cs]
    meanwhile = [sum(last < t < done for t in times) for last, done, _ in seen]
    assert all(meanwhile), f"commands that came while an audit was at work: {meanwhile}"
    return {"came_meanwhile": meanwhile, "snapshots_seen": [n for *_, n in seen], **truth}


def power(rig, rnd):
    """The machine loses power, again and again. At most the last second may be gone, and the exchange must start."""
    rig.kill()
    build = ["c++", "-std=c++20", "-pthread", "-march=native", "-O1", "-include", "tests/disk_copy.h"]
    subprocess.run(
        [*build, "src/venue.cpp", "-o", rig.build.resolve() / "venue_disk_copy"], cwd=BUILD.parent, check=True
    )
    shutil.rmtree(rig.dir / "log", ignore_errors=True)
    log, copy = rig.dir / "log", rig.dir / "disk"
    copy.mkdir()
    environment = {**os.environ, "DISK_COPY": str(copy)}
    rig.options = ("--snapshot-ms", 0, "--delete-logs", "yes", "--keep-mb", 0, "--keep-reports", 10_000, "--keep-changes", 10_000)
    rig.keep_deleted()

    def start():
        options = ("--dir", log, "--file-mb", 1, *rig.options)
        rig.venue = rig.run("venue_disk_copy", *options, env=environment, stdout=subprocess.DEVNULL)
        rig.ready()

    def say(n):
        nonlocal number
        s.sendall(b"".join(command(LIMIT, number + i + 1, 1) for i in range(n)))
        answers(s, n)
        number += n
        told.append((time.time(), number))

    safe, cuts = 0, ("quiet", "busy", "quiet", "busy", "stopped")
    for when in cuts:
        start()
        s, hello, _ = come_back(rig.port, 1)
        number, told = hello.order, [(0, hello.order)]
        assert number >= safe, f"{safe - number} commands from before the last second are gone"
        # A little more than one file holds, and then so few that the next file is not full for a long time.
        for _ in range(12):
            say(1000)
        end = time.time() + rnd.uniform(1.6, 3)
        while time.time() < end:
            say(1000 if when == "busy" else 1)
            time.sleep(0.01)
        if when == "stopped":  # Asked to stop first. Then nothing at all may be gone.
            rig.venue.terminate()
            assert rig.venue.wait(10) == 0
            safe = number
        else:
            rig.kill()
            safe = max(n for t, n in told if t < time.time() - 1.5)  # Half a second for the disk itself.
        rig.bring_back(lambda name: rnd.random() < 0.5)  # What was deleted may be back.
        for f in log.glob("V-*[gt]"):
            saved = copy / str(f.stat().st_ino)
            size = f.stat().st_size  # The copy can be longer: Linux gives a new file the number of a deleted one.
            f.write_bytes((saved.read_bytes() if saved.exists() else b"")[:size].ljust(size, b"\0"))
            saved.write_bytes(f.read_bytes())
    start()
    time.sleep(0.2)
    rig.kill()
    truth = rig.audit()
    assert len(rig.commands[1]) == safe
    # A file finished long ago that can not be read, or not all of it, is no power cut. Then it must not start,
    # except from a snapshot, which has no need of that file.
    first = log / "V-00000001.log"
    first.chmod(0)
    if not os.access(first, os.R_OK):  # Root may read anything.
        rig.venue = rig.run("venue", "--dir", log, "--file-mb", 1, "--snapshots", "no")
        assert rig.venue.wait(10) == 1, "it started without the beginning of its log"
    first.chmod(0o644)
    first.write_bytes(first.read_bytes()[:500_000].ljust(first.stat().st_size, b"\0"))
    rig.venue = rig.run("venue", "--dir", log, "--file-mb", 1, "--snapshots", "no")
    assert rig.venue.wait(10) == 1, "it started with a hole in its log"
    rig.start()
    rig.ready()
    assert come_back(rig.port, 1)[1].order == safe
    rig.kill()
    # But not from a damaged one.
    for f in log.glob("V-*.snapshot"):
        whole = f.read_bytes()
        f.write_bytes(whole[:-1] + bytes([whole[-1] ^ 1]))
    rig.start()
    assert rig.venue.wait(10) == 1, "it started without a good snapshot, and with a hole in its log"
    return {"cuts": len(cuts), "commands": truth["commands"], "snapshots": truth["snapshots"]}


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


ALL = (kill, snapshot, lose, stocks, shards, version_1, rude, hung, forgotten, other_options, audited, power, crowd, all_back, spam, flood, sweep)
TESTS = {test.__name__: test for test in ALL}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--build", type=Path, default=BUILD)
    parser.add_argument("--keep", action="store_true", help="keep each run's files")
    options = parser.parse_args()
    resource.setrlimit(
        resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1])
    )  # For our own sockets.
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
