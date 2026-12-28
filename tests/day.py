#!/usr/bin/env python3
"""Plays made-up Nasdaq days to build/day, with wrong executions hidden in them.

    python3 tests/day.py          the days, and the tapes
    python3 tests/day.py bugs     breaks the core and the translator, and looks if the days or day_rules notice

A wrong execution takes an order that is not first in line. "day check" has to find
every one of them and nothing else. The tapes are played once more by the matching
rules in Python (reference_match.py), which share no code with either program.

The last days are not like a market at all: any order may trade at any moment. A slow, simple
book here says in which box each message belongs, and `day check` has to say the same.
"""
import os
import random
import re
import resource
import shutil
import struct
import subprocess
import sys
import tempfile
from collections import defaultdict
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import make_itch_day as made  # noqa: E402
import reference_match as rules  # noqa: E402

HEAD = struct.Struct("<QQQQqqIIII")  # magic lines trades standing first last from ticks crc zero
LINE = struct.Struct("<qIIIIHHHBB")  # due target price qty want wants stock trader act side
TRADE = struct.Struct("<II")  # line qty
FAR = 1_999_999_900
rules.ROOM = 1 << 30
WILD = int(os.environ.get("WILD", 20))  # How many days like no market.
Honest = made.Day


class Day(Honest):
    """The ordinary made-up day, and what it leaves out: wrong executions, one order that
    takes many, bids that meet asks in a halt, parts of a cent, and prices of 200,000 dollars."""

    chance = 0.0  # Of a wrong execution.

    def __init__(self, seed):
        super().__init__(seed)
        self.dice = random.Random(seed + 1000)
        self.wrong = []  # Numbers of messages.
        self.sweeps = self.met = self.printed_n = 0

    def say(self, kind, locate, layout="", *fields):
        self.printed_n += kind == "C" and fields[3] == b"N"
        super().say(kind, locate, layout, *fields)

    def level(self, stock, side):
        price = super().level(stock, "BS"[side == "B"] if not stock.open and self.dice.random() < 0.3 else side)
        if side == "S" and self.dice.random() < 0.01:
            return FAR
        return price + 37 * (stock.locate % 7 == 0)

    def execute(self, stock):
        side = self.dice.choice("BS")
        line = sorted((o for o in stock.orders.values() if o.side == side and o.price != FAR), key=lambda o: (-o.price if side == "B" else o.price, o.ref))
        dice = self.dice.random()
        if len(line) > 1 and dice < self.chance:
            o = self.dice.choice(line[1:])
            shares = self.dice.randrange(1, o.left + 1)
            if self.dice.random() < 0.2:
                self.say("C", stock.locate, "QIQcI", o.ref, shares, self.trade(stock, shares), b"Y", o.price + made.TICK * self.dice.choice([-1, 1]))
            else:
                self.say("E", stock.locate, "QIQ", o.ref, shares, self.trade(stock, shares))
            self.wrong.append(self.count.total())
            self.take(stock, o, shares, "executed")
        elif len(line) > 1 and dice < self.chance + 0.2:
            self.sweeps += 1
            for o in line[: self.dice.randrange(2, 6)]:  # All at one time. Only the last may be left with some.
                shares = o.left if o is not line[-1] else self.dice.randrange(1, o.left + 1)
                self.say("E", stock.locate, "QIQ", o.ref, shares, self.trade(stock, shares))
                self.take(stock, o, shares, "executed")
        else:
            super().execute(stock)

    def cross(self, stock, kind):
        """First whatever meets is traded, at one price. Then the auction goes on as usual."""
        while (bid := stock.best("B")) and (ask := stock.best("S")) and bid.price >= ask.price:
            self.met += 1
            for o in (bid, ask):
                self.say("C", stock.locate, "QIQcI", o.ref, o.left, self.trade(stock, 0), b"N", stock.price)
                self.shares["not printed"] += o.left
                self.take(stock, o, o.left, "executed")
        while (ask := stock.best("S")) and ask.price < stock.price:  # Or the next ordinary bid would meet it.
            self.say("C", stock.locate, "QIQcI", ask.ref, ask.left, self.trade(stock, 0), b"N", stock.price)
            self.shares["not printed"] += ask.left
            self.take(stock, ask, ask.left, "executed")
        super().cross(stock, kind)


made.Day = Day

SAME, PARTS, OTHER, DIFFERENT = "same orders, same shares", "the same, at a price with parts of a cent", "the same, but Nasdaq's price was not the one shown", "DIFFERENT"
HIDDEN, IN_CROSS, SUM, BROKEN = "with a hidden order", "of a waiting order, in a cross", "sum of a cross", "a trade was broken afterwards"
HALTED, FAR_TRADE = "in a stock that was halted", "of an order whose price is out of our range"
MOVED, HELD_HALT, HELD_CROSSED, SET_ASIDE = "our book did the same", "held back: the stock was halted", "held back: bids met asks", "set aside: the price is out of our range"
CROSSED = "it was first, but bids met asks, so our exchange did not have it yet"


