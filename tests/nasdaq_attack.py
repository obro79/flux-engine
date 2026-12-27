"""Attacks the exchange through Nasdaq's formats: with random orders held against a second reading of the
documents, and with bytes that no honest client sends.

    python3 tests/nasdaq_attack.py                 everything, about two minutes
    python3 tests/nasdaq_attack.py truth --seed 5  only this one

    truth     three accounts send random messages of every type. Each one has to bring back exactly what the
              exchange in nasdaq_second.py says, and the books from ITCH have to be the books of that one.
    edges     what the documents say about single cases, one after another
    logins    every way to log in that is right, and many that are not
    bytes     packets of any length and type, millions of small ones, and nobody reads the answers
    crowd     as many connections as fit that never log in. Somebody honest still gets in
    end       orders and questions without a pause, until the session is over and after that
"""

import argparse
import collections
import random
import resource
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from nasdaq_second import Document, Itch, Soup, answer, cancel, enter, mass, modify, options, replace, switch
from venue import free_ports

BUILD = Path(__file__).parent.parent / "build"
USERS = {b"ONE": (b"First1", b"FRMA"), b"TWO": (b"second", b"FRMB"), b"THREE": (b"0123456789", b"FRMC")}
STOCKS = {1: b"AAPL", 9: b"MSFT", 16_383: b"BRK.A"}
MARKET, MARKET_TOO, HIGHEST = 0x7FFFFFFF, 2_000_000_000, 1_073_741_823


class World:
    """`venue` with nasdaq_gate beside it."""

    def __init__(self, linger=600_000):
        self.dir, self.linger = Path(tempfile.mkdtemp(prefix="flux-attack-")), linger
        self.ports = free_ports(9)
        self.err = open(self.dir / "stderr", "a")
        self.setup()
        port, repair, a, b = self.ports[:4]
        self.venue = self.run("venue", "--dir", self.dir / "0", "--port", port, "--repair-port", repair, "--feed-port-a", a, "--feed-port-b", b, "--file-mb", 16)
        self.itch = Itch(self.ports[4:6], self.ports[7])
        self.start_gate()

    def setup(self, end=False):
        text = "".join(f"stock {n} {s.decode()}\n" for n, s in STOCKS.items())
        text += "".join(f"account {u.decode()} {p.decode()} {i + 1} {f.decode()}\n" for i, (u, (p, f)) in enumerate(USERS.items())) + "end-of-day\n" * end
        (self.dir / "new").write_text(text)
        (self.dir / "new").rename(self.dir / "setup")

    def run(self, name, *options):
        return subprocess.Popen([str(x) for x in (BUILD / name, *options)], stderr=self.err, stdout=subprocess.DEVNULL)

    def start_gate(self):
        a, b, self.port, ask = self.ports[4:8]
        (self.dir / "0").mkdir(exist_ok=True)
        self.gate = self.run("nasdaq_gate", "--dir", self.dir / "0", "--exchange", self.ports[0], "--setup", self.dir / "setup", "--port", self.port, "--ask-port", ask,
                             "--feed-port-a", a, "--feed-port-b", b, "--linger-ms", self.linger)  # fmt: skip

    def end_day(self):
        self.setup(end=True)
        self.gate.send_signal(signal.SIGHUP)

    def said(self):
        return (self.dir / "stderr").read_text()[-600:]

    def connect(self, user, seconds=10, **more):
        end = time.monotonic() + seconds
        while True:
            try:
                return Soup(self.port, user, USERS[user][0], **more).login()
            except (ConnectionError, OSError):
                assert time.monotonic() < end, f"{user} can not log in: {self.said()}"
                time.sleep(0.02)

    def alive(self):
        assert self.gate.poll() is None, f"nasdaq_gate ended with {self.gate.poll()}: {self.said()}"
        assert self.venue.poll() is None, f"venue ended with {self.venue.poll()}: {self.said()}"

    def memory(self):
        return int(subprocess.run(["ps", "-o", "rss=", "-p", str(self.gate.pid)], capture_output=True, text=True).stdout) >> 10

    def close(self):
        for p in self.gate, self.venue:
            if p.poll() is None:
                p.kill()
            p.wait()
        shutil.rmtree(self.dir)


def same(got, want):
    """got: [(type, fields, options)]. want: [(type, fields, channel)], where None is any value."""
    return len(got) == len(want) and all(
        g[0] == w[0] and len(g[1]) == len(w[1]) and all(y is None or x == y for x, y in zip(g[1], w[1])) and g[2].get(28, b"\0")[0] == w[2] for g, w in zip(got, want)
    )


