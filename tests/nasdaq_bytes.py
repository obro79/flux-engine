"""A day with kills, and then every byte of it held against the documents by a reader of its own.

    python3 tests/nasdaq_bytes.py --seed 1 --seconds 40        two machines that are killed
    python3 tests/nasdaq_bytes.py --one --seconds 20           one exchange, all quiet

The tables below were typed from the four documents, not taken from anything else here. Only the starting and killing of
programs comes from nasdaq_trade.py. Four accounts send random requests as bytes. In the end each field of each
message has to follow from the request, from the messages before it, or from the other side of the same trade:
OUCH, ITCH, and the headers of SoupBinTCP and MoldUDP64. And both machines have to give the same bytes.
"""

import argparse
import collections
import datetime
import random
import socket
import struct
import time
import zoneinfo

import nasdaq_trade as rig

# What an option holds: its size. OUCH 5.0, appendix A.
SIZE = {1: 8, 2: 4, 3: 4, 4: 1, 5: 4, 6: 1, 7: 4, 9: 8, 10: 1, 11: 4, 12: 1, 13: 4, 14: 4, 15: 4, 16: 1, 17: 1, 18: 1, 22: 4, 23: 8, 24: 2, 25: 1, 26: 4, 27: 1, 28: 1, 29: 1, 30: 2}
# Each message from the exchange: fields behind type and time, where the options' length is, may it be missing, options.
OUT = {
    "S": (dict(event=(9, 1)), None, False, ()),
    "A": (dict(n=(9, 4), side=(13, 1), qty=(14, 4), sym=(18, 8), price=(26, 8), tif=(34, 1), disp=(35, 1), ref=(36, 8), cap=(44, 1), sweep=(45, 1), cross=(46, 1), state=(47, 1), cl=(48, 14)), 62, False,
          (2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 24, 25, 28, 29, 30)),
    "U": (dict(old=(9, 4), n=(13, 4), side=(17, 1), qty=(18, 4), sym=(22, 8), price=(30, 8), tif=(38, 1), disp=(39, 1), ref=(40, 8), cap=(48, 1), sweep=(49, 1), cross=(50, 1), state=(51, 1), cl=(52, 14)), 66, False,
          (2, 3, 5, 6, 12, 15, 16, 17, 18, 28, 29, 30)),
    "C": (dict(n=(9, 4), qty=(13, 4), why=(17, 1)), 18, True, (28,)),
    "D": (dict(n=(9, 4), qty=(13, 4), why=(17, 1), missed=(18, 4), price=(22, 8), liq=(30, 1), aiq=(31, 1)), 32, True, (28,)),
    "E": (dict(n=(9, 4), qty=(13, 4), price=(17, 8), liq=(25, 1), match=(26, 8)), 34, False, (28,)),
    "J": (dict(n=(9, 4), why=(13, 2), cl=(15, 14)), 29, True, (28,)),
    "M": (dict(n=(9, 4), side=(13, 1), qty=(14, 4)), 18, True, (25, 26, 28)),
    "X": (dict(n=(9, 4), firm=(13, 4), sym=(17, 8)), 25, False, (24, 27, 28)),
    "G": (dict(n=(9, 4), firm=(13, 4)), 17, False, (28,)),
    "K": (dict(n=(9, 4), firm=(13, 4)), 17, False, (28,)),
    "Q": (dict(n=(9, 4)), 13, True, (28,)),
}  # fmt: skip
# ITCH 5.0, behind type, locate, tracking number and time. And the size of the whole.
ITCH = {
    "S": (dict(event=(11, 1)), 12),
    "R": (dict(sym=(11, 8), cat=(19, 1), fin=(20, 1), lot=(21, 4), only=(25, 1), kind=(26, 1), sub=(27, 2), auth=(29, 1), short=(30, 1), ipo=(31, 1), luld=(32, 1), etp=(33, 1), lev=(34, 4), inv=(38, 1)), 39),
    "H": (dict(sym=(11, 8), state=(19, 1), kept=(20, 1), why=(21, 4)), 25),
    "A": (dict(ref=(11, 8), side=(19, 1), qty=(20, 4), sym=(24, 8), price=(32, 4)), 36),
    "F": (dict(ref=(11, 8), side=(19, 1), qty=(20, 4), sym=(24, 8), price=(32, 4), firm=(36, 4)), 40),
    "E": (dict(ref=(11, 8), qty=(19, 4), match=(23, 8)), 31),
    "X": (dict(ref=(11, 8), qty=(19, 4)), 23),
    "D": (dict(ref=(11, 8)), 19),
    "U": (dict(old=(11, 8), ref=(19, 8), qty=(27, 4), price=(31, 4)), 35),
}  # fmt: skip
TEXT = {"event", "side", "sym", "tif", "disp", "cap", "sweep", "cross", "state", "cl", "liq", "aiq", "firm", "cat", "fin", "only", "kind", "sub", "auth", "short", "ipo", "luld", "etp", "inv", "kept"}
MARKET = 0x7FFFFFFF, 2_000_000_000
LOCATED = [b"Y"] * 6 + [b"N"] * 3 + [b"y", b" ", b"\0"]  # Option 25. The last three are not in the document.


