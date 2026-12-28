"""Clients that know nothing but Nasdaq's documents trade on the real exchange.

    python3 tests/nasdaq_trade.py                  everything below, about three minutes
    python3 tests/nasdaq_trade.py quiet kills      only these
    python3 tests/nasdaq_trade.py --seed 7 --seconds 60 kills

    rules     one client, one thing after another, and the exact answer to each
    quiet     four traders on `venue`, nothing breaks
    restart   the same, while `venue` and nasdaq_gate are killed and come back
    kills     the same on two machines, while whole machines, or only one program on them, are killed

In all but the first, connections break after any number of bytes, and the packets with prices are
lost, doubled and late on both lines. The clients are those of nasdaq_client.py, unchanged. At the end

  - every client has had an answer to all it sent, and nothing it could not have expected,
  - each trade was told to both sides and to the public, with the same number, price and quantity,
  - the orders in the books built from ITCH are those that the clients think they have, one by one,
  - the books are those that the exchange works out from its log (venue --audit),
  - a listener who comes after the day, and one who asks the other machine, get the same bytes under the
    same numbers, and so does every client that logs in again and asks for everything.
"""

import argparse
import collections
import datetime
import random
import selectors
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zoneinfo
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import pair
import venue
from nasdaq_client import ItchListener, OuchSession
from nasdaq_reference import decode, encode

BUILD = Path(__file__).parent.parent / "build"
GROUPS = "239.192.7.1", "239.192.7.2"
MARKET = 0x7FFFFFFF
STOCKS = {1: "AAPL", 2: "MSFT", 7: "BRK.A", 300: "ZVZZT"}
USERS = {"ALPHA": (11, "secret", "FRMA"), "BRAVO": (12, "pass word"[:4], "FRMB"), "CARLO": (13, "x", "FRMC"), "DELTA": (255, "0123456789", "FRMD")}


class Cutter(threading.Thread):
    """Carries bytes to one gate and back in odd pieces, and breaks each connection after some number of them."""

    def __init__(self, target, seed, most):
        super().__init__(daemon=True)
        self.server = socket.create_server(("127.0.0.1", 0))
        self.port, self.target, self.most, self.random = self.server.getsockname()[1], target, most, random.Random(seed)
        self.over, self.cuts = False, 0
        self.start()

    def run(self):
        select, links, left = selectors.DefaultSelector(), {}, {}
        select.register(self.server, selectors.EVENT_READ)

        def drop(a):
            b = links[a]
            for s in (a, b):
                select.unregister(s), links.pop(s), left.pop(s), s.close()

        while not self.over:
            for key, _ in select.select(0.01):
                a = key.fileobj
                if a is self.server:
                    a = self.server.accept()[0]
                    try:
                        b = socket.create_connection(("127.0.0.1", self.target), 1)
                    except OSError:
                        a.close()
                        continue
                    links[a], links[b] = b, a
                    for s in (a, b):
                        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                        s.settimeout(5)
                        select.register(s, selectors.EVENT_READ)
                        left[s] = self.random.randint(1, self.most) if self.most else 10**18
                elif a in links:
                    try:
                        data = a.recv(self.random.choice([1, 3, 50, 1000, 65536]))[: left[a]]
                        if not data:
                            raise OSError
                        links[a].sendall(data)
                        left[a] -= len(data)
                        if not left[a]:
                            self.cuts += 1
                            raise OSError
                    except OSError:
                        if a in links:
                            drop(a)
        for a in list(links):
            if a in links:
                drop(a)
        self.server.close()