class Flow:
    """Random messages. next() gives the account, the bytes, and what the document says comes back."""

    # A change to a good order, and the code with which it is refused.
    WRONG = [
        (dict(quantity=0), 0x13), (dict(quantity=1_000_000), 0x13), (dict(quantity=0xFFFFFFFF), 0x13), (dict(price=0), 0x1D), (dict(price=HIGHEST + 1), 0x1D),
        (dict(price=MARKET_TOO - 1), 0x1D), (dict(price=2**63), 0x1D), (dict(price=2**32 + 1_000_000), 0x1D), (dict(tif=b"5"), 0x0F), (dict(tif=b"6"), 0x0F), (dict(tif=b"x"), 0x0F),
        (dict(display=b"N"), 0x03), (dict(display=b"Z"), 0x03), (dict(sweep=b"Y"), 0x08), (dict(name=b"no-dash"), 0x0F),
        ((3, b"\0\0\0\1"), 0x0D), ((5, b"\0\0\0\1"), 0x04), ((13, b"\0\0\0\1"), 0x04), ((6, b"P"), 0x11), ((6, b"z"), 0x05), ((7, b"\xff\xff\xff\xff"), 0x11), ((9, b"\0" * 7 + b"\1"), 0x0F),
        ((10, b"M"), 0x11), ((11, b"\0\0\0\1"), 0x11), ((15, b"\0\0\0\1"), 0x0F), ((16, b"Y"), 0x0F), ((17, b"I"), 0x14), ((17, b"O"), 0x1A), ((29, b"N"), 0x40), ((30, b"AB"), 0x40),
        ((14, b"ROUT"), 0x0F), ((99, b""), 0x0F), ((12, b"PP"), 0x0F), ((25, b"x"), 0x0F),
    ]  # fmt: skip
    ONLY_ENTER = [(dict(side=b"X"), 0x09), (dict(stock=b"NONE"), 0x17), (dict(stock=b"aapl"), 0x17), (dict(tif=b"E"), 0x2E), (dict(cross=b"O"), 0x14), (dict(cross=b"R"), 0x1A), (dict(capacity=b"Z"), 0x0F),
                  ((2, b"OTHR"), 0x0C), ((4, b"R"), 0x1A)]  # fmt: skip

    def __init__(self, seed):
        self.random, self.document = random.Random(seed), Document({u: f for u, (_, f) in USERS.items()})
        self.top, self.old, self.count = collections.Counter(), collections.defaultdict(list), collections.Counter()

    def number(self, who, channel):
        r = self.random
        if r.random() < 0.04:
            return max(0, self.top[who, channel] - r.randint(0, 3))  # A repeat, or one that is too low.
        self.top[who, channel] += 1 if r.random() < 0.9 else r.randint(2, 50)
        return self.top[who, channel]

    def next(self):
        r, d = self.random, self.document
        who, channel = r.choice(list(USERS)), r.choice([0, 0, 0, 1, 255])
        tag = [(28, bytes([channel]))] if channel else []
        firm = d.firms[who]
        mine = [o.number for (w, _), o in d.live.items() if w == who and o.number[0] == channel]
        what = r.choices(["enter", "replace", "cancel", "modify", "mass", "off", "on", "again"], [50, 22, 10, 14, 4, 0.5, 4, 4])[0]
        if len(d.live) > 80:
            what = "cancel"
        if what == "again" and not self.old[who]:
            what = "enter"
        self.count[what] += 1
        if what == "again":  # "All Inbound Messages may be repeated benignly." The model says what that is.
            message, how, args = r.choice(self.old[who])
            return who, message, getattr(d, how)(who, *args)
        target = r.choice(mine) if mine and r.random() < 0.9 else (channel, max(0, self.top[who, channel] - r.randint(0, 9)))
        old = d.live.get((who, target))
        quantity = r.choice([0, r.randint(1, 300), (old.done if old else 5), (old.done + max(1, old.open - 1) if old else 5), (old.done + old.open if old else 5)])

        def done(message, how, *args):
            self.old[who].append((message, how, args))
            return who, message, getattr(d, how)(who, *args)

        if what in ("enter", "replace"):
            m = dict(quantity=r.choice([1, 100, r.randint(1, 500), 999_999]) if r.random() < 0.9 else r.randint(1, 50), price=1_000_000 + 100 * r.randint(-6, 6), tif=b"0", display=r.choice([b"Y", b"Y", b"A"]), name=r.choice([b"", b"a Name 7", b"x" * 14]))
            more, bad = list(tag), None
            kind = r.random()
            if kind < 0.15:
                m["tif"] = b"3"
            elif kind < 0.25:
                more.append((12, b"P"))
            if r.random() < 0.06 and (12, b"P") not in more:
                m["price"] = r.choice([MARKET, MARKET_TOO])
            for t, v in (25, b"Y"), (26, b"BROK"), (3, b"\0\0\0\0"), (6, b"L"), (16, b"N"), (29, b"W"), (30, b"**"), (17, b" "):
                if r.random() < 0.05:
                    more.append((t, v))
            if what == "enter":
                m.update(side=r.choice([b"B", b"B", b"B", b"S", b"T", b"E"]), stock=r.choice(list(STOCKS.values())), capacity=r.choice([b"A", b"P", b"R", b"O"]))
                if r.random() < 0.4:
                    more.append((24, struct.pack(">H", r.randint(0, 2))))
                if r.random() < 0.1:
                    more.append((2, r.choice([firm, b"    "])))
            elif old and r.random() < 0.4:
                more.append((27, r.choice([b"B", b"S", b"T", b"E", old.side])))
            if r.random() < 0.08:
                change, bad = r.choice(self.WRONG + self.ONLY_ENTER * (what == "enter"))
                if isinstance(change, dict):
                    m.update(change)
                else:
                    more = [x for x in more if x[0] != change[0]] + [change]
            r.shuffle(more)
            m["more"] = more
            sent, m = m, {k: v for k, v in m.items() if k not in ("sweep", "cross")}
            if bad and not sent["name"].replace(b" ", b"").isalnum():
                m["name"] = b""  # It can not be repeated.
            number = channel, self.number(who, channel)
            if what == "enter":
                return done(enter(number[1], **sent), "enter", number, m, bad)
            m["quantity"] = sent["quantity"] = sent["quantity"] if bad else min(999_999, sent["quantity"] + (old.done if old and r.random() < 0.7 else 0))
            return done(replace(target[1], number[1], **sent), "replace", target, number, m, bad)
        if what == "cancel":
            quantity = r.choice([0, quantity])
            return done(cancel(target[1], quantity, tag or r.choice([None, []])), "cancel", target, quantity)
        if what == "modify":
            side = r.choice([b"B", b"S", b"T", b"E", b"x", *[old.side] * 4] if old else [b"S"])
            more = tag + r.choice([[], [(25, b"Y")], [(26, b"BROK"), (25, b"N")]])
            return done(modify(target[1], side, quantity, more or r.choice([None, []])), "modify", target, side, quantity)
        number = channel, self.number(who, channel)
        firm = r.choice([firm, firm, firm, b"", b"NOPE"])
        if what == "mass":
            stock, more = r.choice([b"", b"", b"AAPL", b"MSFT"]), []
            if r.random() < 0.7:
                more.append((24, struct.pack(">H", r.randint(0, 2))))
            if r.random() < 0.3:
                more.append((27, r.choice([b"B", b"S", b"T", b"E"])))
            return done(mass(number[1], firm, stock, tag + more), "mass", number, firm, stock, more)
        kind = b"D" if what == "off" else b"E"
        return done(switch(kind, number[1], firm, tag), "switch", kind, number, firm)