def field(name, raw, code):
    return raw.decode("ascii") if name in TEXT or name == "why" and code != "J" else int.from_bytes(raw, "big")


def read_ouch(m):
    code = chr(m[0])
    fields, at, short, allowed = OUT[code]
    f = {k: field(k, m[a : a + n], code) for k, (a, n) in fields.items()}
    f |= dict(code=code, t=int.from_bytes(m[1:9], "big"), options={})
    size = max(a + n for a, n in fields.values())
    if at is None or short and len(m) == size:
        assert len(m) == size, (code, len(m))
        return f
    assert at == size and int.from_bytes(m[at : at + 2], "big") == len(m) - at - 2, (code, m.hex())
    at += 2
    while at < len(m):
        length, tag = m[at], m[at + 1]
        assert tag in allowed and length == SIZE[tag] + 1 and tag not in f["options"], (code, tag, length)
        f["options"][tag] = m[at + 2 : at + 1 + length]
        at += 1 + length
    assert at == len(m)
    assert not short or f["options"], f"{code}: a length of 0 that could be left out"
    return f


def read_itch(m):
    code = chr(m[0])
    fields, size = ITCH[code]
    assert len(m) == size, (code, len(m))
    f = {k: int.from_bytes(m[a : a + n], "big") if k == "ref" else field(k, m[a : a + n], code) for k, (a, n) in fields.items()}
    return f | dict(code=code, locate=int.from_bytes(m[1:3], "big"), tracking=int.from_bytes(m[3:5], "big"), t=int.from_bytes(m[5:11], "big"))


