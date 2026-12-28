"""Tapes, in Python: reads the head of one, and writes the made-up day.

    python3 day/tape.py out.tape --seed 7

The layout is that of src/day/tape.hpp. The made-up day is one invented stock for 90
seconds, from 09:29:50 to 09:31:20, with a rush at 9:30. Nothing in it comes from a real
market. The same seed always gives the same bytes.

It is made with a book of its own, so it knows which waiting order each trade has to
meet, and writes that on the tape. Trader 1 only waits. Trader 2 only takes.
"""

import argparse
import collections
import math
import random
import struct
import subprocess
import sys
import zlib
from dataclasses import dataclass
from pathlib import Path

sys.path.insert(1, str(Path(__file__).resolve().parent.parent / "tests"))
import make_itch_day  # noqa: E402

HEAD = struct.Struct("<QQQQqqIIII")  # magic lines trades standing first last from ticks crc zero
LINE = struct.Struct("<qIIIIHHHBB")  # due target price qty want wants stock trader act side
TRADE = struct.Struct("<II")  # line qty
assert (HEAD.size, LINE.size, TRADE.size) == (64, 32, 8)
MAGIC = 0x3145504154584C46
MADE_UP, NASDAQ = 0, 1
TAKE, WAIT, CANCEL, REPLACE = 2, 3, 4, 5
SECOND = 10**9
FIRST = ((9 * 60 + 29) * 60 + 50) * SECOND
OPEN, SECONDS = 10, 90  # The rush begins this long after the first line.


class BadTape(Exception):
    pass


@dataclass(frozen=True)
class Tape:
    path: Path
    lines: int
    trades: int
    standing: int
    first: int
    last: int
    real: bool

    def rows(self):
        """Every line, from the first, as LINE has it."""
        with open(self.path, "rb") as f:
            f.seek(HEAD.size)
            left = self.lines
            while left:
                data = f.read(min(left, 1 << 15) * LINE.size)
                if len(data) < LINE.size:
                    raise BadTape(f"{self.path} ends too early")
                left -= len(data) // LINE.size
                yield from LINE.iter_unpack(data)


    def crowd(self):
        """The most orders that can wait at once, and how many traders there are. What trades is not taken off, so
        there may be fewer. Only single bytes are looked at, or a day of millions of lines would take minutes."""
        most = now = 0
        traders = set()
        with open(self.path, "rb") as f:
            f.seek(HEAD.size)
            for at in range(0, self.lines, 1 << 15):
                data = f.read(min(self.lines - at, 1 << 15) * LINE.size)
                acts = data[30 :: LINE.size]
                now += acts.count(0) + acts.count(WAIT) - acts.count(CANCEL)
                most = max(most, now + acts.count(CANCEL))
                traders |= set(zip(data[28 :: LINE.size], data[29 :: LINE.size], strict=True))
        return most, len(traders)


# When there is trading in the day of make_itch_day. In between it is quiet, and a fault there would show nothing.
BUSY = (("09:32", "09:58"), ("10:21", "10:58"), ("11:07", "12:58"), ("13:31", "15:48"))


def many_stocks(path, build, seed, stocks):
    """A made-up day in Nasdaq's own file format, and build/day cuts 9:30 to 16:00 out of it. It has everything
    that such a file has: orders that wait at the start, cancels in part, replaces, halts."""
    day, _ = make_itch_day.make(seed, stocks, 200_000, rare=False)
    file = Path(path).with_suffix(".itch")
    file.write_bytes(day.out)
    command = [build / "day", "cut", "--file", file, "--out", path, "--from", "09:30", "--minutes", 390, "--made-up", "yes"]
    cut = subprocess.run([str(x) for x in command], capture_output=True, text=True)
    file.unlink()
    if cut.returncode:
        raise BadTape(f"build/day could not cut the made-up day: {cut.stderr.strip()}")
    return read(path)


def read(path):
    path = Path(path)
    try:
        with open(path, "rb") as f:
            data = f.read(HEAD.size)
        size = path.stat().st_size
    except OSError as e:
        raise BadTape(f"{path}: {e.strerror}") from None
    if len(data) < HEAD.size:
        raise BadTape(f"{path} is too short for a tape")
    magic, lines, trades, standing, first, last, source, *_ = HEAD.unpack(data)
    if magic != MAGIC or size != HEAD.size + lines * LINE.size + trades * TRADE.size:
        raise BadTape(f"{path} is not a whole tape")
    return Tape(path, lines, trades, standing, first, last, source != MADE_UP)


class Book:
    """One side holds, for each price, a line of waiting orders: [name, shares left], oldest first."""

    def __init__(self):
        self.side = ({}, {})
        self.where = {}  # name -> (side, price)

    def best(self, side):
        prices = self.side[side]
        return (min if side else max)(prices) if prices else None

    def add(self, name, side, price, qty):
        self.side[side].setdefault(price, collections.deque()).append([name, qty])
        self.where[name] = side, price

    def drop(self, name):
        side, price = self.where.pop(name)
        line = self.side[side][price]
        line.remove(next(o for o in line if o[0] == name))
        if not line:
            del self.side[side][price]

    def order(self, name):
        side, price = self.where[name]
        return next(o for o in self.side[side][price] if o[0] == name)


