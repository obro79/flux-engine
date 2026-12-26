"""A second client for Nasdaq's published formats, and a second exchange to hold ours against.

The client was written from the four documents, by somebody who had not read nasdaq_client.py. He had
read the C++, so this is independent of the other client, not of what it tests.
The exchange here is a small and slow one in Python: what the document says must come back for each
message, with the choices of NASDAQ-ORDERS.md. nasdaq_attack.py sends both the same messages.
"""

import contextlib
import socket
import struct
import time

GROUPS = "239.192.7.1", "239.192.7.2"
# After the type and the time: the fields of each answer, and whether the options' length may be left out.
OUT = {
    b"S": ("c", None), b"A": ("IcI8sQccQcccc14s", False), b"U": ("IIcI8sQccQcccc14s", False), b"C": ("IIc", True), b"D": ("IIcIQcc", True),
    b"E": ("IIQcQ", False), b"J": ("IH14s", True), b"M": ("IcI", True), b"X": ("I4s8s", False), b"G": ("I4s", False), b"K": ("I4s", False), b"Q": ("I", True),
}  # fmt: skip
SIZE = {1: 8, 2: 4, 3: 4, 4: 1, 5: 4, 6: 1, 7: 4, 9: 8, 10: 1, 11: 4, 12: 1, 13: 4, 14: 4, 15: 4, 16: 1, 17: 1, 18: 1, 22: 4, 23: 8, 24: 2, 25: 1, 26: 4, 27: 1, 28: 1, 29: 1, 30: 2}
ON = {b"A": {2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 24, 25, 28, 29, 30}, b"U": {2, 3, 5, 6, 12, 15, 16, 17, 18, 28, 29, 30}, b"M": {25, 26, 28}, b"X": {24, 27, 28}}
DAY = 86_400 * 10**9


def options(all):
    """[(number, bytes)] with its length in front."""
    body = b"".join(bytes([1 + len(v), t]) + v for t, v in all)
    return struct.pack(">H", len(body)) + body


def enter(ref, side=b"B", quantity=100, stock=b"AAPL", price=1_000_000, tif=b"0", display=b"Y", capacity=b"P", sweep=b"N", cross=b"N", name=b"", more=()):
    return struct.pack(">cIcI8sQccccc14s", b"O", ref, side, quantity, stock.ljust(8), price, tif, display, capacity, sweep, cross, name.ljust(14)) + options(more)


def replace(old, ref, quantity=100, price=1_000_000, tif=b"0", display=b"Y", sweep=b"N", name=b"", more=()):
    return struct.pack(">cIIIQccc14s", b"U", old, ref, quantity, price, tif, display, sweep, name.ljust(14)) + options(more)


def cancel(ref, quantity=0, more=None):
    return struct.pack(">cII", b"X", ref, quantity) + (options(more) if more is not None else b"")


def modify(ref, side, quantity, more=None):
    return struct.pack(">cIcI", b"M", ref, side, quantity) + (options(more) if more is not None else b"")


def mass(ref, firm, stock=b"", more=()):
    return struct.pack(">cI4s8s", b"C", ref, firm.ljust(4), stock.ljust(8)) + options(more)


def switch(kind, ref, firm, more=()):
    return struct.pack(">cI4s", kind, ref, firm.ljust(4)) + options(more)


def answer(m):
    """(type, fields without the time, options). Refuses whatever the document does not list."""
    kind = m[:1]
    fields, short = OUT[kind]
    fixed = 9 + struct.calcsize(">" + fields)
    assert 0 <= struct.unpack(">Q", m[1:9])[0] < DAY, f"not a time of the day: {m}"
    got, rest, more = struct.unpack(">" + fields, m[9:fixed]), m[fixed:], {}
    if short is None:
        assert not rest
        return kind, got, more
    if not rest:
        assert short, f"no length of options on {m}"
        return kind, got, more
    assert struct.unpack(">H", rest[:2])[0] == len(rest) - 2
    rest = rest[2:]
    while rest:
        n, t = rest[0], rest[1]
        assert n == 1 + SIZE[t] and t in ON.get(kind, {28}) and t not in more, f"option {t} on {m}"
        more[t], rest = rest[2 : n + 1], rest[n + 1 :]
    if short:  # "will be absent unless ... non zero userRefIdx"
        assert more.get(28) != b"\0" and (28 in more or kind == b"M" and more), f"options without a channel on {m}"
    if 25 in more:
        assert more[25] in (b"Y", b"N"), f"SharesLocated {more[25]}"
    if 26 in more:
        assert all(32 <= c < 127 for c in more[26])
    return kind, got, more