class Client:
    """One account. It writes bytes and keeps all it hears, also of connections that broke."""

    def __init__(self, x, user, seed):
        self.x, self.user, self.r = x, user, random.Random(f"{user}{seed}")
        self.trader, self.password, self.firm = rig.USERS[user]
        self.asked, self.order, self.done, self.last = {}, [], set(), collections.Counter()
        self.heard, self.session, self.s, self.machine, self.blocked, self.logins, self.over = [], b"", None, 0, False, 0, False

    def login(self):
        self.machine = (self.machine + 1) % len(self.x.machines)
        try:
            self.s = socket.create_connection(("127.0.0.1", self.x.soup[self.machine]), 1)
            body = b"L" + self.user.encode().ljust(6) + self.password.encode().ljust(10) + self.session.rjust(10) + str(len(self.heard) + 1).encode().rjust(20)
            self.s.sendall(struct.pack(">H", len(body)) + body)
            self.data, self.first, self.beat = b"", True, time.monotonic()
        except OSError:
            self.s = None

    def hear(self):
        """What came. A connection that breaks is None, and the next login asks for the first message not heard."""
        if self.s is None:
            return self.login()
        try:
            self.s.settimeout(0.002)
            more = self.s.recv(1 << 16)
            if not more:
                raise ConnectionError
            self.data += more
        except TimeoutError:
            pass
        except OSError:
            self.s = None
            return
        while len(self.data) >= 2 and len(self.data) >= 2 + (n := struct.unpack(">H", self.data[:2])[0]):
            kind, body, self.data = self.data[2:3], self.data[3 : 2 + n], self.data[2 + n :]
            if self.first:
                assert kind == b"A" and len(body) == 30, (kind, body)
                session, number = body[:10], body[10:]
                assert session == session.strip().rjust(10) and number == str(len(self.heard) + 1).encode().rjust(20), body
                assert self.session in (b"", session.strip())
                self.session, self.first = session.strip(), False
                self.logins += 1
                for key in [k for k in self.order if k not in self.done]:  # What got no answer, once more.
                    self.write(self.asked[key][0])
            elif kind == b"S":
                self.heard.append(body)
                f = read_ouch(body)
                if "n" in f and f["code"] in "AUJXGK":
                    self.done.add((f["options"].get(28, b"\0")[0], f["n"]))
                self.blocked = f["code"] == "G" or self.blocked and f["code"] != "K"
            elif kind == b"Z":
                assert not body
                self.over, self.s = True, None
                return
            elif kind == b"+":  # A Debug packet, which the exchange may send at any time. Ours does it for what it ignores.
                assert any(k[-1] == "M" and not all(map(located, v)) for k, v in self.asked.items()), body
            else:
                assert kind == b"H" and not body, (kind, body)
        if time.monotonic() - self.beat > 0.8:
            self.beat = time.monotonic()
            self.raw(b"\0\1R")

    def raw(self, data):
        try:
            if self.s:
                self.s.sendall(data)
        except OSError:
            self.s = None

    def write(self, m):
        self.raw(struct.pack(">HB", len(m) + 1, ord("U")) + m)

    def ask(self):
        """One more request, which is also remembered in its parts."""
        r = self.r
        channel = r.choice([0, 0, 0, 1, 200])
        kind = r.choices("OUXMCDEQ", [60, 14, 10, 5, 1, 0.4, 4 if self.blocked else 0.1, 0.5])[0]
        last = self.last[channel]
        old = max(1, last - r.randrange(12))
        options = [(28, bytes([channel]))] if channel else []
        price = r.choice([5000 + r.randrange(-5, 6)] * 20 + [MARKET[0], MARKET[1], 0, 1_073_741_824, 12_345_678])
        qty = r.choice([r.randrange(1, 300)] * 20 + [0, 999_999, 1_000_000, 100])
        disp, sweep, tif = r.choice("YYYA"), "N", r.choice("0000003" if r.random() < 0.98 else "56E")
        cl = r.choice(["", f"id {last}", "Zz9"])
        f = dict(kind=kind, channel=channel, qty=qty, price=price, tif=tif, disp=disp, cl=cl.ljust(14))
        if kind in "OUCDE":
            self.last[channel] += r.choice([1, 1, 1, 1, 3])
            f["n"] = self.last[channel]
        if kind == "O":
            f |= dict(side=r.choice("BBSTE"), sym=r.choice([*rig.STOCKS.values()] * 9 + ["NOPE"]).ljust(8), cap=r.choice("APRO"), sweep=r.choice("N" * 40 + "Y"), cross=r.choice("N" * 40 + "O"))
            for tag, value in (12, b"P"), (24, struct.pack(">H", r.randrange(3))), (25, r.choice(LOCATED)), (29, b"W"), (4, b"N"), (2, self.firm.encode()), (3, bytes(4)), (6, b"L"), (30, b"**"):
                if r.random() < (0.5 if tag == 24 else 0.12):
                    options.append((tag, value))
            m = struct.pack(">cIcI8sQccccc14s", b"O", f["n"], f["side"].encode(), qty, f["sym"].encode(), price, tif.encode(), disp.encode(), f["cap"].encode(), f["sweep"].encode(), f["cross"].encode(), f["cl"].encode())
        elif kind == "U":
            for tag, value in (12, b"P"), (29, b"*"), (25, r.choice(LOCATED)), (27, r.choice([b"S", b"T", b"E", b"B"])), (3, bytes(4)):
                if r.random() < (0.4 if tag == 27 else 0.1):
                    options.append((tag, value))
            f |= dict(old=old)
            m = struct.pack(">cIIIQccc14s", b"U", old, f["n"], qty, price, tif.encode(), disp.encode(), b"N", f["cl"].encode())
        elif kind == "X":
            f |= dict(n=old, qty=r.choice([0, 0, r.randrange(200)]))
            m = struct.pack(">cII", b"X", old, f["qty"])
        elif kind == "M":
            if r.random() < 0.3:
                options += [(25, r.choice(LOCATED)), (26, b"BRKR")]
            f |= dict(n=old, side=r.choice("BSTE"), qty=r.randrange(200))
            m = struct.pack(">cIcI", b"M", old, f["side"].encode(), f["qty"])
        elif kind == "C":
            if r.random() < 0.5:
                options.append((24, struct.pack(">H", r.randrange(3))))
            if r.random() < 0.3:
                options.append((27, r.choice([b"B", b"S", b"T", b"E"])))
            f |= dict(sym=r.choice(["", "AAPL", "MSFT"]).ljust(8), firm=self.firm)
            m = struct.pack(">cI4s8s", b"C", f["n"], self.firm.encode(), f["sym"].encode())
        elif kind in "DE":
            f |= dict(firm=self.firm)
            m = struct.pack(">cI4s", kind.encode(), f["n"], self.firm.encode())
        else:
            m = b"Q"
        packed = b"".join(bytes([len(v) + 1, t]) + v for t, v in options)
        if kind in "OUCDE" or packed:
            m += struct.pack(">H", len(packed)) + packed
        f["options"] = dict(options)
        if kind in "OUCDE":
            key = channel, f["n"]
            self.asked[key] = m, f
            self.order.append(key)
        else:
            self.asked.setdefault((channel, old, kind) if kind != "Q" else (channel, kind), []).append(f)
        self.write(m)