def rate(at):
    """How many orders a second. Thin before the open, a rush at 9:30, then busy."""
    if at < OPEN:
        return 700
    return 1500 + 3000 * math.exp(-(at - OPEN) / 6)


def made_up(path, seed, seconds=SECONDS, busy=1.0):
    """Only random() is used, because Python promises that it never changes for a seed."""
    rnd = random.Random(f"a made-up day {seed}")
    below = lambda n: int(rnd.random() * n)  # noqa: E731
    book, names = Book(), []
    lines, trades = bytearray(), bytearray()
    count = made = 0
    middle = 5000.0

    def write(due, act, side, price, qty, target=0, wants=()):
        nonlocal count, made
        trader = 2 if act == TAKE else 1
        lines.extend(LINE.pack(due, target, price, qty, made, len(wants), 1, trader, act, side))
        for want in wants:
            trades.extend(TRADE.pack(*want))
        made += len(wants)
        count += 1
        return count

    def wait(due, side, price):
        qty = 1 + below(12) * 25
        name = write(due, WAIT, side, price, qty)
        book.add(name, side, price, qty)
        names.append(name)

    def any_order():
        """One that waits. New ones are changed far more often than old ones, as in life."""
        for _ in range(8):
            i = len(names) - 1 - int(len(names) * rnd.random() ** 3)
            if names[i] in book.where:
                return names[i]
            names[i] = names[-1]  # It is gone, so its place can be used.
            names.pop()
        return None

    def step(due):
        nonlocal middle
        middle += (rnd.random() - 0.5) * 0.15
        roll, side = rnd.random(), below(2)
        waiting, name = len(book.where), any_order()
        if roll < 0.12:  # Somebody takes what stands first.
            price = book.best(1 - side)
            if price is None or waiting < 100:
                return wait(due, side, away(side))
            line, wants = book.side[1 - side][price], []
            left = 1 + below(line[0][1] if rnd.random() < 0.8 else sum(q for _, q in line))
            asked = left
            while left:
                first = line[0]
                took = min(left, first[1])
                wants.append((first[0], took))
                first[1] -= took
                left -= took
                if not first[1]:
                    book.drop(first[0])
            write(due, TAKE, side, price, asked, wants=wants)
        elif roll < 0.55 + min(waiting, 4000) / 20000 and name and waiting > 500:
            side, price = book.where[name]
            order = book.order(name)
            if rnd.random() < 0.12 and order[1] > 1:
                return shrink(due, name, order, side, price)
            write(due, CANCEL, side, 0, 0, target=name)
            book.drop(name)
        else:
            wait(due, side, away(side))

    total = {}  # What an order that was made smaller had traded already counts in its new size.

    def shrink(due, name, order, side, price):
        left = 1 + below(order[1] - 1)
        done = total.get(name, size_of(lines, name)) - order[1]
        new = write(due, REPLACE, side, price, done + left, target=name)
        order[0], order[1] = new, left
        total[new] = done + left
        del book.where[name]
        book.where[new] = side, price
        names.append(new)

    def away(side):
        """A price for one who waits: near the middle, and never one that trades at once."""
        price = round(middle + (1 if side else -1) * (0.5 + 12 * rnd.random() ** 2))
        other = book.best(1 - side)
        if other is not None:
            price = max(price, other + 1) if side else min(price, other - 1)
        return price

    for _ in range(1000):
        side = below(2)
        wait(0, side, away(side))
    standing = count
    at, first, last = 0.0, 0, 0
    while True:
        # Orders come in bunches: most follow the one before within a moment.
        mean = 1 / (rate(at) * busy)
        at += rnd.random() * mean * 0.4 if rnd.random() < 0.7 else -math.log(1 - rnd.random()) * mean * 2.86
        if at >= seconds:
            break
        last = FIRST + int(at * SECOND)
        first = first or last
        step(last)
    body = bytes(lines) + bytes(trades)
    head = HEAD.pack(MAGIC, count, made, standing, first, last, MADE_UP, 100, zlib.crc32(body), 0)
    path = Path(path)
    unfinished = path.with_name(path.name + ".part")
    unfinished.write_bytes(head + body)
    unfinished.rename(path)
    return read(path)


def size_of(lines, name):
    return LINE.unpack_from(lines, (name - 1) * LINE.size)[3]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Writes the made-up day.")
    parser.add_argument("out")
    parser.add_argument("--seed", type=int, default=7)
    parser.add_argument("--seconds", type=int, default=SECONDS)
    options = parser.parse_args()
    print(made_up(options.out, options.seed, options.seconds))
