#!/usr/bin/env python3
"""Writes a small made-up trading day in the format of Nasdaq's public day files.

    python3 tests/make_itch_day.py day.itch --seed 1 --stocks 3000 --orders 20000
    build/itch_tool --file day.itch --strict yes

The same seed and sizes give the same bytes. Only the format is real. The stocks,
names and prices are invented, though a short name may exist by chance.

The day fits together. Every order that is executed, cancelled, deleted or replaced is
on the book and has the shares. Trades take the best price first and the oldest order
at it, and nothing trades in a halted stock.

This keeps its own book and packs its own bytes. It shares no code with src/nasdaq, so
that a mistake there does not repeat here. --totals FILE writes what itch_tool should
print. A day of the usual size has every type of message but two: W (the whole market
halts) and N (ended in 2014). --rare yes adds those.
"""
import argparse
import random
import struct
from collections import Counter

NS = 1_000_000_000
TICK = 100  # One cent, in ten-thousandths of a dollar.
NAMES = {
    "S": "system event", "R": "stock directory", "H": "trading action", "Y": "short sale restriction",
    "L": "participant position", "V": "breaker levels", "W": "breaker status", "K": "IPO quoting period",
    "J": "auction collar", "h": "operational halt", "A": "order added", "F": "order added, with a name",
    "E": "order executed", "C": "order executed at another price", "X": "order cancelled in part", "D": "order deleted",
    "U": "order replaced", "P": "hidden trade", "Q": "cross", "B": "trade broken",
    "I": "imbalance", "N": "retail interest", "O": "direct listing",
}
MAKERS = ["AAAA", "BBBB", "CCC", "DDDD"]


def clock(hours, minutes=0, seconds=0):
    return ((hours * 60 + minutes) * 60 + seconds) * NS


class Order:
    __slots__ = ("ref", "side", "left", "price")

    def __init__(self, ref, side, left, price):
        self.ref, self.side, self.left, self.price = ref, side, left, price


class Stock:
    def __init__(self, locate, name, listed, price):
        self.locate, self.name, self.listed, self.price = locate, name.encode().ljust(8), listed, price
        self.orders = {}
        self.open = False  # May trade.

    def best(self, side):
        """The order that trades next on this side: best price, then oldest."""
        mine = [o for o in self.orders.values() if o.side == side]
        return min(mine, key=lambda o: (-o.price if side == "B" else o.price, o.ref), default=None)