def located(f):
    """Whether option 25 is one of the two that there are. If not, an order is refused, and a modify is ignored."""
    return f["options"].get(25, b"N") in (b"Y", b"N")


def cost_of_refusal(f, blocked):
    """The reject codes that this order can get. Every one is in the documents' list."""
    all_ = set()
    if f["qty"] < 1 or f["qty"] > 999_999: all_.add(0x13)
    if f["price"] not in MARKET and not 1 <= f["price"] <= 1_073_741_823: all_.add(0x1D)
    if f["tif"] in "56": all_.add(0x0F)
    if f["tif"] == "E": all_.add(0x2E)
    if f["options"].get(12) == b"P" and (f["tif"] == "3" or f["price"] in MARKET): all_.add(0x0F)
    if not located(f): all_.add(0x0F)
    if f.get("sweep") == "Y": all_.add(0x08)
    if f.get("cross", "N") != "N": all_.add(0x14)
    if f.get("sym") == "NOPE    ": all_.add(0x17)
    if blocked: all_.add(0x0C)
    return all_  # fmt: skip


class Check:
    def __init__(self, clients, public):
        self.count, self.trades, self.live = collections.Counter(), collections.defaultdict(list), {}
        self.refs, self.moves, self.rested = {}, collections.defaultdict(list), collections.defaultdict(list)
        for c in clients:
            self.account(c)
        self.public(public)

    def account(self, c):
        """Works out what this account's orders are now, and stops at the first field that can not be."""
        orders, t, blocked, over, used, going = {}, 0, False, False, collections.Counter(), set()
        alive = {}  # Those of `orders` that can still be open. To look through all of a day each time took most of a minute.
        replaced = {(q["channel"], q["old"]) for q in (v[1] for k, v in c.asked.items() if len(k) == 2 and k[1] != "Q") if q["kind"] == "U"}
        for i, m in enumerate(c.heard):
            f = read_ouch(m)
            code, channel = f["code"], f["options"].get(28, b"\0")[0]
            where = f"{c.user} message {i + 1} {f}"
            self.count["OUCH " + code] += 1
            assert t <= f["t"] < 86_400 * 10**9, where
            assert 28 not in f["options"] or channel, where
            t = f["t"]
            if code == "S":
                assert f["event"] == "S" and i == 0 or f["event"] == "E" and not over, where
                over = over or f["event"] == "E"
                continue
            assert i, where
            key = channel, f["n"]
            others = {k: v for k, v in f["options"].items() if k != 28}
            o = orders.get(key)
            if code in "DX":
                alive = {k: w for k, w in alive.items() if w["open"]}
            # Behind the answer to a mass cancel come those that it takes, and nothing else before the last of them.
            assert not going or code == "C" and key in going and (f["why"], f["t"]) == ("U", went), (where, going)
            if code in "AUJXGK":  # These use up a number, and it has to be a higher one.
                assert f["n"] > used[channel], where
                used[channel] = f["n"]
            if code in "AU":
                q = c.asked[key][1]
                assert not over and not blocked and key not in orders and q["kind"] == ("O" if code == "A" else "U"), where
                assert not cost_of_refusal(q, False), (where, q)
                for k in "price", "tif", "disp", "cl":
                    assert f[k] == q[k], (where, q)
                allowed = OUT[code][3]
                assert others == {k: v for k, v in q["options"].items() if k in allowed and k != 28}, (where, q)
                if code == "A":
                    for k in "side", "qty", "sym", "cap", "sweep", "cross":
                        assert f[k] == q[k], (where, q)
                    new = dict(f, traded=0, group=q["options"].get(24, bytes(2)), rests=None)
                else:
                    was = orders.pop((channel, f["old"]))
                    assert q["old"] == f["old"] and was["open"] and f["sweep"] == f["cross"] == "N", where
                    side = q["options"].get(27, was["side"].encode()).decode()
                    assert f["side"] == side and (side == "B") == (was["side"] == "B") and (f["sym"], f["cap"]) == (was["sym"], was["cap"]), (where, was)
                    assert f["qty"] == max(0, q["qty"] - was["traded"]) and (f["qty"] or f["state"] == "D"), (where, q, was)
                    new = dict(f, traded=was["traded"], group=was["group"], rests=None)
                    was["open"] = 0
                    self.moves[was["ref"]].append((t, "replaced", f["ref"]))
                assert f["ref"] not in self.refs and f["ref"] > 0 and f["state"] in "LD", where
                new |= dict(open=0 if f["state"] == "D" else f["qty"], user=c.user, firm=c.firm, born=t, post=q["options"].get(12) == b"P")
                orders[key] = alive[key] = self.refs[f["ref"]] = new
            elif code == "J":
                q = c.asked[key][1]
                reasons = {0x15} if q["kind"] == "U" else cost_of_refusal(q, False) or {0x02} if over else cost_of_refusal(q, blocked)
                assert q["kind"] in "OU" and f["cl"] == q["cl"] and f["why"] in reasons and not others, (where, q)
                assert q["kind"] == "O" or blocked, where
            elif code in "XGK":
                q = c.asked[key][1]
                assert q["kind"] == {"X": "C", "G": "D", "K": "E"}[code] and f["firm"] == q["firm"] and others == {k: v for k, v in q["options"].items() if k != 28}, (where, q)
                assert code != "X" or f["sym"] == q["sym"], where
                if code == "X":
                    going, went = {k for k, w in alive.items() if self.meant(q, w)}, t
                    self.count["mass cancels of a group"] += 24 in q["options"] and len(going)
                blocked = code == "G" or blocked and code != "K"
            elif code == "Q":
                assert (channel, "Q") in c.asked, where
                assert f["n"] == used[channel] + 1, where
            else:
                assert o and o["open"], f"about an order that is not alive: {where}"
                limit = None if o["price"] in MARKET else o["price"]
                if code == "E":
                    assert 0 < f["qty"] <= o["open"] and (limit is None or (f["price"] <= limit if o["side"] == "B" else f["price"] >= limit)), (where, o)
                    assert (f["liq"] == "R") == (t == o["born"] and o["rests"] is None) or t == o["born"], where
                    o["open"] -= f["qty"]
                    o["traded"] += f["qty"]
                    self.trades[f["match"]].append((f["liq"], o, f["qty"], f["price"], t))
                    self.moves[o["ref"]].append((t, "traded", f["qty"], f["match"], f["liq"]))
                elif code == "D":
                    assert f["why"] == "Q" and f["aiq"] == "W" and f["liq"] == "R" and f["qty"] == o["open"] and t == o["born"], (where, o)
                    met = [w for w in alive.values() if w is not o and w["sym"] == o["sym"] and (w["side"] == "B") != (o["side"] == "B") and w["price"] == f["price"]]
                    assert any(f["missed"] == min(o["open"], w["open"]) for w in met), (where, o, met)
                    assert limit is None or (f["price"] <= limit if o["side"] == "B" else f["price"] >= limit), where
                    o["open"] = 0
                elif code == "C":
                    assert 0 < f["qty"] <= o["open"], (where, o)
                    o["open"] -= f["qty"]
                    ioc, market = o["tif"] == "3", limit is None
                    young = t == o["born"]
                    why = {"I": ioc and young, "G": o["post"] and young, "T": over, "U": True, "Z": market and young and not ioc or key in replaced}
                    assert why.get(f["why"]), (where, o)
                    self.count["reason " + f["why"]] += 1
                    if f["why"] in "TIGZ":
                        assert not o["open"], where
                    if f["why"] == "U":
                        asks = c.asked.get((*key, "X"), [])
                        assert any(q["qty"] == max(0, o["traded"] + o["open"]) or q["qty"] <= o["traded"] and not o["open"] for q in asks) or not o["open"] and key in going, (where, o)
                        going.discard(key)
                    self.moves[o["ref"]].append((t, "less", f["qty"]))
                elif code == "M":
                    asks = [q for q in c.asked.get((*key, "M"), []) if q["side"] == f["side"] and located(q) and {k: v for k, v in q["options"].items() if k != 28} == others]
                    assert (f["side"] == "B") == (o["side"] == "B") and any(f["qty"] == max(0, q["qty"] - o["traded"]) for q in asks), (where, o, asks)
                    if f["qty"] != o["open"]:
                        self.moves[o["ref"]].append((t, "less", o["open"] - f["qty"]))
                    o["open"], o["side"] = f["qty"], f["side"]
        assert not going, f"{c.user}: a mass cancel left {going}"
        for o in orders.values():
            assert not o["open"] or o["tif"] == "0" and o["price"] not in MARKET, f"it should not wait: {o}"
            if o["open"]:
                self.live[o["ref"]] = o
        assert not over or not any(o["open"] for o in orders.values()), f"{c.user}: an order outlived the day"

    @staticmethod
    def meant(q, o):
        """Whether this mass cancel takes this order. Its group is that of the first order of its chain, its side the newest one."""
        group, side = q["options"].get(24), q["options"].get(27)
        return q["sym"] in (o["sym"], " " * 8) and group in (None, o["group"]) and side in (None, o["side"].encode())

    def public(self, messages):
        """The public stream against what the owners were told."""
        numbers = {s.ljust(8): n for n, s in rig.STOCKS.items()}
        t, book, stage, listed, seen = 0, {}, "", {}, collections.defaultdict(list)
        for i, m in enumerate(messages):
            f = read_itch(m)
            code, where = f["code"], f"ITCH message {i + 1} {f}"
            self.count["ITCH " + code] += 1
            assert t <= f["t"] < 86_400 * 10**9 and f["tracking"] == 0, where
            t = f["t"]
            if code == "S":
                assert f["locate"] == 0, where
                stage += f["event"]
                assert "OSQMEC".startswith(stage), where
            elif code == "R":
                assert numbers[f["sym"]] == f["locate"] and f["locate"] not in listed and stage == "O", where
                assert f["cat"] in "QGSNAPZV " and f["fin"] in "DEQSGHJKC N" and f["lot"] and f["only"] in "YN" and f["auth"] in "PT" and f["short"] in "YN " and f["ipo"] in "YN " and f["luld"] in "12 " and f["etp"] in "YN " and f["inv"] in "YN", where
                listed[f["locate"]] = f["sym"]
                assert (f["lot"], f["only"], f["sub"], f["auth"], f["lev"]) == (100, "N", "Z ", "T", 0), where  # What we chose to say of a stock.
                self.directory = {k: v for k, v in f.items() if k not in ("sym", "t", "locate")}
            elif code == "H":
                assert listed[f["locate"]] == f["sym"] and f["state"] == "T" and stage == "O" and (f["kept"], f["why"]) == (" ", "    "), where
            else:
                assert stage == "OSQ" or stage == "OSQM" or stage == "OSQME" and code == "D", where
                if code in "AF":
                    o = self.refs[f["ref"]]
                    assert f["ref"] not in book and f["qty"] and f["t"] == o["born"], (where, o)
                    assert (f["side"], f["sym"], f["price"], f["locate"]) == ("B" if o["side"] == "B" else "S", o["sym"], o["price"], numbers[o["sym"]]), (where, o)
                    assert (code == "F") == (o["disp"] == "A") and f.get("firm", o["firm"]) == o["firm"], (where, o)
                    book[f["ref"]] = dict(f)
                    continue
                was = book[f["old"] if code == "U" else f["ref"]]
                assert f["locate"] == was["locate"], where
                if code == "U":
                    o = self.refs[f["ref"]]
                    assert f["t"] == o["born"] and f["qty"] and f["price"] == o["price"] and (o["disp"] == "A") == (was.get("firm") is not None), (where, o)
                    seen[f["old"]].append((t, "replaced", f["ref"]))
                    book[f["ref"]] = dict(was, ref=f["ref"], qty=f["qty"], price=f["price"])
                    del book[f["old"]]
                    continue
                if code == "D":
                    seen[f["ref"]].append((t, "gone", was["qty"]))
                    del book[f["ref"]]
                    continue
                seen[f["ref"]].append((t, "traded", f["qty"], f["match"], "A") if code == "E" else (t, "less", f["qty"]))
                assert 0 < f["qty"] <= was["qty"] and (code == "E" or f["qty"] < was["qty"]), where
                was["qty"] -= f["qty"]
                if code == "E":
                    both = self.trades[f["match"]]
                    added = [s for s in both if s[0] == "A"]
                    assert len(both) == 2 and len(added) == 1 and added[0][1]["ref"] == f["ref"] and added[0][2:] == (f["qty"], was["price"], f["t"]), (where, both)
                    both.append("public")
                if not was["qty"]:
                    del book[f["ref"]]
        assert {r: o["open"] for r, o in self.live.items()} == {r: o["qty"] for r, o in book.items()}, "the books differ"
        for match, all_ in self.trades.items():
            assert len(all_) == 3 and all_[2] == "public", f"match {match}: {all_}"
            (a, x, *one), (b, y, *two), _ = all_
            assert {a, b} == {"A", "R"} and one == two and x["sym"] == y["sym"] and (x["side"] == "B") != (y["side"] == "B") and x["user"] != y["user"], all_
        assert sorted(self.trades) == [*range(min(self.trades), min(self.trades) + len(self.trades))], "a hole in the match numbers"
        # What the public heard of each order is what its owner heard, at the same time. An end is one Delete for it.
        assert sorted(self.refs) == [*range(min(self.refs), min(self.refs) + len(self.refs))], "a hole in the order numbers"
        born = [self.refs[r]["born"] for r in sorted(self.refs)]
        assert born == sorted(born), "a later order has a lower number"
        for ref, public in seen.items():
            mine = [m for m in self.moves[ref] if not (m[1] == "traded" and m[4] == "R")]
            assert len(public) == len(mine) and all(p == m or p[1] == "gone" and p[0] == m[0] and (m[1] == "replaced" or p[2] == m[2]) for p, m in zip(public, mine)), (ref, public, mine)
        self.stage, self.waiting, self.book = stage, len(book), book