class Wild:
    """A few stocks at a few prices, and no market behind them. Whatever the format allows
    may happen. For every message it writes down the box that it belongs in."""

    class Stock:
        def __init__(self, locate, name):
            self.locate, self.name = locate, name.ljust(8)
            self.state, self.stopped, self.held = b"H", False, True
            self.orders = []  # In the order in which they were shown.

    class Order:
        def __init__(self, ref, born, side, left, price):
            self.ref, self.born, self.side, self.left, self.price, self.sent = ref, born, side, left, price, False

        def far(self):
            return self.price >= rules.PRICES

    def __init__(self, seed, steps):
        self.dice, self.day = random.Random(seed), made.Day(seed)
        self.boxes, self.found, self.used = defaultdict(int), [], set()
        d = self.day
        d.now = made.clock(9)
        d.event(b"O")
        self.stocks = [self.Stock(i + 1, name) for i, name in enumerate((b"AAA", b"AAAA", b"B", b"CCC"))]
        for s in self.stocks:
            d.say("R", s.locate, "8sccIcc2scccccIc", s.name, b"Q", b"N", 100, b"N", b"C", b"Z ", b"P", b"N", b"N", b"1", b"N", 0, b"N")
        self.notices = 1 + len(self.stocks)
        for s in self.stocks:
            self.action(s, b"T")
        for _ in range(steps):
            if self.dice.random() < 0.5:  # Else at the same time as the one before.
                d.now += self.dice.choice([1, 1000, 10**9])
            self.step(self.dice.choice(self.stocks))
        d.now += 61 * made.NS  # So that whole minutes can hold everything before it.
        d.event(b"C")
        self.boxes["other notices"] = self.notices + 1

    def crossed(self, s):
        prices = [[o.price for o in s.orders if o.side == side] for side in "BS"]
        return all(prices) and max(prices[0]) >= min(prices[1])

    def settle(self, s):
        """After every message: may our exchange have the orders of this stock?"""
        if s.state != b"T" or s.stopped or self.crossed(s):
            s.held = True
        else:
            s.held = False
            for o in s.orders:
                o.sent = o.sent or not o.far()

    def action(self, s, state):
        s.state = state
        self.day.state(s, state)
        self.boxes["halts, and trading again"] += 1
        self.settle(s)

    def moved(self, s, o, new=False):
        if o.far():
            box = SET_ASIDE
        elif s.held if new else not o.sent:
            box = HELD_CROSSED if s.state == b"T" and not s.stopped else HELD_HALT
        else:
            box = PARTS + " " if o.price % 100 else MOVED  # The space: there are two boxes of that name.
        self.boxes[box] += 1

    def price(self, side):
        """Mostly bids stay below asks, or our exchange would hardly ever have an order."""
        dice = self.dice.random()
        if dice < 0.04:
            return self.dice.choice([49900, 50000, 50100, FAR if side == "S" or dice < 0.001 else 50050])
        return 50000 + self.dice.choice([50, 100, 100, 200]) * (1 if side == "S" else -1)

    def put(self, s, side, kind, *old):
        ref = self.dice.randrange(1, 10**6)
        while ref in self.used:
            ref += 1
        self.used.add(ref)
        o = self.Order(ref, self.day.count.total() + 1, side, self.dice.randrange(1, 9), self.price(side))
        if kind == "U":
            self.day.say("U", s.locate, "QQII", *old, ref, o.left, o.price)
        else:
            self.day.say(kind, s.locate, "QcI8sI" + "4s" * (kind == "F"), ref, side.encode(), o.left, s.name, o.price, *[b"AAAA"] * (kind == "F"))
        s.orders.append(o)
        s.held = s.held or self.crossed(s)
        self.moved(s, o, new=True)
        self.settle(s)

    def step(self, s):
        d, dice = self.day, self.dice.random()
        if dice < 0.01:
            return self.action(s, self.dice.choice([b"H", b"P", b"Q"]))
        if s.state != b"T" and dice < 0.1:
            return self.action(s, b"T")
        if dice > (0.9 if s.stopped else 0.995):
            market = self.dice.choice([b"Q", b"Q", b"X", b"B"])
            if market == b"Q":
                s.stopped = not s.stopped
            d.say("h", s.locate, "8scc", s.name, market, b"H" if market != b"Q" or s.stopped else b"T")
            self.boxes["halts, and trading again"] += 1
            return self.settle(s)
        if dice > 0.98:
            for box, *message in ((HIDDEN, "P", "QcI8sIQ", 0, b"B", 5, s.name, 50000, 1), (SUM, "Q", "Q8sIQc", 5, s.name, 50000, 1, b"H"), (BROKEN, "B", "Q", 1)):
                d.say(message[0], s.locate, *message[1:])
                self.boxes[box] += 1
            return None
        if not s.orders or dice < 0.45:
            return self.put(s, self.dice.choice("BS"), self.dice.choice("AAF"))
        # Mostly the one that is first. A sweep comes about when several are at one time.
        o = self.dice.choice(s.orders)
        if self.dice.random() < 0.8:
            o = self.line(s, o.side)[0]
        shares = self.dice.choice([o.left, self.dice.randrange(1, o.left + 1)])
        if dice < 0.75:
            return self.trade(s, o, shares)
        if dice < 0.83:
            d.say("D", s.locate, "Q", o.ref)
            self.moved(s, o)
            s.orders.remove(o)
        elif dice < 0.9:
            d.say("X", s.locate, "QI", o.ref, shares)
            self.moved(s, o)
            self.less(s, o, shares)
        else:
            s.orders.remove(o)
            return self.put(s, o.side, "U", o.ref)
        return self.settle(s)

    def line(self, s, side):
        return sorted((o for o in s.orders if o.side == side), key=lambda o: -o.price if side == "B" else o.price)  # Keeps the order among equals.

    def less(self, s, o, shares):
        o.left -= shares
        if not o.left:
            s.orders.remove(o)

    def trade(self, s, o, shares):
        at, printed = o.price, b"Y"
        if self.dice.random() < 0.7:
            self.day.say("E", s.locate, "QIQ", o.ref, shares, 1)
        else:
            at, printed = at + self.dice.choice([-150, 0, 150]), self.dice.choice([b"Y", b"Y", b"N"])
            self.day.say("C", s.locate, "QIQcI", o.ref, shares, 1, printed, at)
        line = self.line(s, o.side)
        before = line[: line.index(o)]
        if printed == b"N":
            box = IN_CROSS
        elif o.far():
            box = FAR_TRADE
        elif s.state != b"T" or s.stopped:
            box = HALTED
        elif before or not o.sent:
            box, first = DIFFERENT, line[0]
            lower = sum(b.ref < o.ref for b in before)
            if before and (at < first.price if o.side == "S" else at > first.price):
                why = "others were first, but this one's real price was better than it showed"
            elif not before:
                why = CROSSED
            elif first.price != o.price:
                why = "another order had a better price"
            else:
                why = "an older order waited at the same price" if lower else "an older one waited there, but this one has a lower number than all before it"
            self.found.append((self.day.count.total(), s.name.decode().strip(), o.ref, o.born, shares, why, len(before), lower, first.ref, first.born))
        else:
            box = OTHER if at != o.price else PARTS if o.price % 100 else SAME
        self.boxes[box] += 1
        self.less(s, o, shares)
        self.settle(s)