def truth(world, seed, messages=6000):
    flow, clients = Flow(seed), {u: world.connect(u) for u in USERS}
    d, names = flow.document, {s: n for n, s in STOCKS.items()}
    for c in clients.values():
        assert [answer(m)[:2] for m in c.messages] == [(b"S", (b"S",))] or not c.messages or c.start > 1, c.messages
    seen = {u: 0 for u in USERS}
    for c in clients.values():
        c.ask()
    for u, c in clients.items():
        seen[u] = len(c.messages)
    refs, kinds = {}, collections.Counter()
    first_match = None
    for n in range(messages):
        who, message, want = flow.next()
        clients[who].send(message)
        # The others hear only of their trades. A question to each says when that is all.
        clients[who].ask()
        for u, c in clients.items():
            if u != who and any(w[0] == u for w in want):
                c.ask()
        for u, c in clients.items():
            got = [g for g in map(answer, c.messages[seen[u] :]) if g[0] != b"Q"]
            seen[u] = len(c.messages)
            mine = [w[1:] for w in want if w[0] == u]
            if mine and mine[0][0] == b"X":
                got, mine = got[:1] + sorted(got[1:], key=str), mine[:1] + sorted(mine[1:], key=str)
            # Matches are counted from the first one that this run saw.
            for g in got:
                if g[0] == b"E" and first_match is None:
                    first_match = g[1][4] - 1
            mine = [(k, (*f[:4], f[4] + first_match) if k == b"E" else f, ch) for k, f, ch in mine]
            assert same(got, mine), f"seed {seed}, message {n}, {u} after {who} sent {message}:\n  got  {got}\n  want {mine}"
            for g, w in zip(got, mine):
                kinds[g[0]] += 1
                if g[0] in b"AU":
                    refs[u, (w[2], g[1][0] if g[0] == b"A" else g[1][1])] = g[1][7 if g[0] == b"A" else 8]
        if n % 50 == 49 or n == messages - 1:
            want = {refs[k]: [names[o.stock], b"B" if o.side == b"B" else b"S", o.price, o.open, d.firms[k[0]].ljust(4) if o.named else None] for k, o in d.live.items()}
            end = time.monotonic() + 5
            while world.itch.hear() or world.itch.orders != want:
                assert time.monotonic() < end, f"seed {seed}, message {n}: the books from ITCH are {world.itch.orders}\n and not {want}"
                time.sleep(0.002)
            assert len(world.itch.trades) == d.matches or first_match, (len(world.itch.trades), d.matches)
    for who, c in clients.items():
        c.ask()
        assert c.free == d.last.get((who, 0), 0) + 1
        for channel in 1, 255:
            (got,) = c.ask(b"Q" + options([(28, bytes([channel]))]))
            assert got == (b"Q", (d.last.get((who, channel), 0) + 1,), {28: bytes([channel])})
    print(f"     {messages} messages with the seed {seed}, {d.matches} trades: {dict(sorted((k.decode(), v) for k, v in kinds.items()))}")
    for c in clients.values():
        c.close()