class Soup:
    """One connection. All messages of the session are in `messages`, so number N is at N - 1."""

    def __init__(self, port, user, password, session=b"", number=1, messages=None, padding=bytes.ljust):
        self.s = socket.create_connection(("127.0.0.1", port), 5)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.messages, self.left, self.session, self.over, self.refused, self.debug = messages if messages is not None else [], b"", None, False, None, []
        self.beat, self.beats = time.monotonic(), 0
        self.packet(b"L", user.ljust(6) + password.ljust(10) + padding(session, 10) + str(number).encode().rjust(20))

    def packet(self, kind, data=b""):
        self.s.sendall(struct.pack(">H", len(data) + 1) + kind + data)

    def send(self, *all):
        self.s.sendall(b"".join(struct.pack(">HB", len(m) + 1, ord("U")) + m for m in all))

    def hear(self, wait=0.05):
        """Reads what is there. The number of new messages. ConnectionError when it is closed."""
        now, before = time.monotonic(), len(self.messages)
        if self.session and now - self.beat > 0.5:
            self.beat = now
            self.packet(b"R")
        self.s.settimeout(wait or 0.0001)
        try:
            data = self.s.recv(1 << 16)
        except (TimeoutError, BlockingIOError):
            return 0
        if not data:
            raise ConnectionError("closed")
        self.left += data
        at = 0
        while len(self.left) - at >= 2 and len(self.left) - at - 2 >= (n := struct.unpack_from(">H", self.left, at)[0]):
            kind, body = self.left[at + 2 : at + 3], self.left[at + 3 : at + 2 + n]
            at += 2 + n
            if kind == b"+":
                self.debug.append(body)
            elif not self.session:
                assert kind in b"AJ", kind
                if kind == b"J":
                    assert body in (b"A", b"S")
                    self.refused = body
                else:
                    assert len(body) == 30 and body[:10].strip() and body[10:] == str(int(body[10:])).encode().rjust(20)
                    self.session, self.start = body[:10].lstrip(b" "), int(body[10:])
            elif kind == b"S":
                self.messages.append(body)
            elif kind == b"Z":
                self.over = True
            else:
                assert kind == b"H" and not body, (kind, body)
                self.beats += 1
        self.left = self.left[at:]
        return len(self.messages) - before

    def login(self, seconds=5):
        end = time.monotonic() + seconds
        while not self.session and not self.refused and time.monotonic() < end:
            self.hear()
        assert self.session or self.refused, "no answer to the login"
        return self

    def ask(self, *messages):
        """What comes back for these. A question that always has an answer says when that is all."""
        self.send(*messages, b"Q")
        at, end = len(self.messages), time.monotonic() + 10
        out = []
        while time.monotonic() < end:
            self.hear()
            while at < len(self.messages):
                got = answer(self.messages[at])
                at += 1
                if got[0] == b"Q" and not got[2]:
                    self.free = got[1][0]
                    return out
                out.append(got)
        raise TimeoutError("no answer")

    def close(self):
        self.s.close()