def make(path, seed, chance, stocks=60, orders=12000):
    Day.chance = chance
    day, every = made.make(seed, stocks, orders, rare=False)
    path.write_bytes(day.out)
    return day, every


def run(program, *words):
    done = subprocess.run([program, *map(str, words)], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    return done.returncode, done.stdout, done.stderr


def need(ok, what):
    if not ok:
        raise AssertionError(what)


def box(out, name):
    found = re.findall(r"^  " + re.escape(name) + r" +(\d+)", out, re.M)
    need(len(found) >= 1, f"no box {name!r} in\n{out}")
    return int(found[0])


def says(out, first, picked, judged):
    """The two sentences that people will quote. Neither may ever stand alone."""
    percent = lambda part, of: f"{part * 10_000 // of / 100:.2f}"
    for words, number, part in ((r"^Of (\d+) visible executions, ([\d.]+)% went to", judged, first), (r"^On those (\d+), our core .* in ([\d.]+)%$", first, picked)):
        found = re.findall(words, out, re.M)
        need(found == ([(str(number), percent(part, number))] if number else []), f"it says {found}, and it is {part} of {number}")


FOUND = re.compile(r"message (\d+), [\d:.]+, (\w+): [EC], order (\d+) \(from message (\d+)\) to \w+ (\d+) at [\d.]+ traded at [\d.]+\. (.*)\. (\d+) before it, (\d+) of them with a lower number\. First is order (\d+) \(from message (\d+)\)")


def wild(program, folder, seed, steps=4000):
    """A day like no market. Every message in its box, every difference with its reason, and the tape of a part."""
    day, path = Wild(seed, steps), folder / "wild.itch"
    path.write_bytes(day.day.out)
    code, out, err = run(program, "check", "--file", path, "--differences", folder / "found", "--compare-every", 1, "--show", 0)
    need(code == 0, f"wild {seed}: day check says {code}: {err}\n{out}")
    boxes = {}
    for name, number in re.findall(r"^  (\S.*?) +(\d+)  ", out, re.M):
        boxes[name + " " * (name in boxes)] = int(number)
    wrong = {name: (number, day.boxes[name]) for name, number in boxes.items() if number != day.boxes[name]}
    need(not wrong and set(day.boxes) <= set(boxes), f"wild {seed}: (program, model) {wrong}")
    found = [tuple(int(x) if x.isdigit() else x for x in FOUND.match(line).groups()) for line in open(folder / "found")]
    for theirs, mine in zip(found, day.found):
        need(theirs == mine, f"wild {seed}: {theirs}, and it is {mine}")
    need(len(found) == len(day.found), f"wild {seed}: {len(found)} differences, not {len(day.found)}")
    same = day.boxes[SAME] + day.boxes[PARTS] + day.boxes[OTHER]
    says(out, same + sum(f[5] == CROSSED for f in day.found), same, same + len(day.found))

    code, _, err = run(program, "cut", "--file", path, "--from", made_time(day.day.now // 2 + made.clock(9) // 2), "--minutes", 1, "--out", folder / "w.tape")
    need(code == 0, f"wild {seed}: {err}")
    need(not play(*read_tape(folder / "w.tape")[1:])[1], f"wild {seed}: the tape trades otherwise in Python")
    code, _, err = run(program, "cut", "--file", path, "--from", "08:00", "--minutes", 60 + (day.day.now - made.clock(9)) // (60 * made.NS), "--out", folder / "w.tape")
    need(code == 0, f"wild {seed}: {err}")
    exchange, other = play(*read_tape(folder / "w.tape")[1:])
    ours = {where: [o.open for o in line] for where, line in exchange.waiting.items() if line}
    theirs = defaultdict(list)
    for s in day.stocks:
        for o in s.orders:
            if o.sent:
                theirs[s.locate, "BS".index(o.side), o.price].append(o.left)
    need(not other and ours == theirs, f"wild {seed}: the tape of the whole day trades otherwise in Python, or leaves another book")
    return day


def made_time(t):
    return f"{t // (3600 * made.NS):02}:{t // (60 * made.NS) % 60:02}:{t // made.NS % 60:02}"


def check(program, folder, seed, chance):
    """One day through `day check`. Returns the day and how many executions were judged."""
    path = folder / f"{seed}.itch"
    day, every = make(path, seed, chance)
    code, out, err = run(program, "check", "--file", path, "--differences", folder / "found", "--compare-every", 1, "--show", 0, "--stocks", folder / "stocks")
    need(code == 0, f"seed {seed}: day check says {code}: {err}\n{out}")
    found = [int(re.match(r"message (\d+),", line)[1]) for line in open(folder / "found")]
    need(found == day.wrong, f"seed {seed}: planted {day.wrong}\nfound {found}")
    need(box(out, "DIFFERENT") == len(day.wrong), "the box and the list are not the same")
    need(box(out, "of an order whose price is out of our range") + box(out, "same orders, same shares") > 0, "nothing traded")
    total = int(re.search(r"^All boxes together +(\d+)$", out, re.M)[1])
    need(total == day.count.total(), f"{total} in the boxes, {day.count.total()} messages")
    names = ("same orders, same shares", "the same, at a price with parts of a cent", "the same, but Nasdaq's price was not the one shown", "DIFFERENT",
             "of a waiting order, in a cross", "of an order whose price is out of our range", "in a stock that was halted")
    need(sum(box(out, n) for n in names) == day.count["E"] + day.count["C"], "an execution is missing")
    need(box(out, "in a stock that was halted") == 0, "a halted stock traded")
    for name, kind in ((HIDDEN, "P"), (SUM, "Q"), (BROKEN, "B")):
        need(box(out, name) == day.count[kind], f"{name}: not all of {kind}")
    need(box(out, IN_CROSS) == day.printed_n, "executions in a cross")
    same = sum(box(out, n) for n in (SAME, PARTS, OTHER))
    says(out, same, same, same + len(day.wrong))
    rows = [line.split(",") for line in (folder / "stocks").read_text().split()][1:]
    need({r[0] for r in rows} == {s.name.decode().strip() for s in every} and sum(int(r[3]) for r in rows) == len(day.wrong), "the list of stocks")
    return path, day, every, out


def read_tape(path):
    data = path.read_bytes()
    head = HEAD.unpack_from(data)
    at = HEAD.size + head[1] * LINE.size
    need(len(data) == at + head[2] * TRADE.size, "the tape has another length than its head says")
    return head, list(LINE.iter_unpack(data[HEAD.size : at])), list(TRADE.iter_unpack(data[at:]))


def play(lines, trades):
    """The tape through the rules in Python. Returns the exchange, and the lines that traded otherwise than expected."""
    exchange, other = rules.Exchange(), []
    exchange.room = rules.ROOM  # On the branch with many stocks the room is each exchange's own.
    for number, (due, target, price, qty, want, wants, stock, trader, act, side) in enumerate(lines, 1):
        exchange.apply((due, number, target, 0, price, qty, trader, act, side, stock, 0))
        need(exchange.said[0][6] != rules.REJECTED, f"line {number} is refused")
        if [(e[0], e[2]) for e in exchange.said if e[6] == rules.TRADED and e[9]] != trades[want : want + wants]:
            other.append(number)
    return exchange, other


def parts(program, folder, path, lines, trades, whole):
    """The same day as several tapes, one after another. Each begins with the book that the one before it left, and all together trade as the whole one."""
    waits = lambda exchange: {where: [(o.trader, o.open) for o in line] for where, line in exchange.waiting.items() if line}  # noqa: E731
    did = lambda lines, trades: [(*l[0:1], l[2], l[3], *l[6:10], *(q for _, q in trades[l[4] : l[4] + l[5]])) for l in lines if l[8] == rules.IOC]  # noqa: E731
    said_so = ["cut", "--file", path, "--from", "10:00", "--to", "end", "--most", len(lines) // 5, "--split", "09:00,11:00,12:30", "--made-up", "yes"]
    code, said, err = run(program, *said_so, "--out", folder / "p.tape")
    need(code == 0, err)
    found = sorted(folder.glob("p.tape.*"), key=lambda p: int(p.suffix[1:]))
    need(len(found) > 5 and said.count("orders wait at the start") == len(found), f"only {len(found)} tapes")
    for number in (1, 3, len(found)):  # One of them alone is the same one, and no other is written.
        code, _, err = run(program, *said_so, "--only", number, "--out", folder / "one.tape")
        one = folder / f"one.tape.{number}"
        need(code == 0 and list(folder.glob("one.tape*")) == [one] and one.read_bytes() == (folder / f"p.tape.{number}").read_bytes(), f"--only {number}: {code} {err}")
        one.unlink()
    code, _, err = run(program, *said_so, "--only", len(found) + 1, "--out", folder / "one.tape")
    need(code == 1 and "there are only" in err and not list(folder.glob("one.tape*")), f"a tape that is not there: {code} {err}")
    timed, traded, left, starts = 0, [], None, []
    for tape in found:
        head, part_lines, part_trades = read_tape(tape)
        standing = head[3]
        need(standing == sum(not l[0] for l in part_lines), "the head is wrong")
        need(left is None or waits(play(part_lines[:standing], [])[0]) == left, f"{tape.name} begins with another book than the one before it left")
        exchange, other = play(part_lines, part_trades)
        need(not other, f"{tape.name} trades otherwise in Python")
        left, timed = waits(exchange), timed + len(part_lines) - standing
        traded += did(part_lines, part_trades)
        starts.append(head[4] // 60_000_000_000)
        tape.unlink()
    for more in range(1, 40):  # Wherever a tape ends, no order that takes several is cut in two.
        run(program, "cut", "--file", path, "--from", "10:00", "--to", "end", "--most", len(lines) // 5 + more, "--out", folder / "p.tape")
        heads = []
        for tape in folder.glob("p.tape.*"):
            heads.append(read_tape(tape)[0])
            tape.unlink()
        need(len(heads) > 3 and sum(head[1] - head[3] for head in heads) == timed, "an order was cut in two")
    code, _, err = run(program, "cut", "--file", path, "--from", "10:00", "--to", "end", "--most", 3, "--out", folder / "p.tape")
    need(code == 1 and "more orders wait" in err, f"a part has no room for what waits: {code} {err}")
    for tape in folder.glob("p.tape*"):
        tape.unlink()
    need(left == waits(whole) and traded == did(lines, trades) and timed == sum(bool(l[0]) for l in lines), "the tapes together are not the day")
    need({11 * 60, 12 * 60 + 30} <= set(starts), f"no tape begins at a time that was asked for, but at the minutes {starts}")


def tapes(program, folder, path, day, every):
    out = folder / "x.tape"
    code, said, err = run(program, "cut", "--file", path, "--from", "10:00", "--minutes", 605, "--out", out, "--made-up", "yes")
    need(code == 0, err)
    head, lines, trades = read_tape(out)
    exchange, other = play(lines, trades)
    need(head[6:8] == (0, 10_000) and head[3] == sum(not l[0] for l in lines), "the head is wrong")
    need(not other and trades, f"lines {other[:9]} trade otherwise in Python")
    need(bool(day.wrong) == bool(box(said, "DIFFERENT")), "the wrong executions are gone")
    need({l[7] for l in lines} == {1, 2} and all((l[7] == 2) == (l[8] == rules.IOC) for l in lines), "one trader waits and the other takes")
    # What is left at the end of the day is what the day itself has left, in its order.
    theirs = {(s.locate, "BS".index(o.side), o.price): [] for s in every for o in s.orders.values() if o.price < rules.PRICES}
    for s in every:
        for o in s.orders.values():
            if o.price < rules.PRICES:
                theirs[s.locate, "BS".index(o.side), o.price].append(o.left)
    ours = {where: [o.open for o in line] for where, line in exchange.waiting.items() if line}
    need(ours == theirs, "the book at the end is not the day's")

    parts(program, folder, path, lines, trades, exchange)

    # Two parts and a list. Every stock is in one part, and nothing gets lost.
    stocks, sum_of_lines = [], 0
    for part in ("1/2", "2/2"):
        code, _, err = run(program, "cut", "--file", path, "--from", "10:00", "--minutes", 605, "--out", out, "--part", part, "--traders", 240)
        need(code == 0, err)
        part_head, part_lines, part_trades = read_tape(out)
        need(not play(part_lines, part_trades)[1] and part_head[6] == 1, "a part does not trade as it expects")
        stocks.append({l[6] for l in part_lines})
        sum_of_lines += len(part_lines)
    need(not stocks[0] & stocks[1] and stocks[0] | stocks[1] == {l[6] for l in lines} and sum_of_lines == len(lines), "the parts do not make the whole")
    two = [s for s in every if s.locate in stocks[0]][:2]
    names = ",".join(s.name.decode().strip() for s in two)
    code, _, err = run(program, "cut", "--file", path, "--from", "10:00", "--minutes", 605, "--out", out, "--stocks", names)
    need(code == 0 and {l[6] for l in read_tape(out)[1]} == {s.locate for s in two}, f"the list of stocks: {err}")

    # Whatever can not be done leaves no tape behind.
    out.unlink()
    for words in (["--stocks", "NOSUCHSTOCK"], ["--from", "9.30"], ["--part", "3/2"], ["--minutes", 0], ["--traders", 1], ["--most", -1], ["--split", "12:00,11:00"], ["--split", "noon"], ["--only", 1], ["--from", "20:00", "--minutes", 60]):
        code, _, err = run(program, "cut", "--file", path, "--out", out, *words)
        need(code == 1 and err and not list(folder.glob("x.tape*")), f"{words}: {code} {err}")


def broken_files(program, folder, path):
    whole = path.read_bytes()
    for name, data, text in (("cut in a message", whole[:-5], "ends in the middle"), ("cut between two", whole[: -(2 + 12)], "without its last event"), ("packed", b"\x1f\x8b" + whole, "still packed")):
        bad = folder / "bad"
        bad.write_bytes(data)
        code, _, err = run(program, "check", "--file", bad)
        need(code == 1 and text in err, f"{name}: {code} {err}")
    code, _, err = run(program, "check", "--file", path, "--compare-every", -1)
    need(code == 1 and err, "a negative time between comparisons")
    for option in ("--differences", "--stocks"):  # As if the disk were full. Then half a list must not look like all of it.
        done = subprocess.run([program, "check", "--file", path, option, folder / "half"], capture_output=True, text=True,
                              restore_signals=False, preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_FSIZE, (500, 500)))
        need(done.returncode == 1 and done.stderr, f"{option}: half a list, and it says {done.returncode}")


def small_cuts(program, folder):
    """To the nanosecond: what is in a cut, and that a cut with nothing in it is none."""
    d, out = made.Day(1), folder / "small.tape"
    stock = Wild.Stock(1, b"AAA")
    d.now = made.clock(9)
    d.say("R", 1, "8sccIcc2scccccIc", stock.name, b"Q", b"N", 100, b"N", b"C", b"Z ", b"P", b"N", b"N", b"1", b"N", 0, b"N")
    d.state(stock, b"T")
    add = lambda ref: d.say("A", 1, "QcI8sI", ref, b"S", 100, stock.name, 50000)
    for ref, d.now in enumerate((made.clock(10) - 1, made.clock(10), made.clock(10, 1) - 1, made.clock(10, 1)), 1):
        add(ref)
    d.now = made.clock(12)
    d.event(b"C")
    path = folder / "small.itch"
    path.write_bytes(d.out)
    cut = lambda *words: run(program, "cut", "--file", path, "--minutes", 1, "--out", out, *words)
    need(cut("--from", "10:00")[0] == 0, "a small cut")
    head, lines, _ = read_tape(out)
    need([l[0] for l in lines] == [0, made.clock(10), made.clock(10, 1) - 1] and head[3] == 1, f"the cut has {lines}")
    whole = out.read_bytes()
    need(cut("--from", "10:00", "--to", "10:01")[0] == 0 and out.read_bytes() == whole, "a cut that names its end")
    out.unlink()
    code, _, err = cut("--from", "10:00", "--to", "10:00")
    need(code == 1 and "later than" in err and not list(folder.glob("small.tape*")), f"it ends before it begins: {err}")
    for words in (["--from", "09:10"], ["--from", "10:00", "--part", "1/2"]):
        code, _, err = cut(*words)
        need(code == 1 and "no orders" in err and not list(folder.glob("small.tape*")), f"an empty tape: {words} {err}")
    code, _, err = run(program, "check", "--file", path)
    need(code == 1 and "no execution to judge" in err, f"a day without trades is no success: {err}")
    d.event(b"C")
    path.write_bytes(d.out)
    code, _, err = run(program, "check", "--file", path)
    need(code == 1 and "after the day's last event" in err, f"messages after the end: {err}")


def broken_core(folder, source, path, day):
    """The same program with a core that takes the newest order first. It has to say so itself."""
    program = build(folder / "broken", BUGS[0], source)
    code, out, err = run(program, "check", "--file", path, "--show", 0, "--compare-every", 0)
    need(code == 1 and err, "a wrong core is not told")
    judged = sum(box(out, n) for n in (SAME, PARTS, OTHER, DIFFERENT))
    ours = int(re.search(r"^    NASDAQ KEPT THE RULE AND OUR CORE DID NOT +(\d+)$", out, re.M)[1])
    first = judged - len(day.wrong)
    need(ours > 0 and box(out, DIFFERENT) == len(day.wrong) + ours, "the core's faults are not among the differences")
    says(out, first, first - ours, judged)
    code, _, err = run(program, "cut", "--file", path, "--from", "10:00", "--minutes", 60, "--out", folder / "b.tape")
    need(code == 1 and err and not list(folder.glob("b.tape*")), "a wrong core writes a tape")


def everything(program, source=HERE.parent / "src"):
    met = sweeps = wrong = 0
    with tempfile.TemporaryDirectory() as name:
        folder = Path(name)
        for seed in range(1, 9):
            path, day, every, out = check(program, folder, seed, chance=0.0 if seed % 4 == 0 else 0.02)
            met, sweeps, wrong = met + day.met, sweeps + day.sweeps, wrong + len(day.wrong)
            if seed == 1:
                first = day
            if seed in (3, 4):
                tapes(program, folder, path, day, every)
        broken_files(program, folder, folder / "1.itch")
        small_cuts(program, folder)
        broken_core(folder, source, folder / "1.itch", first)
        days = [wild(program, folder, seed) for seed in range(1, 1 + WILD)]
    need(met and sweeps and wrong, "a day without the hard cases proves nothing")
    print(f"ok   8 days: {wrong} wrong executions planted, those found and no others. {sweeps} orders took many, {met} times bids met asks in a halt")
    print("ok   tapes: the same trades by the rules in Python, the same book at the end, whole, in parts and one after another")
    seen = defaultdict(int)
    for day in days:
        for name, number in [*day.boxes.items(), *((f[5], 1) for f in day.found)]:
            seen[name] += number
    need(all(seen[name] for name in (SAME, PARTS, OTHER, DIFFERENT, HIDDEN, IN_CROSS, HALTED, FAR_TRADE, HELD_HALT, HELD_CROSSED, SET_ASIDE, CROSSED)), f"some box was never used: {dict(seen)}")
    print(f"ok   {len(days)} days like no market: {sum(d.day.count.total() for d in days)} messages, each in the box where a simple book in Python puts it. {seen[DIFFERENT]} executions out of line, each with its reason")


BUGS = [
    ("the newest order trades first", "match.hpp", "const u32 i = q.first;\n        Waiting& maker", "const u32 i = q.last;\n        Waiting& maker"),
    ("the core gives a smaller order a new place", "match.hpp", "bool stays = c.price == in.price && open <= in.open;", "bool stays = false;"),
    ("a replaced order keeps its place", "day/translate.hpp", "if (o.price == old.price && o.open <= old.open) return", "if (false) return"),
    ("what traded already is forgotten", "day/translate.hpp", "o.price, o.filled + o.open - less))[0];", "o.price, o.open - less))[0];"),
    ("orders are not held back in a halt", "day/translate.hpp", "if (!s.may_trade()) return void(s.held = true);", "if (!s.may_trade()) return void(s.held = false);"),
    ("an order out of line keeps its shares", "day/translate.hpp", "not_done += !shrink(i, shares);", ""),
    ("an order out of line is left out", "day/translate.hpp", "      differ(d);\n    } else {", "    } else {"),
    ("an older order at the same price is no reason", "day/translate.hpp", "o.price == best ? Older : BetterPrice :", "o.price == best ? None : BetterPrice :"),
    ("the limit is that of the best price", "day/translate.hpp", "TapeLine l{taking_due_, 0, last.price,", "TapeLine l{taking_due_, 0, taking_.front().about.price,"),
    ("an order of another stock is taken", "day/translate.hpp", "if (!i || book_[i].stock != h.locate) broken", "if (!i) broken"),
    ("the name of the stock is not looked at", "day/translate.hpp", "if (m.stock.text() != stock_[n].name) broken", "if (false) broken"),
    ("an unknown stock is passed over", "day/translate.hpp", "if (!n || stock_[n].name.empty()) broken", "if (false) broken"),
    ("one order takes from two stocks", "day/translate.hpp", "last.stock != d.stock || last.side", "last.side"),
    ("one order buys and sells", "day/translate.hpp", "|| last.side != d.side ||", "||"),
    ("one order trades twice with the same one", "day/translate.hpp", "last.order == d.order || last.stock", "last.stock"),
    ("two times are one order", "day/translate.hpp", "last.t != t_ || ", ""),
    ("the books are never different", "day/translate.hpp", "if (ours != theirs) return", "if (false) return"),
    ("an order that our core lacks is passed over", "day/translate.hpp", "o.line || (!stock_[s].held && in_range(price))", "o.line"),
    ("the core's order is not looked at", "day/translate.hpp", "e.order == want_[right].line && ", ""),
    ("the core's shares are not looked at", "day/translate.hpp", " && e.qty == want_[right].qty) right++", ") right++"),
    ("a refused order is no fault", "day/translate.hpp", "put(!ok ? MovedWrong : parts", "put(parts"),
    ("first in line, but held back, is called out of line", "day/translate.hpp", "o.line ? None : stock_[o.stock].held ? Crossed : Ours;", "o.line ? None : stock_[o.stock].held ? BetterPrice : Ours;"),
    ("the core's fault makes Nasdaq right", "day/translate.hpp", "not_done += !shrink(i, shares);", "if (!shrink(i, shares)) d.cause = Ours;"),
    ("a halt of this market is passed over", "day/translate.hpp", "stopped = m.action == 'H';", "stopped = false;"),
    ("the wait does not end with a trade", "day/translate.hpp", "if (stock_[d.stock].held) flush(), settle(d.stock);", ""),
    ("the wait does not end with a replacement", "day/translate.hpp", "if (stock_[old.stock].held) settle(old.stock);", ""),
    ("broken trades are called hidden ones", "day/translate.hpp", "counted(m, Broken);", "counted(m, Hidden);"),
    ("a trade in a cross is judged", "day/translate.hpp", "if (m.printable == 'Y') return executed", "if (true) return executed"),
    ("a tape goes back in time", "day/translate.hpp", "due_ = std::max(due_, t_);", "due_ = t_;"),
    ("a cut starts one message late", "day/day.cpp", "if (!playing && t >= from) begin();", "if (!playing && t > from) begin();"),
    ("the next part starts without what waited in a halt", "day/translate.hpp", "if (book_[i].line && !post(i))", "if (book_[i].line && !stock_[s].held && !post(i))"),
    ("a part begins in the middle of a time", "day/day.cpp", "if (playing && t > day->time() && (", "if (playing && ("),
    ("a cut with nothing in it is written", "day/day.cpp", "if (!day->lines()) throw", "if (false) throw"),
    ("the first sentence is always 100%", "day/day.cpp", "percent(first, judged)", "percent(judged, judged)"),
    ("the second sentence is always 100%", "day/day.cpp", "percent(same, first));", "100.0);"),
    ("a fault of our core is a success", "day/day.cpp", "  if (wrong.empty()) return 0;\n", "  if (wrong.empty() || day->count(Ours)) return 0;\n"),
    ("a check of nothing is a success", "day/day.cpp", "wrong = \"there was no execution to judge\";", "wrong = \"\";"),
]


def build(folder, bug, original=HERE.parent / "src"):
    _, file, old, new = bug
    source = folder / "src"
    shutil.copytree(original, source)
    text = (source / file).read_text()
    need(text.count(old) == 1, f"the text for \"{bug[0]}\" is there {text.count(old)} times")
    (source / file).write_text(text.replace(old, new))
    program = folder / "day"
    compile(source, source / "day/day.cpp", program)
    return program


def compile(source, file, program):
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-pthread", "-I", str(source), str(file), "-o", str(program)], check=True)


def bugs():
    missed = []
    for bug in BUGS:
        name = bug[0]
        with tempfile.TemporaryDirectory() as folder:
            program, by_hand = build(Path(folder), bug), Path(folder) / "day_rules"
            compile(Path(folder) / "src", HERE / "day_rules.cpp", by_hand)
            try:
                code, _, err = run(by_hand)
                need(code == 0, "day_rules: " + err.split("/")[-1].strip())
                everything(program, Path(folder) / "src")
                missed.append(name)
                print(f"MISSED  {name}")
            except AssertionError as e:
                print(f"noticed {name}: {str(e).splitlines()[0][:110]}")
    return missed


if __name__ == "__main__":
    if sys.argv[1:] == ["bugs"]:
        sys.exit(1 if bugs() else 0)
    everything(HERE.parent / os.environ.get("OUT", "build") / "day")