def edges(world, seed):
    a, b = world.connect(b"ONE"), world.connect(b"TWO")
    channel = lambda n: (28, bytes([n]))  # noqa: E731
    kinds = lambda got: [(k, f[0]) for k, f, _ in got]  # noqa: E731

    # The same number in two channels is two orders. If the option with the channel is broken, or says
    # two things, nobody can know which is meant. Then neither may be touched, and no number is used up.
    a.ask(enter(5), enter(5, more=[channel(3)]))
    for broken in [(28, b"\3\0")], [(28, b"")], [channel(3), channel(4)], [channel(3), channel(3)], [(99, b"x"), (28, b"\0\0")]:
        assert a.ask(replace(5, 6, more=broken), enter(50, more=broken), cancel(5, 0, broken), modify(5, b"B", 1, broken), mass(50, b"FRMA", more=broken), switch(b"D", 50, b"FRMA", broken)) == [], broken
    assert a.free == 6
    # Another option that is broken is an order that can be refused, in its own channel.
    ((kind, f, more),) = a.ask(enter(6, more=[(99, b"x"), channel(3)]))
    assert (kind, f[:2], more) == (b"J", (6, 0x0F), {28: b"\3"}) and a.free == 6
    assert kinds(a.ask(cancel(5), cancel(5, 0, [channel(3)]))) == [(b"C", 5)] * 2

    # Channel 0 is none, and an answer has only what the document lists. answer() checks each one.
    a.ask(enter(10, b"S"))
    for more in [channel(0)], [(25, b"Y")], [(26, b"BROK"), channel(0)]:
        ((kind, f, back),) = a.ask(modify(10, b"T", 90, more))
        assert (kind, f) == (b"M", (10, b"T", 90)) and back == {t: v for t, v in more if t != 28}
    assert a.ask(modify(10, b"S", 80, [(25, b"Q")]), modify(10, b"S", 80, [(26, b"\1\2\3\4")])) == []
    # Modify to 0 "will cancel any remaining open shares", and its answer is still Modified.
    assert a.ask(modify(10, b"S", 0), modify(10, b"S", 0)) == [(b"M", (10, b"S", 0), {})]

    # What a cancel counts after a replace: all that the chain has traded.
    a.ask(enter(20, b"S", 500))
    b.ask(enter(1, b"B", 100, tif=b"3"))
    ((kind, f, _),) = [m for m in a.ask(replace(20, 21, 500)) if m[0] == b"U"]
    assert f[3] == 400
    assert a.ask(cancel(21, 300)) == [(b"C", (21, 200, b"U"), {})]
    assert a.ask(cancel(21, 300), cancel(21, 100), cancel(21, 0)) == [(b"C", (21, 200, b"U"), {})]

    # The highest number there is. After it there is no next one.
    top = 0xFFFFFFFF
    c = world.connect(b"THREE")
    assert kinds(c.ask(enter(top - 1, more=[channel(7)]))) == [(b"A", top - 1)]
    assert c.ask(b"Q" + options([channel(7)]))[0][1] == (top,)
    assert kinds(c.ask(replace(top - 1, top, more=[channel(7)]))) == [(b"U", top - 1)]
    assert c.ask(enter(top, more=[channel(7)]), enter(1, more=[channel(7)]), enter(0), b"Q" + options([channel(7)])) == [(b"Q", (top,), {28: b"\7"})]
    assert kinds(c.ask(cancel(top, 0, [channel(7)]))) == [(b"C", top)]

    # Nothing is left, and ITCH says so too.
    end = time.monotonic() + 5
    while world.itch.hear() or world.itch.orders:
        assert time.monotonic() < end, world.itch.orders
    # Somebody who asks for the same messages gets the same bytes, and a question that is wrong gets nothing.
    ask, raw = world.itch.ask_at, world.itch.raw
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(0.2)
    session = world.itch.session
    for question in b"", b"x" * 19, b"x" * 21, b"x" * 1400, struct.pack(">10sQH", b"other     ", 1, 1), struct.pack(">10sQH", session, 0, 1), struct.pack(">10sQH", session, len(raw) + 1, 1), struct.pack(">10sQH", session, 2**64 - 1, 9), struct.pack(">10sQH", session, 1, 0):
        s.sendto(question, ask)
    try:
        raise AssertionError(s.recv(2000))
    except TimeoutError:
        pass
    for first, count in (1, 1), (3, 5), (1, 0xFFFF), (len(raw), 10):
        s.sendto(struct.pack(">10sQH", session, first, count), ask)
        p = s.recv(2000)
        got, n, many = struct.unpack(">10sQH", p[:20])
        want = b"".join(struct.pack(">H", len(m)) + m for m in raw[first - 1 : first - 1 + many])
        assert (got, n) == (session, first) and 0 < many <= count and p[20:] == want and (many == count or len(p) > 1400 or first + many == len(raw) + 1)