class Weather(threading.Thread):
    """Hears both lines and hands their packets to one listener: some lost on both, some twice, some late."""

    def __init__(self, ports, to, seed, loss):
        super().__init__(daemon=True)
        self.ports, self.to, self.random, self.loss, self.over = ports, to, random.Random(seed), loss, False
        self.lines = [multicast(g, p) for g, p in zip(GROUPS, ports)]
        self.seen, self.lost = {}, 0
        self.packets = [0, 0]  # What came on each line.
        self.start()

    def run(self):
        out, late, select = socket.socket(socket.AF_INET, socket.SOCK_DGRAM), [], selectors.DefaultSelector()
        for s in self.lines:
            select.register(s, selectors.EVENT_READ)
        while not self.over:
            for key, _ in select.select(0.01):
                try:
                    packet = key.fileobj.recv(65536)
                except OSError:
                    continue
                if not packet:
                    continue  # macOS hands out an empty one now and then when a sender was killed.
                self.packets[self.lines.index(key.fileobj)] += 1
                # The same packet has the same fate on both lines, or nothing would ever be missing. But all
                # heartbeats with one number look the same, and so does each "end of session". With one fate
                # for all of them, nobody would ever hear of the end. So each of those has its own.
                head = packet[:20]
                if head[18:] in (b"\0\0", b"\xff\xff"):
                    self.seen.pop(head, None)
                if head not in self.seen:
                    self.seen[head] = self.random.random() < self.loss
                    self.lost += self.seen[head]
                    if len(self.seen) > 10_000:
                        self.seen.pop(next(iter(self.seen)))
                if self.seen[head]:
                    continue
                late.append(packet)
                if self.random.random() < 0.05:
                    late.append(packet)
            if len(late) > 1 and self.random.random() < 0.1:
                self.random.shuffle(late)
            for packet in late:
                out.sendto(packet, ("127.0.0.1", self.to))
            late.clear()


def multicast(group, port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    s.bind((group, port))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(group) + socket.inet_aton("127.0.0.1"))
    s.setblocking(False)
    return s


def not_at_midnight(minutes=6):
    """A day of ours that begins shortly before midnight in New York goes on after it. Its times are then of 24 hours and more,
    and our reader calls that odd. No exchange is open then, so a test waits until the new day is there."""
    now = datetime.datetime.now(zoneinfo.ZoneInfo("America/New_York"))
    left = 86_400 - (now.hour * 3600 + now.minute * 60 + now.second)
    if left <= minutes * 60:
        print(f"waits {left} s for midnight in New York", file=sys.stderr, flush=True)
        time.sleep(left + 1)


