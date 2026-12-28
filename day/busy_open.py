"""Writes a made-up open of thousands of stocks, the hardest minutes an exchange has, or their whole day.

    python3 day/busy_open.py out.tape                       to 09:35, about 7 million orders, a minute of work
    python3 day/busy_open.py out.tape --to 40 --stocks 500  40 seconds after 09:29:50, 500 stocks
    python3 day/busy_open.py out.tape --to 23420 --scale 0.03
                                                            the whole day to 16:00:10, 3 orders in 100. 7 million

The day of tape.py is one stock, whose books stay in the processor's fast memory. Here
400,000 orders wait before the first one comes, in 8,000 stocks, and in the first second
after 9:30 come 500,000 more. A few stocks get most of it, as on any market. How many orders
come when is rounded to be like a real busy day. No order, price or name comes from one.
The same seed always gives the same bytes.

A whole day with --scale 1 has about 230 million orders. All are kept in memory until the end, so take a part of them.

It has books of its own, so it knows which waiting orders each trade has to meet, and
writes that on the tape. Trader 1 only waits. Trader 2 only takes.
"""

import argparse
import bisect
import itertools
import math
import random
import struct
import zlib
from pathlib import Path

import tape
from tape import CANCEL, FIRST, OPEN, REPLACE, SECOND, TAKE, WAIT

PART = 100  # Pieces of a second. In each one the orders come at any moment.
LINE, TRADE = tape.LINE.pack, struct.Struct("<II").pack
CLOSE = 6.5 * 3600  # Seconds after the open.
END = 16 * 3600 * SECOND  # The same as a time. Then nobody wants to wait any longer.
SETTLED = 310  # Seconds after 09:29:50. Until then the books fill up. If that went on all day, millions would wait at its end.


def rate(at):
    """How many orders a second, for all stocks together, so many seconds after 09:29:50. Most come
    in the first moment, then fewer and fewer until shortly before the close. After it what still waits is taken back."""
    after = at - OPEN
    if after < 0:
        return 8_000
    left = CLOSE - after
    if left <= 0:
        return 150_000
    busy = 7_000 + 10_000 * math.exp(-max(0, after - 300) / 5_000) + 10_000 * math.exp(-left / 600)
    return busy + 35_000 * math.exp(-after / 20) + 850_000 * math.exp(-after / 0.75) + 60_000 * math.exp(-left / 25)


class Stock:
    """Two sides, each {price: {name: [shares left, shares traded]}}. A dict keeps the order in which
    things were put in, so the first name in it is the oldest."""

    __slots__ = ("best", "middle", "names", "number", "sides", "where")

    def __init__(self, number, middle):
        self.number, self.middle = number, middle
        self.sides, self.best = ({}, {}), [0, 0]  # The best price of each side, or 0.
        self.where = {}  # name -> (side, price)
        self.names = []  # Some of them are gone.

    def add(self, name, side, price, order):
        self.sides[side].setdefault(price, {})[name] = order
        self.where[name] = side, price
        self.names.append(name)
        best = self.best[side]
        if not best or (price < best if side else price > best):
            self.best[side] = price

    def drop(self, name):
        side, price = self.where.pop(name)
        level = self.sides[side][price]
        order = level.pop(name)
        if not level:
            del self.sides[side][price]
            if price == self.best[side]:
                self.best[side] = (min if side else max)(self.sides[side], default=0)
        return side, price, order