def logins(world, seed):
    first = world.connect(b"ONE")
    first.ask(*[enter(n) for n in range(1, 30)])
    all, name = list(first.messages), first.session
    first.close()

    def again(user=b"ONE", word=b"First1", **more):
        c = Soup(world.port, user, word, **more).login()
        if c.session:
            c.ask()
        c.close()
        return c

    for user, word in (b"one", b"FIRST1"), (b"One", b"first1"):  # Neither has upper and lower case.
        assert again(user, word).messages[: len(all)] == all
        all += [m for m in again(user, word).messages[len(all) :]]
    for user, word in (b"ONE", b"First"), (b"ONE", b"First12"), (b"ONE", b""), (b"", b""), (b"TWO", b"First1"), (b"ONE\0", b"First1"), (b" ONE", b"First1"), (b"\xff" * 6, b"\xff" * 10):
        assert again(user, word).refused == b"A", (user, word)
    for more in dict(session=name), dict(session=name, padding=bytes.rjust), dict(session=b""):
        for number in 1, 7, "0000000007", len(all):
            c = again(number=number, **more)
            assert c.start == int(number) and c.messages[: len(all) - c.start + 1] == all[c.start - 1 :]
            all += c.messages[len(all) - c.start + 1 :]
    newest = again(number=0)  # "0 to start receiving the most recently generated message"
    assert newest.start == len(all) and newest.messages[0] == all[-1]
    far = again(number=10**19)  # There is only one exchange here, so nobody else can have more.
    assert 0 < far.start < 10**6
    for more in dict(session=b"OTHER"), dict(session=name.lower()), dict(number="x"), dict(number="-1"), dict(number=""), dict(number="1 1"):
        assert again(**more).refused == b"S", more
    # A login in single bytes, with a debug packet before it, and with an order right behind it.
    c = Soup.__new__(Soup)
    login = b"L" + b"TWO   " + b"second    " + b" " * 10 + b"1".rjust(20)
    c.s, c.messages, c.left, c.session, c.over, c.refused, c.debug, c.beat, c.beats = socket.create_connection(("127.0.0.1", world.port)), [], b"", None, False, None, [], time.monotonic(), 0
    c.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    for byte in b"\0\3+hi" + struct.pack(">H", len(login)) + login + struct.pack(">HB", len(enter(1)) + 1, ord("U")) + enter(1):
        c.s.sendall(bytes([byte]))
    c.login()
    assert c.session == name and c.ask() == [] or any(m[:1] == b"A" for m in c.messages)
    # Somebody who says nothing and hears nothing gets a heartbeat for each second.
    c = world.connect(b"THREE")
    c.ask()
    before, stop = c.beats, time.monotonic() + 3.5
    while time.monotonic() < stop:
        c.hear()
    assert 3 <= c.beats - before <= 4, c.beats - before
    # Whatever is no login, or comes in a place where it may not, ends the connection without a word.
    for kind, data in (b"L", b""), (b"L", login), (b"L", login[2:]), (b"U", b"Q"), (b"R", b""), (b"O", b""), (b"A", b""), (b"\0", b""):
        assert closed(world, struct.pack(">H", len(data) + 1) + kind + data) == b"", (kind, data)
    assert closed(world, b"\0\0") == b""