class Exchange:
    """The real programs: one `venue`, or two `safe` with a witness, and a nasdaq_gate beside each."""

    def __init__(self, two, seed, cut=0, loss=0.0, linger=10_000, options=("--file-mb", 16), gate_options=()):
        not_at_midnight()
        self.dir = Path(tempfile.mkdtemp(prefix="flux-nasdaq-"))
        self.two, self.machines, self.linger = two, range(2 if two else 1), linger
        self.options, self.gate_options = options, gate_options
        ports = venue.free_ports(20)
        self.peers, self.native, self.repair, self.old_lines = ports[:3], ports[3:5], ports[5:7], ports[7:9]
        self.lines, self.soup, self.asks = ports[9:11], ports[11:13], ports[13:15]
        self.gives = ports[15:17]
        self.up, self.gate = {}, {}
        self.errors = [open(self.dir / f"stderr{i}", "a") for i in range(3)]
        self.stocks, self.ended = dict(STOCKS), False
        self.write_setup()
        for i in range(3 if two else 1):
            self.start(i, "--new", "yes")
        for i in self.machines:
            self.start_gate(i)
        self.cutters = [Cutter(self.soup[i], seed + i, cut) for i in self.machines]
        self.listener = ItchListener(0, servers=[("127.0.0.1", self.asks[i]) for i in self.machines], again=0.05)
        self.weather = Weather(self.lines, self.listener.port, seed, loss)

    def write_setup(self):
        text = "# Written by a test.\n" + "".join(f"stock {n} {s}\n" for n, s in self.stocks.items())
        text += "".join(f"account {u} {p} {t} {f}  # {u}\n" for u, (t, p, f) in USERS.items()) + "end-of-day\n" * self.ended
        (self.dir / "setup.new").write_text(text)
        (self.dir / "setup.new").rename(self.dir / "setup")

    def new_setup(self):
        self.write_setup()
        for i, p in self.gate.items():
            if p.poll() is None:
                p.send_signal(signal.SIGHUP)

    def start(self, i, *options):
        self.errors[i].write(f"pair {i}: term 0 starts\n")
        self.errors[i].flush()
        if self.two:
            command = [BUILD / ("pair" if i == 2 else "safe"), "--id", i, "--listen", f"127.0.0.1:{self.peers[i]}"]
            command += ["--peers", ",".join(f"127.0.0.1:{p}" for p in self.peers), *(self.options if i < 2 else ()), *options]
        else:
            command = [BUILD / "venue", *self.options]
        if i < 2:
            command += ["--port", self.native[i], "--repair-port", self.repair[i], "--feed-port-a", self.old_lines[0], "--feed-port-b", self.old_lines[1]]
        self.up[i] = subprocess.Popen([str(x) for x in [*command, "--dir", self.dir / str(i)]], stderr=self.errors[i], stdout=subprocess.DEVNULL)

    def start_gate(self, i, *options):
        command = [BUILD / "nasdaq_gate", "--dir", self.dir / str(i), "--exchange", self.native[i], "--setup", self.dir / "setup", "--port", self.soup[i], "--ask-port", self.asks[i]]
        command += ["--feed-port-a", self.lines[0], "--feed-port-b", self.lines[1], "--linger-ms", self.linger, "--beat-ms", 100, *self.gate_options, *options]
        if self.two:
            command += ["--give-port", self.gives[i], "--other", self.gives[1 - i]]
        (self.dir / str(i)).mkdir(exist_ok=True)
        # new_setup() can come before the program has said what to do then, and it would die of it. It reads the setup anyway.
        before = signal.signal(signal.SIGHUP, signal.SIG_IGN)
        self.gate[i] = subprocess.Popen([str(x) for x in command], stderr=self.errors[i], stdout=subprocess.DEVNULL)
        signal.signal(signal.SIGHUP, before)

    def kill(self, table, i):
        assert table[i].poll() is None, f"a program died by itself: {self.log()}"
        table[i].kill()
        table[i].wait()

    def tend(self):
        """What whoever runs this has to do: a nasdaq_gate that died is started again. While it is gone its exchange
        leads on, and nobody can reach it."""
        for i in self.machines:
            if self.gate[i].poll() is not None and self.up[i].poll() is None:
                self.was_killed(self.gate, i)
                self.start_gate(i)

    def was_killed(self, table, i):
        """By us. A program that ended in any other way must not be started again as if nothing had happened."""
        assert table[i].poll() == -signal.SIGKILL, f"a program on machine {i} ended with {table[i].poll()}: {self.log()}"

    def back(self):
        """Starts what the last trouble killed. The machine that follows can lack its gateway, and nobody notices."""
        for table, start in (self.up, self.start), (self.gate, self.start_gate):
            for i, p in table.items():
                if p.poll() is not None:
                    self.was_killed(table, i)
                    start(i)

    def alive(self):
        for table in (self.up, self.gate):
            for i, p in table.items():
                assert p.poll() is None, f"a program on machine {i} died by itself: {self.log()}"

    roles, leader, led, wait, alone = pair.Rig.roles, pair.Rig.leader, pair.Rig.led, pair.Rig.wait, pair.Rig.alone

    def whole(self):
        if self.two:
            self.wait("both machines to agree", lambda: not self.alone())

    def log(self, most=600):
        return " | ".join((self.dir / f"stderr{i}").read_text()[-most:] for i in range(3))

    def session(self, user, direct=False, **more):
        ports = self.soup if direct else [c.port for c in self.cutters]
        return OuchSession([("127.0.0.1", p) for p in ports[: len(self.machines)]], user, USERS[user][1], **more)

    def audit(self, i):
        out = subprocess.run([str(BUILD / "venue"), "--dir", str(self.dir / str(i)), "--audit", str(self.dir / f"audit{i}")], capture_output=True, text=True)
        assert out.returncode == 0, out.stderr
        levels = {}
        for line in (self.dir / f"audit{i}.book").read_text().splitlines():
            stock, side, price, quantity = map(int, line.split())
            levels[stock, "BS"[side], price] = quantity
        return levels

    def close(self, keep=False):
        for t in (*self.cutters, self.weather):
            t.over = True
        for p in (*self.gate.values(), *self.up.values()):
            if p.poll() is None:
                p.kill()
            p.wait()
        if keep:
            print(f"  kept {self.dir}")
        else:
            shutil.rmtree(self.dir)