class Itch:
    """The public prices, from two lines and a place to ask. Keeps the books and every trade."""

    HEAD = ">cHHHI"  # Type, stock, tracking number and six bytes of time.
    MORE = {b"S": "c", b"R": "8sccIcc2scccccIc", b"H": "8scc4s", b"A": "QcI8sI", b"F": "QcI8sI4s", b"E": "QIQ", b"C": "QIQcI", b"X": "QI", b"D": "Q", b"U": "QQII"}

    def __init__(self, ports, ask):
        self.lines, self.ask_at, self.next, self.held, self.session = [], ("127.0.0.1", ask), 1, {}, None
        self.orders, self.used, self.stocks, self.events, self.trades, self.over, self.raw = {}, set(), {}, b"", [], False, []
        self.asker, self.asked = socket.socket(socket.AF_INET, socket.SOCK_DGRAM), 0.0
        for group, port in zip(GROUPS, ports):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
            s.bind((group, port))
            s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(group) + socket.inet_aton("127.0.0.1"))
            self.lines.append(s)

    def hear(self):
        end = 0
        for s in (*self.lines, self.asker):
            s.setblocking(False)
            with contextlib.suppress(BlockingIOError, ConnectionError):
                while True:
                    p = s.recv(65536)
                    if not p:
                        continue
                    session, first, count = struct.unpack(">10sQH", p[:20])
                    assert self.session in (None, session), "another session"
                    self.session, at = session, 20
                    end = max(end, first + (count if count != 0xFFFF else 0))
                    if count == 0xFFFF:
                        self.over = first
                        count = 0
                    for n in range(first, first + count):
                        size = struct.unpack_from(">H", p, at)[0]
                        self.held.setdefault(n, p[at + 2 : at + 2 + size])
                        at += 2 + size
                    assert at == len(p)
        while self.next in self.held:
            self.use(self.held.pop(self.next))
            self.next += 1
        self.held = {n: m for n, m in self.held.items() if n > self.next}
        if self.session and end > self.next or (self.held and self.next < min(self.held)):
            self.asker.sendto(struct.pack(">10sQH", self.session, self.next, 100), self.ask_at)

    def use(self, m):
        self.raw.append(m)
        kind = m[:1]
        head, more = struct.calcsize(self.HEAD), self.MORE[kind]
        assert len(m) == head + struct.calcsize(">" + more), m
        _, stock, _, high, low = struct.unpack(self.HEAD, m[:head])
        assert (high << 32 | low) < DAY
        f = struct.unpack(">" + more, m[head:])
        if kind == b"S":
            assert stock == 0
            self.events += f[0]
            return
        if kind == b"R":
            assert stock and stock not in self.stocks
            self.stocks[stock] = f[0].rstrip()
            return
        assert stock in self.stocks
        if kind == b"H":
            assert f[0].rstrip() == self.stocks[stock]
            return
        if kind in b"AF":
            ref, side, shares, name, price = f[:5]
            assert ref not in self.used and shares and name.rstrip() == self.stocks[stock] and side in b"BS"
            self.used.add(ref)
            self.orders[ref] = [stock, side, price, shares, f[5] if kind == b"F" else None]
            return
        o = self.orders[f[0]]
        assert o[0] == stock
        if kind == b"D":
            del self.orders[f[0]]
        elif kind == b"U":
            assert f[1] not in self.used and f[2]
            self.used.add(f[1])
            del self.orders[f[0]]
            self.orders[f[1]] = [stock, o[1], f[3], f[2], o[4]]  # "Firms should retain the side, stock symbol and MPID".
        else:
            assert 0 < f[1] <= o[3]
            o[3] -= f[1]
            if kind == b"E":
                self.trades.append((f[2], f[1], o[2], f[0]))
            if not o[3]:
                assert kind == b"E", "a partial cancel of all there is should be a delete"
                del self.orders[f[0]]


class Order:
    def __init__(self, who, number, m, group, named):
        self.who, self.number, (self.stock, self.side, self.price, self.tif, self.post) = who, number, m
        self.group, self.named, self.done, self.open, self.ref = group, named, 0, 0, None