def closed(world, sent):
    """What comes back until the other side closes, which it has to do soon."""
    with socket.create_connection(("127.0.0.1", world.port), 5) as s:
        s.sendall(sent)
        out = b""
        try:
            while data := s.recv(4096):
                out += data
        except ConnectionResetError:
            pass
        return out


def hostile(world, seed):
    r, honest = random.Random(seed), world.connect(b"TWO")
    number = 0

    def still_fine():
        nonlocal number
        number += 1
        started = time.monotonic()
        assert [m[0] for m in honest.ask(enter(number), cancel(number))] == [b"A", b"C"]
        world.alive()
        return time.monotonic() - started

    # Bytes that mean nothing, before a login and after one.
    for n in range(300):
        junk = r.randbytes(r.choice([1, 2, 3, 48, 49, 50, 1000, 70_000]))
        try:
            if n % 2:
                s = socket.create_connection(("127.0.0.1", world.port), 5)
                s.sendall(junk)
                s.close()
            else:
                c = world.connect(b"ONE")
                c.s.sendall(junk)
                c.close()
        except ConnectionError:
            pass
        if n % 20 == 0:
            still_fine()
    # Messages of any type and any length, good ones cut short or with a byte changed, and with lists of options that lie.
    c, good = world.connect(b"ONE"), [enter(7, more=[(24, b"\0\1"), (28, b"\1")]), replace(7, 8, more=[(27, b"S")]), cancel(7, 1, [(28, b"\1")]), modify(7, b"S", 9, []), mass(9, b"FRMA"), switch(b"E", 10, b"FRMA"), b"Q\0\0"]
    for _ in range(4000):
        m = bytearray(r.choice(good))
        for _ in range(r.choice([0, 1, 1, 2, 5])):
            m[r.randrange(len(m))] = r.choice([0, 1, 2, 28, 255, r.randrange(256)])
        m = bytes(m[: r.randrange(len(m) + 1)] if r.random() < 0.3 else m + r.randbytes(r.choice([0, 0, 1, 9])))
        c.send(m if r.random() < 0.95 else r.randbytes(r.choice([0, 1, 600, 65_534])))
        c.hear(0)
    c.send(b"Q")
    end = time.monotonic() + 20
    while not (c.messages and c.messages[-1][:1] == b"Q") and time.monotonic() < end:
        c.hear()
    for m in c.messages:
        answer(m)  # Whatever came in, what goes out is what the document lists.
    still_fine()
    for size in 0, 1, 19, 20, 21, 64, 65, 1400, 9000:
        for _ in range(200):
            world.itch.asker.sendto(r.randbytes(size), world.itch.ask_at)
    c.close()
    still_fine()
    # Millions of packets with one byte that means nothing. The answers are texts for people, and nobody reads them.
    before = world.memory()
    for user in b"ONE", b"THREE":
        c = world.connect(user)
        c.s.settimeout(0.5)
        block, sent, end = (struct.pack(">HB", 2, ord("U")) + b"~") * 16_000, 0, time.monotonic() + 5
        while time.monotonic() < end:
            try:
                sent += c.s.send(block)
            except TimeoutError:
                pass
            still_fine()
        assert sent > 1_000_000, f"it took only {sent} bytes"
        grown = world.memory() - before
        assert grown < 60, f"{sent >> 20} MB of small packets made nasdaq_gate {grown} MB larger"
        c.close()
    # Heartbeats and debug texts, as fast as it goes.
    c = world.connect(b"ONE")
    c.s.sendall((struct.pack(">HB", 1, ord("R")) + struct.pack(">HB", 3, ord("+")) + b"hi") * 200_000)
    c.ask()
    assert still_fine() < 5