def log_in(exchange, session, seconds=30):
    """Goes on trying, as a client has to while no machine leads."""
    end = time.monotonic() + seconds
    while True:
        try:
            return session.login()
        except ConnectionError as error:
            assert time.monotonic() < end, f"{session.username} can not log in: {error}: {exchange.log()}"
            exchange.listener.poll()
            time.sleep(0.02)
            if time.monotonic() > end - seconds + 0.5:
                exchange.tend()


class Bot:
    """Does whatever OUCH allows, with orders near one price, so that they meet."""

    def __init__(self, exchange, user, seed):
        self.exchange, self.random = exchange, random.Random(f"{user} {seed}")
        self.session, self.firm = exchange.session(user), USERS[user][2]
        self.sent, self.breaks, self.why, self.blocked = collections.Counter(), 0, collections.Counter(), False
        self.asked = {}  # What each order was to be.
        log_in(exchange, self.session)

    def step(self, quiet=False):
        try:
            self.session.poll()
            if not quiet and len(self.session.pending) < 20:
                self.act()
        except ConnectionError as error:
            self.breaks += 1
            self.why[str(error)] += 1
            log_in(self.exchange, self.session)

    def price(self):
        return 1_000_000 + 100 * self.random.randint(-10, 10)

    def alive(self):
        return [(key, o) for key, o in self.session.orders.items() if o["open"]]

    def act(self):
        s, r = self.session, self.random
        index = r.choice([0, 0, 0, 3])
        channel = [["UserRefIdx", index]] if index else []
        alive = self.alive()
        what = r.choices(["enter", "replace", "cancel", "less", "modify", "mass", "block", "query", "wrong"], [50, 20, 12, 8, 4, 0.5, 0.5, 1, 4])[0]
        if len(alive) > 60:
            what = "cancel"
        self.sent[what] += 1
        if what == "enter":
            kind = r.choices(["day", "ioc", "market", "post", "named"], [50, 15, 5, 20, 10])[0]
            more = dict(cl_ord_id=f"{s.username} {r.randint(0, 999)}")
            options = list(channel)
            if kind == "ioc" or kind == "market" and r.random() < 0.5:
                more["time_in_force"] = "3"
            if kind == "post":
                options.append(["PostOnly", "P"])
            if kind == "named":
                more["display"] = "A"
            if r.random() < 0.2:
                options.append(["GroupID", r.randint(1, 3)])
            if options:
                more["appendage"] = options
            if r.random() < 0.1:
                s.last_ref[index] = s.last_ref.get(index, 0) + r.randint(1, 1000)  # Holes are allowed.
            s.enter(r.choice("BBSTE" if r.random() < 0.5 else "BS"), r.randint(1, 1000), r.choice(list(self.exchange.stocks.values())), MARKET if kind == "market" else self.price(), **more)
        elif what == "wrong":
            bad = r.choice([dict(symbol="NOSUCH"), dict(price=0), dict(time_in_force="5"), dict(display="N"), dict(cross_type="O")])
            fields = dict(side="B", quantity=5, symbol="AAPL", price=1000) | bad
            s.enter(fields.pop("side"), fields.pop("quantity"), fields.pop("symbol"), fields.pop("price"), **fields)
        elif what == "mass":
            fields = dict(firm=self.firm, symbol=r.choice(["", "AAPL"]))
            options = list(channel) + r.choice([[], [["Side", r.choice("BSTE")]], [["GroupID", r.randint(1, 3)]]])
            s.send("Mass Cancel Request", user_ref_num=s.new_ref(index), **fields, **({"appendage": options} if options else {}))
        elif what == "block":
            self.blocked = not self.blocked
            s.send("Disable Order Entry Request" if self.blocked else "Enable Order Entry Request", user_ref_num=s.new_ref(index), firm=self.firm, **({"appendage": channel} if channel else {}))
        elif what == "query":
            s.send("Account Query Request", **({"appendage": channel} if channel else {}))
        elif alive:
            (index, ref), order = r.choice(alive)
            channel = [["UserRefIdx", index]] if index else []
            more = {"appendage": channel} if channel else {}
            total = order["done"] + order["open"]
            busy = any(ref in (f.get("orig_user_ref_num"), f.get("user_ref_num")) and i == index for (_, i, _), f in s.pending.items())
            if busy:
                return  # Two requests about one order can not both be answered.
            if what == "replace":
                if r.random() < 0.1:
                    more["appendage"] = channel + [["PostOnly", "P"]]
                s.replace(ref, max(1, total + r.randint(-300, 300)), order["price"] if r.random() < 0.3 else self.price(), **more)
            elif what == "cancel":
                s.cancel(ref, **more)
            elif total > 1:
                if what == "less":
                    s.cancel(ref, r.randint(1, total - 1), **more)
                elif order["side"] != "B":
                    s.send("Modify Order Request", user_ref_num=ref, side=r.choice("STE"), quantity=r.randint(max(1, total - 5), total), **more)