class Document:
    """What has to come back. Each function gives [(account, type, fields, channel)], in order. None: any value."""

    def __init__(self, firms):
        self.firms, self.last, self.live, self.blocked, self.queue, self.matches = firms, {}, {}, set(), [], 0

    def fresh(self, who, number):
        if number[1] <= self.last.get((who, number[0]), 0):
            return False
        return True

    def use(self, who, number):
        self.last[who, number[0]] = number[1]

    def tell(self, out, o, kind, *fields):
        out.append((o.who, kind, (o.number[1], *fields), o.number[0]))

    def go(self, out, o):
        """Trades as far as it can, and then waits in the queue or is canceled."""
        buys = o.side == b"B"
        market = o.price in (0x7FFFFFFF, 2_000_000_000)
        # self.queue is in order of time, and min() takes the first of equals.
        fits = lambda x: x.stock == o.stock and (x.side == b"B") != buys and (market or (x.price <= o.price if buys else x.price >= o.price))  # noqa: E731
        rank = lambda x: x.price if buys else -x.price  # self.queue is in order of time, and sorted() and min() keep it.  # noqa: E731
        if o.post and any(map(fits, self.queue)):
            self.tell(out, o, b"C", o.open, b"G")
            o.open = 0
            return
        while o.open and (best := min(filter(fits, self.queue), key=rank, default=None)):
            if best.who == o.who:
                self.tell(out, o, b"D", o.open, b"Q", min(o.open, best.open), best.price, b"R", b"W")
                o.open = 0
                return
            n = min(o.open, best.open)
            self.matches += 1
            for x, flag in (best, b"A"), (o, b"R"):
                x.open, x.done = x.open - n, x.done + n
                self.tell(out, x, b"E", n, best.price, flag, self.matches)
            if not best.open:
                self.gone(best)
        if o.open and (market or o.tif == b"3"):
            self.tell(out, o, b"C", o.open, b"I" if o.tif == b"3" else b"Z")
            o.open = 0
        if o.open:
            self.queue.append(o)
            self.live[o.who, o.number] = o

    def gone(self, o):
        self.queue.remove(o)
        del self.live[o.who, o.number]

    def enter(self, who, number, m, bad=None):
        """m has what enter() takes. `bad` is the code, if the message was made to be refused."""
        if not self.fresh(who, number):
            return []
        self.use(who, number)
        if who in self.blocked and not bad:
            bad = 0x000C
        if bad:
            return [(who, b"J", (number[1], bad, m["name"].ljust(14)), number[0])]
        more = dict(m["more"])
        o = Order(who, number, (m["stock"], m["side"], m["price"], m["tif"], more.get(12) == b"P"), more.get(24, b"\0\0"), m["display"] == b"A")
        o.capacity, o.open = m["capacity"], m["quantity"]
        out = [(who, b"A", (number[1], m["side"], m["quantity"], m["stock"].ljust(8), m["price"], m["tif"], m["display"], None, m["capacity"], b"N", b"N", b"L", m["name"].ljust(14)), number[0])]
        o.first = out[0]
        self.go(out, o)
        return out

    def replace(self, who, old, number, m, bad=False):
        o = self.live.get((who, old))
        if not o or not self.fresh(who, number):
            return []
        if who in self.blocked:
            self.use(who, number)
            return [(who, b"J", (number[1], 0x0015, m["name"].ljust(14)), number[0])]
        more = dict(m["more"])
        side = more.get(27, o.side)
        out = []
        if bad or (side == b"B") != (o.side == b"B"):
            self.tell(out, o, b"C", o.open, b"Z")
            self.gone(o)
            return out
        self.use(who, number)
        self.gone(o)
        n = Order(who, number, (o.stock, side, m["price"], m["tif"], more.get(12) == b"P"), o.group, m["display"] == b"A")
        n.capacity, n.done, n.open = o.capacity, o.done, max(0, m["quantity"] - o.done)
        out.append((who, b"U", (old[1], number[1], side, n.open, o.stock.ljust(8), m["price"], m["tif"], m["display"], None, o.capacity, b"N", b"N", b"L" if n.open else b"D", m["name"].ljust(14)), number[0]))
        if n.open:
            self.go(out, n)
        return out

    def cancel(self, who, number, quantity):
        o, out = self.live.get((who, number)), []
        left = max(0, quantity - o.done) if o else 0
        if o and left < o.open:
            self.tell(out, o, b"C", o.open - left, b"U")
            o.open = left
            if not left:
                self.gone(o)
        return out

    def modify(self, who, number, side, quantity):
        o, out = self.live.get((who, number)), []
        left = max(0, quantity - o.done) if o else 0
        if o and left <= o.open and (side == b"B") == (o.side == b"B") and side in (b"B", b"S", b"T", b"E"):
            o.side, o.open = side, left
            self.tell(out, o, b"M", side, left)
            if not left:
                self.gone(o)
        return out

    def mass(self, who, number, firm, stock, more):
        if not self.fresh(who, number) or firm.strip() not in (b"", self.firms[who]):
            return []
        self.use(who, number)
        more, out = dict(more), [(who, b"X", (number[1], firm.ljust(4), stock.ljust(8)), number[0])]
        # In which order they go, no document says. nasdaq_attack.py looks at them as a set.
        for o in [x for x in self.queue if x.who == who and stock in (b"", x.stock) and more.get(24, x.group) == x.group and more.get(27, x.side) == x.side]:
            self.tell(out, o, b"C", o.open, b"U")
            self.gone(o)
        return out

    def switch(self, who, kind, number, firm):
        if not self.fresh(who, number) or firm.strip() not in (b"", self.firms[who]):
            return []
        self.use(who, number)
        (self.blocked.add if kind == b"D" else self.blocked.discard)(who)
        return [(who, b"G" if kind == b"D" else b"K", (number[1], firm.ljust(4)), number[0])]