def busy_open(path, seed=1, to=310, stocks=8_000, standing=400_000, scale=1.0):
    rnd = random.Random(f"a busy open {seed}").random  # Python promises that it never changes for a seed.
    all_stocks = [Stock(n + 1, 500 + rnd() ** 3 * 30_000) for n in range(stocks)]
    # The first is asked for most. Where a random number falls among the sums says which one is meant.
    sums = list(itertools.accumulate(1 / (n + 12) ** 0.85 for n in range(stocks)))
    lines, trades = bytearray(), bytearray()
    count = made = 0

    def pick():
        return all_stocks[bisect.bisect_left(sums, rnd() * sums[-1])]

    def price_for(s, side):
        """Near the middle, more often close to it, and never one that trades at once."""
        away = 0.5 + 60 * rnd() ** 4
        price, other = round(s.middle + (away if side else -away)), s.best[1 - side]
        if other:
            price = max(price, other + 1) if side else min(price, other - 1)
        return max(price, 1)

    def wait(due, s, side):
        nonlocal count
        price, qty = price_for(s, side), 100 * (1 + int(rnd() ** 3 * 9))
        if s.best[1 - side] == price:  # At the lowest price of all there is no room below the sellers.
            return
        lines.extend(LINE(due, 0, price, qty, made, 0, s.number, 1, WAIT, side))
        count += 1
        s.add(count, side, price, [qty, 0])

    def take(due, s, side):
        nonlocal count, made
        price = s.best[1 - side]
        level = s.sides[1 - side][price]
        name, order = next(iter(level.items()))
        # Mostly a part of the first one, and now and then all that waits at that price.
        asked = left = sum(o[0] for o in level.values()) if rnd() < 0.03 else 1 + int(rnd() * order[0])
        met = 0
        while left:
            took = min(left, order[0])
            trades.extend(TRADE(name, took))
            order[0], order[1], left, met = order[0] - took, order[1] + took, left - took, met + 1
            if not order[0]:
                s.drop(name)
                if left:
                    name, order = next(iter(level.items()))
            if met == 900:  # The exchange stops at 1,000.
                asked -= left
                break
        lines.extend(LINE(due, 0, price, asked, made, met, s.number, 2, TAKE, side))
        count, made = count + 1, made + met

    def change(due, s, name, away):
        """Taken back, or put somewhere else. The new size counts what has traded."""
        nonlocal count
        side, price, order = s.drop(name)
        if away:
            lines.extend(LINE(due, name, 0, 0, made, 0, s.number, 1, CANCEL, side))
            count += 1
            return
        new = price_for(s, side)
        if new == price or new == s.best[1 - side]:
            new, order[0] = price, order[0] + 100  # More at the same price: it goes to the end of the line too.
        lines.extend(LINE(due, name, new, order[0] + order[1], made, 0, s.number, 1, REPLACE, side))
        count += 1
        s.add(count, side, new, order)

    def step(due):
        s, roll = pick(), rnd()
        s.middle = max(20.0, s.middle + (rnd() - 0.5) * 0.4)
        side = int(rnd() * 2)
        if due >= END and not s.where:
            return
        if due < END and roll < 0.02 and s.best[1 - side]:
            return take(due, s, side)
        gone = 0.39 if due < FIRST + SETTLED * SECOND else 0.45 if due < END else 1  # Up to here an order is taken back, and in the next 0.12 changed.
        if roll < gone + 0.12 and (len(s.where) > 20 or due >= END):
            for _ in range(8):  # New ones are changed far more often than old ones.
                i = len(s.names) - 1 - int(len(s.names) * rnd() ** 3)
                name = s.names[i]
                s.names[i] = s.names[-1]
                s.names.pop()
                if name in s.where:
                    return change(due, s, name, roll < gone)
        if due < END:
            wait(due, s, side)

    while count < standing:
        wait(0, pick(), int(rnd() * 2))
    first = last = 0
    for part in range(int(to * PART)):
        many = rate(part / PART) * scale / PART
        whole = many * (0.5 + rnd())  # Never even, not even within a second.
        if part >= SETTLED * PART:
            whole += rnd()  # A quiet moment asks for less than one. Always rounded down, nothing would come all day.
        for at in sorted(rnd() for _ in range(int(whole))):
            last = FIRST + int((part + at) / PART * SECOND)
            first = first or last
            step(last)
    body = bytes(lines) + bytes(trades)
    head = tape.HEAD.pack(tape.MAGIC, count, made, standing, first, last, tape.MADE_UP, 100, zlib.crc32(body), 0)
    path = Path(path)
    unfinished = path.with_name(path.name + ".part")
    unfinished.write_bytes(head + body)
    unfinished.rename(path)
    return tape.read(path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Writes a made-up open, or a whole day, of thousands of stocks.")
    parser.add_argument("out")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--to", type=float, default=310, help="seconds after 09:29:50. The open is at 10, the close at 23410")
    parser.add_argument("--stocks", type=int, default=8_000)
    parser.add_argument("--standing", type=int, default=400_000, help="orders that wait at the start")
    parser.add_argument("--scale", type=float, default=1, help="so many times as many orders")
    o = parser.parse_args()
    print(busy_open(o.out, o.seed, o.to, o.stocks, o.standing, o.scale))