def raw(exchange, user, on=None):
    """All the messages of one account, from the first, as bytes. Asked for by hand, to see every bit.
    From whichever machine leads, or only from machine `on`."""
    end = time.monotonic() + 20
    while True:
        for port in exchange.soup[: len(exchange.machines)] if on is None else [exchange.soup[on]]:
            try:
                with socket.create_connection(("127.0.0.1", port), 2) as s:
                    s.sendall(encode("soup", "Login Request Packet", dict(username=user, password=USERS[user][1], requested_session="", requested_sequence_number=1)))
                    s.settimeout(0.7)
                    data, out = b"", []
                    try:
                        while more := s.recv(1 << 16):
                            data += more
                    except TimeoutError:
                        pass
                    at = 0  # To cut off what was read would copy the rest each time, and a day has 100,000 messages.
                    while len(data) - at >= 2:
                        n = struct.unpack_from(">H", data, at)[0]
                        if at + 2 + n > len(data):
                            break  # The gateway hung up in the middle of it, so nobody was told this one.
                        if data[at + 2 : at + 3] == b"S":
                            out.append(data[at + 3 : at + 2 + n])
                        at += 2 + n
                    if out:
                        return out
            except OSError:
                pass
        assert time.monotonic() < end, f"nobody answers {user}: {exchange.log()}"
        time.sleep(0.05)


def ask_all(exchange, i, name, count):
    """Every ITCH message by asking machine i, as bytes."""
    s, out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM), []
    s.bind(("127.0.0.1", 0))
    s.settimeout(0.5)
    end = time.monotonic() + 30
    while len(out) < count:
        s.sendto(encode("mold", "Request Packet", dict(session=name, sequence_number=len(out) + 1, requested_message_count=1000)), ("127.0.0.1", exchange.asks[i]))
        try:
            f = decode("mold", s.recv(65536), "Downstream Packet")[1]
        except TimeoutError:
            assert time.monotonic() < end, f"machine {i} does not answer: {exchange.log()}"
            continue
        if f["sequence_number"] == len(out) + 1:
            out += [bytes.fromhex(m) for m in f["messages"]]
    return out[:count]


def settle(exchange, bots, seconds=40):
    """Waits until everybody has every answer, and the listener every price."""
    listener, end = exchange.listener, time.monotonic() + seconds
    calm = 0
    while calm < 20:
        before = [b.session.next for b in bots] + [listener.next]
        for b in bots:
            b.step(quiet=True)
        listener.poll(0.02)
        waiting = any(b.session.pending for b in bots) or not listener.complete and listener.next < listener.end
        calm = 0 if waiting or before != [b.session.next for b in bots] + [listener.next] else calm + 1
        assert time.monotonic() < end, f"no answer to {[list(b.session.pending.items())[:3] for b in bots]}, or prices missing after {listener.next}: {exchange.log()}"