def crowd(world, seed):
    """More connections than there is room for, and none of them logs in."""
    most = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (max(most[0], 1000), most[1]))
    held = world.connect(b"ONE")  # Somebody who is logged in is never sent away for it.
    silent = [socket.create_connection(("127.0.0.1", world.port)) for _ in range(600)]
    assert [m[0] for m in world.connect(b"TWO", seconds=5).ask(enter(1))] == [b"A"]
    assert [m[0] for m in held.ask(enter(1))] == [b"A"]
    # A part of a login is none. It has to be there in time, however slowly the bytes come.
    started, slow = time.monotonic(), socket.create_connection(("127.0.0.1", world.port), 5)
    slow.settimeout(1)
    try:
        for byte in b"\0\x2fL" + b"x" * 100:
            slow.sendall(bytes([byte]))
            try:
                if not slow.recv(100):
                    break
            except TimeoutError:
                held.hear(0)
    except ConnectionError:
        pass
    assert 25 < time.monotonic() - started < 40, time.monotonic() - started
    for s in silent:
        s.close()


def end(world, seed):
    """The last seconds. Whatever is on its way when the session ends, nothing falls over."""
    talker, quiet, reader = world.connect(b"ONE"), world.connect(b"TWO"), world.connect(b"THREE")
    quiet.ask(enter(1), enter(2, more=[(28, b"\5")]))
    world.end_day()
    n, stop = 0, time.monotonic() + 15
    try:
        while not talker.over and time.monotonic() < stop:
            n += 2  # Always a new number, also for the mass cancel. A lower one than the last is ignored.
            talker.send(b"Q", enter(n - 1, price=n), cancel(n - 1), mass(n, b"FRMA"))
            talker.hear(0.0005)
    except ConnectionError:
        pass
    time.sleep(0.5)
    world.alive()
    assert talker.over, "no end of session"
    got = [answer(m)[:2] for m in talker.messages]
    at = got.index((b"S", (b"E",)))
    assert at > 0 and all(k in b"CJQX" for k, _ in got[at + 1 :]) and any(k == b"J" and f[1] == 0x0002 for k, f in got[at:])
    for c in quiet, reader:
        while not c.over:
            assert time.monotonic() < stop + 5
            c.hear()
    tail = [answer(m) for m in quiet.messages][-3:]
    assert tail[0][:2] == (b"S", (b"E",)) and [(k, f[2], m) for k, f, m in sorted(tail[1:], key=str)] == [(b"C", b"T", {}), (b"C", b"T", {28: b"\5"})], tail
    assert answer(reader.messages[-1])[:2] == (b"S", (b"E",))
    late = Soup(world.port, b"TWO", USERS[b"TWO"][0]).login()
    assert late.refused == b"S"
    # The public hears the end again and again, and can still ask for what it missed.
    stop = time.monotonic() + 5
    while world.itch.hear() or world.itch.over is False or world.itch.next < world.itch.over:
        assert time.monotonic() < stop
    assert world.itch.events == b"OSQMEC" and not world.itch.orders


def main():
    tests = {"truth": truth, "edges": edges, "logins": logins, "bytes": hostile, "crowd": crowd, "end": end}
    p = argparse.ArgumentParser()
    p.add_argument("tests", nargs="*", default=list(tests))
    p.add_argument("--seed", type=int, default=random.SystemRandom().randint(1, 10**6))
    args = p.parse_args()
    for name in args.tests:
        world = World(linger=1000 if name == "end" else 600_000)
        try:
            tests[name](world, args.seed)
            world.alive()
            print(f"ok   {name}", flush=True)
        finally:
            world.close()


if __name__ == "__main__":
    main()