class Day:
    def __init__(self, seed):
        self.rnd = random.Random(seed)
        self.out = bytearray()
        self.now = 0
        self.refs = self.matches = 0
        self.count, self.shares = Counter(), Counter()
        self.breakable = []  # Match number, stock, shares that counted as volume. Not crosses: the document does not list them.

    # One message. The first 11 bytes are the same in all of them.
    def say(self, kind, locate, layout="", *fields):
        message = struct.pack(">cHH", kind.encode(), locate, self.rnd.randrange(8)) + self.now.to_bytes(6, "big") + struct.pack(">" + layout, *fields)
        self.out += struct.pack(">H", len(message)) + message
        self.count[kind] += 1

    def spread(self, items, start, end):
        """Goes through the items while the clock goes from start to end."""
        items = list(items)
        for i, item in enumerate(items):
            step = (end - start) // len(items)
            self.now = max(self.now, start + i * step + self.rnd.randrange(max(step, 1)))
            yield item

    def ref(self):
        self.refs += self.rnd.randrange(1, 9)
        return self.refs

    def match(self):
        self.matches += self.rnd.randrange(1, 4)
        return self.matches

    def trade(self, stock, shares):
        """A match number for something that may be broken later."""
        self.breakable.append((self.match(), stock, shares))
        return self.matches

    def event(self, code):
        self.say("S", 0, "c", code)

    def state(self, stock, state, reason=b"    "):
        self.say("H", stock.locate, "8scc4s", stock.name, state, b" ", reason.ljust(4))
        stock.open = state == b"T"

    def size(self):
        return self.rnd.choice([100, 100, 100, 200, 300, 500, 1000, self.rnd.randrange(1, 100)])

    # Bids stay below the stock's price and asks above it, so the book is never crossed.
    def level(self, stock, side):
        away = TICK * self.rnd.choice([1, 1, 1, 2, 2, 3, 4, 5, 8, 20])
        return stock.price - away if side == "B" else stock.price + away

    def add(self, stock):
        o = Order(self.ref(), self.rnd.choice("BS"), self.size(), 0)
        o.price = self.level(stock, o.side)
        stock.orders[o.ref] = o
        named = self.rnd.random() < 0.1
        name = [self.rnd.choice(MAKERS).encode().ljust(4)] if named else []
        self.say("F" if named else "A", stock.locate, "QcI8sI" + "4s" * named, o.ref, o.side.encode(), o.left, stock.name, o.price, *name)
        self.shares["added"] += o.left

    def take(self, stock, o, shares, total):
        o.left -= shares
        assert o.left >= 0
        self.shares[total] += shares
        if not o.left:
            del stock.orders[o.ref]

    def execute(self, stock):
        """Somebody buys or sells against the best orders. Without one, a hidden order trades."""
        o = stock.best(self.rnd.choice("BS"))
        shares = self.size()
        if o is None or self.rnd.random() < 0.15:
            self.say("P", stock.locate, "QcI8sIQ", 0, b"B", shares, stock.name, stock.price, self.trade(stock, shares))
            self.shares["hidden"] += shares
            return
        shares = min(shares, o.left)
        if self.rnd.random() < 0.1:  # A little better for whoever came last.
            price = o.price + (TICK // 2 if o.side == "S" else -TICK // 2)
            self.say("C", stock.locate, "QIQcI", o.ref, shares, self.trade(stock, shares), b"Y", price)
        else:
            self.say("E", stock.locate, "QIQ", o.ref, shares, self.trade(stock, shares))
        self.take(stock, o, shares, "executed")

    def shrink(self, stock, o):
        if o.left > 1:
            shares = self.rnd.randrange(1, o.left)
            self.say("X", stock.locate, "QI", o.ref, shares)
            self.take(stock, o, shares, "cancelled")

    def delete(self, stock, o):
        self.say("D", stock.locate, "Q", o.ref)
        self.take(stock, o, o.left, "deleted")

    def replace(self, stock, o):
        new = Order(self.ref(), o.side, self.size(), self.level(stock, o.side))
        self.say("U", stock.locate, "QQII", o.ref, new.ref, new.left, new.price)
        self.take(stock, o, o.left, "replaced")
        stock.orders[new.ref] = new
        self.shares["added"] += new.left

    def step(self, stock):
        """One thing that happens in a stock in the ordinary course of the day."""
        x = self.rnd.random()
        if not stock.orders or x < 0.5:
            return self.add(stock)
        if x < 0.68 and stock.open:
            return self.execute(stock)
        o = self.rnd.choice(list(stock.orders.values()))
        [self.shrink, self.delete, self.replace][0 if x < 0.75 else 1 if x < 0.92 else 2](stock, o)

    def imbalance(self, stock, cross):
        paired, extra = self.rnd.randrange(50) * 100, self.rnd.randrange(-9, 10) * 100
        direction = b"N" if not extra else b"B" if extra > 0 else b"S"
        self.say("I", stock.locate, "QQc8sIIIcc", paired, abs(extra), direction, stock.name, stock.price, stock.price, stock.price, cross, b"L")

    def cross(self, stock, kind):
        """An auction at one price. Shown bids above that price trade in it too, against hidden orders."""
        shares, price = self.rnd.randrange(40) * 100, stock.price - 2 * TICK
        while (o := stock.best("B")) and o.price > price:
            self.say("C", stock.locate, "QIQcI", o.ref, o.left, self.trade(stock, 0), b"N", price)
            shares += o.left
            self.shares["not printed"] += o.left
            self.take(stock, o, o.left, "executed")
        self.say("Q", stock.locate, "Q8sIQc", shares, stock.name, price if shares else 0, self.match(), kind)
        self.shares["crossed"] += shares

    def break_one(self):
        if not self.breakable:
            return
        number, stock, shares = self.breakable.pop(self.rnd.randrange(len(self.breakable)))
        self.say("B", stock.locate, "Q", number)
        self.shares["broken"] += shares


def symbol(i):
    """0 to A, 25 to Z, 26 to AA, and so on, in no known order."""
    name = ""
    while i >= 0:
        name, i = chr(65 + i % 26) + name, i // 26 - 1
    return name


def make(seed, stocks, orders, rare):
    d = Day(seed)
    rnd = d.rnd
    every = []
    for locate, i in enumerate(sorted(rnd.sample(range(26, 26 + 6 * stocks), stocks), key=symbol), 1):
        every.append(Stock(locate, symbol(i), rnd.choice("QQGSNAPZV"), rnd.randrange(300, 40000) * TICK))
    # Four of them have a part to play, and are listed on Nasdaq.
    ipo, direct, paused, stopped = every[:4]
    for s in every[:4]:
        s.listed = "Q"
    ordinary = [s for s in every if s not in (ipo, direct)]

    d.now = clock(3)
    d.event(b"O")
    for s in d.spread(every, clock(3, 5), clock(3, 10)):
        ours, fund = s.listed in "QGS", rnd.random() < 0.2
        d.say("R", s.locate, "8sccIcc2scccccIc", s.name, s.listed.encode(), b"N" if ours else b" ", 100, b"N",
              b"Q" if fund else b"C", b"E " if fund else b"Z ", b"P", b"N" if ours else b" ",
              (b"Y" if s is ipo else b"N") if ours else b" ", b"1" if fund else b"2", b"Y" if fund else b"N", int(fund), b"N")
    for s in d.spread(every, clock(3, 10), clock(3, 15)):
        if s in ordinary:
            d.state(s, b"T")
        else:
            d.state(s, b"H", b"IPO1")
        d.say("Y", s.locate, "8sc", s.name, b"0")
    for s in d.spread(rnd.sample(every, max(4, len(every) // 10)), clock(3, 15), clock(3, 20)):
        d.say("L", s.locate, "4s8sccc", rnd.choice(MAKERS).encode().ljust(4), s.name, rnd.choice([b"Y", b"N"]), b"N", b"A")
    d.now = clock(3, 30)
    d.say("V", 0, "QQQ", *(part * 6000 * 10**6 for part in (93, 87, 80)))  # The index at 6,000, less 7, 13 and 20 percent.

    d.now = clock(4)
    d.event(b"S")
    # A few stocks have most of the trading.
    busy = ordinary[: max(2, len(ordinary) // 50)]
    pick = lambda: rnd.choice(busy) if rnd.random() < 0.7 else rnd.choice(ordinary)
    for _ in d.spread(range(orders // 5), clock(4), clock(9, 28)):
        d.step(pick())
    for s in d.spread(busy[:50], clock(9, 28), clock(9, 30)):
        d.imbalance(s, b"O")
    d.now = clock(9, 30)
    d.event(b"Q")
    for s in d.spread(ordinary, clock(9, 30), clock(9, 30, 5)):
        d.cross(s, b"O")

    def trade(share, start, end):
        for _ in d.spread(range(orders * share // 100), start, end):
            d.step(pick())

    trade(15, clock(9, 31), clock(10))
    # Today's new stock. At first its orders only gather.
    d.say("K", 0, "8sIcI", ipo.name, 10 * 3600 + 300, b"A", ipo.price)
    d.now = clock(10, 5)
    d.state(ipo, b"Q", b"IPOQ")
    for _ in d.spread(range(20), clock(10, 5), clock(10, 15)):
        d.step(ipo)
        d.imbalance(ipo, b"H")
    d.cross(ipo, b"H")
    d.state(ipo, b"T")
    # One that lists itself and sells new shares. Its price has to stay between bounds.
    d.state(direct, b"Q", b"IPOQ")
    for i in d.spread(range(5), clock(10, 16), clock(10, 17)):
        p = direct.price
        d.say("O", direct.locate, "8scIIIQII", direct.name, b"Y" if i == 4 else b"N", p * 8 // 10, p * 18 // 10, p, clock(10, 16), p * 9 // 10, p * 11 // 10)
    d.cross(direct, b"H")
    d.state(direct, b"T")
    busy += [ipo, direct]

    trade(10, clock(10, 20), clock(11))
    # A price moved too fast: five minutes of pause, then an auction.
    d.state(paused, b"P", b"LUDP")
    d.say("Y", paused.locate, "8sc", paused.name, b"1")
    p = paused.price
    d.say("J", paused.locate, "8sIIII", paused.name, p, p * 105 // 100, p * 95 // 100, 0)
    d.now = clock(11, 0, 1)
    d.state(paused, b"Q", b"T7")
    for _ in d.spread(range(20), clock(11, 0, 1), clock(11, 5)):
        d.step(paused)
        d.imbalance(paused, b"H")
    d.cross(paused, b"H")
    d.state(paused, b"T")
    # Trouble at another of Nasdaq's three markets. Here trading goes on.
    d.say("h", stopped.locate, "8scc", stopped.name, b"X", b"H")
    trade(20, clock(11, 6), clock(13))
    d.say("h", stopped.locate, "8scc", stopped.name, b"X", b"T")
    if rare:
        d.say("N", stopped.locate, "8sc", stopped.name, b"A")
        d.say("W", 0, "c", b"1")
        for s in every:
            d.state(s, b"H", b"MWC1")
        d.now = clock(13, 15)
        for s in every:
            d.state(s, b"Q", b"MWCQ")
        for s in d.spread(every, clock(13, 20), clock(13, 21)):
            d.cross(s, b"H")
            d.state(s, b"T", b"MWCQ")
    trade(30, clock(13, 30), clock(15, 50))
    for s in d.spread(busy[:50], clock(15, 50), clock(16)):
        d.imbalance(s, b"C")
    d.now = clock(16)
    d.event(b"M")
    for s in d.spread(every, clock(16), clock(16, 0, 5)):
        d.cross(s, b"C")
    for s in d.spread(busy[:50], clock(16, 0, 5), clock(16, 5)):
        d.imbalance(s, b"A")
    for _ in d.spread(range(5), clock(16, 10), clock(16, 30)):
        d.break_one()
    trade(5, clock(16, 30), clock(20))
    d.now = clock(20)
    d.event(b"E")
    # What nobody took is taken off, but for a few that are good for longer.
    left = [(s, o) for s in every for o in s.orders.values()]
    for s, o in d.spread(left[len(left) // 20:], clock(20), clock(20, 5)):
        d.delete(s, o)
    d.break_one()
    d.now = clock(20, 5)
    d.event(b"C")
    return d, every


def totals(d, every):
    c, s = d.count, d.shares
    left = [o.left for x in every for o in x.orders.values()]
    out = [f"{t} {NAMES[t]:<30} {c[t]:12}" for t in NAMES if c[t]]
    out.append(f"{'':32} {'messages':>12} {'shares':>16}")
    for what, kinds, shares in [("added, replacements included", "AFU", "added"), ("executed", "EC", "executed"), ("cancelled", "X", "cancelled"),
                                ("deleted", "D", "deleted"), ("replaced", "U", "replaced"), ("hidden", "P", "hidden"), ("crossed", "Q", "crossed"), ("broken", "B", "broken")]:
        out.append(f"{what:<32} {sum(c[k] for k in kinds):12} {s[shares]:16}")
    out.append(f"{'orders left on the book':<32} {len(left):12} {sum(left):16}")
    out.append(f"{'volume':<32} {'':12} {s['executed'] - s['not printed'] + s['hidden'] + s['crossed'] - s['broken']:16}")
    out.append(f"{'stocks':<32} {len(every):12}")
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("file")
    p.add_argument("--seed", type=int, default=1)
    p.add_argument("--stocks", type=int, default=3000, help="4 to 10000")
    p.add_argument("--orders", type=int, default=20000, help="how many times something happens in a stock")
    p.add_argument("--rare", choices=["yes", "no"], default="no")
    p.add_argument("--totals", help="write here what itch_tool should print")
    a = p.parse_args()
    if not 4 <= a.stocks <= 10000 or a.orders < 0:
        p.error("4 to 10000 stocks, and not less than 0 orders")
    day, stocks = make(a.seed, a.stocks, a.orders, a.rare == "yes")
    with open(a.file, "wb") as f:
        f.write(day.out)
    if a.totals:
        with open(a.totals, "w") as f:
            f.write(totals(day, stocks))