def compare(exchange, bots, others=None):
    """`others` is a stock that the setup does not name, where people trade in the exchange's own format. The public calls
    it "#1" then. Only its trades and orders are known to nobody here."""
    listener, numbers = exchange.listener, {s: n for n, s in exchange.stocks.items()} | ({f"#{others}": others} if others else {})
    for b in bots:
        assert not b.session.problems, f"{b.session.username}: {b.session.problems[:5]}"
    assert not listener.problems, listener.problems[:5]
    # Each trade has two sides and is public.
    sides, orders, times = collections.defaultdict(list), {}, {}
    for b in bots:
        s = b.session
        for (key, ref), o in s.orders.items():
            if o["open"]:
                orders[o["reference"]] = o["symbol"], "B" if o["side"] == "B" else "S", o["price"], o["open"]
        for match, all in s.executions.items():
            for key, quantity, price in all:
                sides[match].append((s.username, s.orders[key]["symbol"], "B" if s.orders[key]["side"] == "B" else "S", quantity, price))
        stamps = [f["timestamp"] for _, _, f in s.messages]
        assert stamps == sorted(stamps), f"{s.username}: time went back"
        times[s.username] = stamps
    for match, two in sides.items():
        assert len(two) == 2 and {two[0][2], two[1][2]} == {"B", "S"} and two[0][0] != two[1][0], f"trade {match}: {two}"
        assert two[0][1:2] + two[0][3:] == two[1][1:2] + two[1][3:], f"trade {match}: {two}"
        assert listener.books.trades.get(match) == (two[0][1], *two[0][3:]), f"trade {match}: {two}, the public heard {listener.books.trades.get(match)}"
    ours = {match for match, trade in listener.books.trades.items() if trade[0] != f"#{others}"}
    assert set(sides) == ours and set(listener.books.trades) == set(range(1, len(listener.books.trades) + 1)), "trades that only one side knows"
    public = {ref: (o["stock"], o["side"], o["price"], o["shares"]) for ref, o in listener.books.orders.items()}
    seen = {ref: o for ref, o in public.items() if o[0] != f"#{others}"}
    assert seen == orders, f"the public and the traders do not agree about {set(seen.items()) ^ set(orders.items())}"
    # And the exchange itself, on each machine.
    mine = collections.Counter()
    for stock, side, price, shares in public.values():
        mine[numbers[stock], side, price] += shares
    for i in exchange.machines:
        theirs = {}
        for _ in range(100):  # The other machine can be a moment behind.
            if (theirs := exchange.audit(i)) == mine:
                break
            time.sleep(0.05)
        assert theirs == mine, f"the books of machine {i} differ in {set(theirs.items()) ^ set(mine.items())}"
    # The same message under the same number, whoever is asked, and as often as one likes.
    name, count = listener.session, listener.next - 1
    first = ask_all(exchange, 0, name, count)
    for i in exchange.machines[1:]:
        assert ask_all(exchange, i, name, count) == first, "the two machines tell the public different things"
    for b in bots:
        again = [decode("ouch_out", m) for m in raw(exchange, b.session.username)]
        assert again == [(n, f) for _, n, f in b.session.messages], f"{b.session.username} hears another story the second time"
    return len(sides), len(public), count