def flip(clients, public, r, times):
    """Is this reader worth anything? One byte is changed, in a message of any type, and Check has to stop at it."""
    places = collections.defaultdict(list)
    for stream in [public, *(c.heard for c in clients)]:
        for i, m in enumerate(stream):
            places[stream is public, m[:1]].append((stream, i))
    missed = collections.Counter()
    for _ in range(times):
        kind = r.choice(sorted(places))
        stream, i = r.choice(places[kind])
        was, at = stream[i], r.randrange(len(stream[i]))
        stream[i] = was[:at] + bytes([was[at] ^ 1 << r.randrange(8)]) + was[at + 1 :]
        try:
            Check(clients, public)
            missed["ITCH" if kind[0] else "OUCH", kind[1].decode(), at] += 1
        except (AssertionError, KeyError, UnicodeDecodeError, IndexError):
            pass
        stream[i] = was
    print(f"{times} changed bytes, {sum(missed.values())} not noticed: {dict(missed)}")


def ask(x, i, session, first, count):
    """Asks machine i by MoldUDP64, and takes the answer apart by hand."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(0.5)
    for _ in range(40):
        s.sendto(session + struct.pack(">QH", first, count), ("127.0.0.1", x.asks[i]))
        try:
            return packet(s.recv(65536))
        except TimeoutError:
            pass
    raise AssertionError(f"machine {i} does not answer: {x.log()}")


def packet(p):
    session, first, count, at, all_ = p[:10], *struct.unpack(">QH", p[10:20]), 20, []
    if count in (0, 0xFFFF):
        assert len(p) == 20
        return session, first, count, []
    for _ in range(count):
        n = struct.unpack(">H", p[at : at + 2])[0]
        all_.append(p[at + 2 : at + 2 + n])
        at += 2 + n
    assert at == len(p) <= 1472
    return session, first, count, all_


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--seed", type=int, default=1)
    a.add_argument("--seconds", type=float, default=40)
    a.add_argument("--one", action="store_true")
    a.add_argument("--flips", type=int, default=0, help="change one byte of what was heard, so many times, and see if it is noticed")
    a = a.parse_args()
    x = rig.Exchange(not a.one, a.seed, linger=25_000 if a.one else 120_000, options=("--file-mb", 1))
    rnd, killed, lines, last_kill = random.Random(a.seed), 0, [[], []], time.monotonic()
    try:
        ears = [rig.multicast(g, p) for g, p in zip(rig.GROUPS, x.lines)]
        clients = [Client(x, u, a.seed) for u in rig.USERS]

        def turn():
            for c in clients:
                if not c.over:
                    c.hear()
            for line, s in zip(lines, ears):
                try:
                    while True:
                        line.append(s.recv(65536))
                except BlockingIOError:
                    pass

        end = time.monotonic() + a.seconds
        while time.monotonic() < end:
            turn()
            for c in clients:
                if c.s and c.session and not c.first and sum(k not in c.done for k in c.order[-60:]) < 50:
                    for _ in range(8):
                        c.ask()
            if not a.one and time.monotonic() - last_kill > 1.5:
                last_kill = time.monotonic()
                killed += rig.kills(x, rnd)
        x.back()
        x.whole()

        def calm(seconds):
            quiet, before = 0, None
            stop = time.monotonic() + 60
            while quiet < seconds:
                began = time.monotonic()
                turn()
                now = [len(c.heard) for c in clients], [c.first if c.s else None for c in clients]
                quiet = quiet + time.monotonic() - began if now == before and all(c.s and not c.first for c in clients) else 0
                before = now
                assert time.monotonic() < stop, f"no rest: {x.log()}"

        calm(2)
        session = clients[0].session
        assert all(c.session == session for c in clients) and len(session) == 10
        now = datetime.datetime.now(zoneinfo.ZoneInfo("America/New_York"))
        since = (now - now.replace(hour=0, minute=0, second=0, microsecond=0)).total_seconds()
        clients[0].raw(b"\0\2UQ")
        clients[0].asked.setdefault((0, "Q"), []).append({})
        calm(1)
        assert abs(read_ouch(clients[0].heard[-1])["t"] / 1e9 - since) < 5, "that is not the time in New York"

        def public(i):
            all_, end = [], max(packet(p)[1] + len(packet(p)[3]) for p in lines[0][-50:])
            while len(all_) + 1 < end:
                s, first, _, more = ask(x, i, session, len(all_) + 1, 1000)
                assert s == session and first == len(all_) + 1 and more
                all_ += more
            return all_

        noon = Check(clients, public(x.led() if x.two else 0))
        waiting = noon.waiting
        # The end of the day.
        x.ended = True
        x.new_setup()
        while not all(any(m[:1] == b"S" and m[9:] == b"E" for m in c.heard) for c in clients):
            turn()
        clients[0].ask()
        calm(1)
        streams = [public(i) for i in x.machines]
        assert all(s == streams[0] for s in streams), "the two machines do not say the same to the public"
        check = Check(clients, streams[0])
        assert check.stage == "OSQMEC" and not check.waiting, check.stage
        if a.flips:
            return flip(clients, streams[0], random.Random(a.seed), a.flips)
        # From the first message, from each machine: the same bytes as were heard live.
        if x.two:
            for _ in range(2):
                i = x.led()
                for c in clients:
                    again = rig.raw(x, c.user, i)
                    assert again == c.heard, f"machine {i} tells {c.user} something else than was heard: {len(again)} and {len(c.heard)}"
                x.kill(x.up, i), x.kill(x.gate, i)
                x.wait("the other machine", lambda: x.led() not in (None, i))
                time.sleep(1)
                x.start(i), x.start_gate(i)
                x.whole()
        while not all(c.over for c in clients) and time.monotonic() < end + 300:
            turn()
        stop = time.monotonic() + 1
        while time.monotonic() < stop:
            turn()
        # Every packet of both lines, against the stream.
        ends = 0
        for line in lines:
            for p in line:
                s, first, count, some = packet(p)
                assert s == session and streams[0][first - 1 : first - 1 + len(some)] == some and first <= len(streams[0]) + 1, (s, first, count)
                ends += count == 0xFFFF
                assert count != 0xFFFF or first == len(streams[0]) + 1
        assert set(lines[0]) == set(lines[1]) or not a.one and len(set(lines[0]) ^ set(lines[1])) <= 2 * killed, "the lines differ"
        assert ends and all(c.over for c in clients), "nobody said that the session is over"
        assert x.audit(0) == {}, "orders are left in the exchange"
        print(f"{killed} kills, {sum(c.logins for c in clients)} logins, {sum(len(c.heard) for c in clients)} OUCH and {len(streams[0])} ITCH messages, {len(lines[0]) + len(lines[1])} packets, {len(check.trades)} trades, {waiting} orders waited at the end")
        print(dict(sorted(check.count.items())))
        print("directory:", check.directory)
    except BaseException:
        print(x.log())
        raise
    finally:
        x.close()


if __name__ == "__main__":
    main()