def run(name, two, seed, seconds, trouble=None, cut=0, loss=0.0, users=tuple(USERS), **more):
    exchange, fine = Exchange(two, seed, cut, loss, **more), False
    try:
        bots = [Bot(exchange, user, seed) for user in users]
        rnd, end, next_trouble, troubles = random.Random(seed), time.monotonic() + seconds, time.monotonic() + 1, 0
        added = False
        while time.monotonic() < end:
            for b in bots:
                b.step()
            exchange.listener.poll()
            if trouble and time.monotonic() > next_trouble:
                troubles += trouble(exchange, rnd)
                next_trouble = time.monotonic() + rnd.uniform(0.5, 2.5)
            if not added and time.monotonic() > end - seconds / 2:
                added = True
                exchange.stocks[44] = "NEWCO"
                exchange.new_setup()
        exchange.back()
        exchange.whole()
        settle(exchange, bots)
        exchange.alive()
        trades, resting, count = compare(exchange, bots)
        # Both copies tell each trader the same: the other one, when it leads.
        if two:
            before = {b.session.username: raw(exchange, b.session.username) for b in bots}
            exchange.kill(exchange.up, exchange.led())
            for user, was in before.items():
                assert raw(exchange, user) == was, f"the other machine tells {user} another story"
            back = next(i for i in exchange.machines if exchange.up[i].poll() is not None)
            exchange.start(back)
            exchange.whole()
        # The end of the day.
        exchange.ended = True
        exchange.new_setup()
        until = time.monotonic() + 30
        while not (all(b.session.ended for b in bots) and exchange.listener.complete):
            for b in bots:
                if not b.session.ended:
                    b.step(quiet=True)
            exchange.listener.poll(0.01)
            assert time.monotonic() < until, f"the day does not end for {[(b.session.username, b.session.ended, b.session.next, b.why.most_common(2)) for b in bots]}, listener {exchange.listener.next} of {exchange.listener.end}: {exchange.log()}"
        assert not exchange.listener.books.orders and exchange.listener.books.event == "C", "something is left after the day"
        for b in bots:
            assert not b.alive() and not b.session.problems, f"{b.session.username} has {b.alive()[:3]}, {b.session.problems[:3]}"
        # A listener repairs what is missing on both lines. So if one is dead nobody else notices.
        a, b = exchange.weather.packets
        assert min(a, b) > max(a, b) / 2, f"{a} packets on one line and {b} on the other"
        done, breaks = sum((b.sent for b in bots), collections.Counter()), sum(b.breaks for b in bots)
        for kind in ("Order Accepted", "Order Replaced", "Order Canceled", "Order Executed", "Rejected", "Order Modified", "AIQ Canceled", "Mass Cancel Response", "Account Query Response", "System Event"):
            assert seconds < 10 or any(n == kind for b in bots for _, n, _ in b.session.messages), f"nobody ever got {kind}"
        print(f"ok   {name}: {sum(done.values())} requests, {trades} trades, {resting} orders at the end, {count} public messages, {exchange.weather.lost} packets lost on both lines, {breaks} breaks, {troubles} kills")
        fine = True
    finally:
        exchange.close(keep=not fine)


def restart(exchange, rnd):
    which = rnd.choice(["both", "venue", "gate", "gate"])
    if which != "gate":
        exchange.kill(exchange.up, 0)
    if which != "venue":
        exchange.kill(exchange.gate, 0)
    time.sleep(rnd.uniform(0, 0.2))
    if which != "gate":
        exchange.start(0)
    if which != "venue":
        exchange.start_gate(0)
    return 1


def kills(exchange, rnd):
    """What is dead comes back. Then, if both machines hold everything, one of them may go."""
    for i in exchange.machines:
        if exchange.up[i].poll() is not None:
            exchange.was_killed(exchange.up, i)
            exchange.start(i)
        if exchange.gate[i].poll() is not None:
            exchange.was_killed(exchange.gate, i)
            exchange.start_gate(i)
            return 0
    if exchange.alone():
        return 0
    i = exchange.led() if rnd.random() < 0.8 else rnd.randrange(2)
    which = rnd.choice(["machine", "machine", "exchange", "gate"])
    if which != "gate":
        exchange.kill(exchange.up, i)
    if which != "exchange":
        exchange.kill(exchange.gate, i)
    return 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("which", nargs="*", default=["rules", "quiet", "restart", "kills"])
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--seconds", type=float, default=20)
    a = parser.parse_args()
    for which in a.which:
        if which == "rules":
            import nasdaq_rules

            nasdaq_rules.main()
        elif which == "quiet":
            run("one exchange, all quiet", False, a.seed, a.seconds)
        elif which == "restart":
            run("one exchange that is killed", False, a.seed, a.seconds, restart, cut=20_000, loss=0.05)
        elif which == "kills":
            run("two machines that are killed", True, a.seed, a.seconds, kills, cut=20_000, loss=0.05)
        else:
            sys.exit(f"there is no {which}")


if __name__ == "__main__":
    main()
