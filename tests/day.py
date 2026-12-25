#!/usr/bin/env python3
"""Plays made-up Nasdaq days to build/day, with wrong executions hidden in them.

    python3 tests/day.py          the days, and the tapes
    python3 tests/day.py bugs     breaks the core and the translator, and looks if the days notice

A wrong execution takes an order that is not first in line. "day check" has to find
every one of them and nothing else. The tapes are played once more by the matching
rules in Python (reference_match.py), which share no code with either program.
"""
import os
import random
import re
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
Honest = made.Day


class Day(Honest):
    """The ordinary made-up day, and what it leaves out: wrong executions, one order that
    takes many, bids that meet asks in a halt, parts of a cent, and prices of 200,000 dollars."""

    chance = 0.0  # Of a wrong execution.

    def __init__(self, seed):
        super().__init__(seed)
        self.dice = random.Random(seed + 1000)
        self.wrong = []  # Numbers of messages.
        self.sweeps = self.met = 0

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
    for number, (due, target, price, qty, want, wants, stock, trader, act, side) in enumerate(lines, 1):
        exchange.apply((due, number, target, 0, price, qty, trader, act, side, stock, 0))
        need(exchange.said[0][6] != rules.REJECTED, f"line {number} is refused")
        if [(e[0], e[2]) for e in exchange.said if e[6] == rules.TRADED and e[9]] != trades[want : want + wants]:
            other.append(number)
    return exchange, other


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
    for words in (["--stocks", "NOSUCHSTOCK"], ["--from", "9.30"], ["--part", "3/2"], ["--minutes", 0], ["--traders", 1], ["--from", "20:00", "--minutes", 60]):
        code, _, err = run(program, "cut", "--file", path, "--out", out, *words)
        need(code == 1 and err and not list(folder.glob("x.tape*")), f"{words}: {code} {err}")


def broken_files(program, folder, path):
    whole = path.read_bytes()
    for name, data, says in (("cut in a message", whole[:-5], "ends in the middle"), ("cut between two", whole[: -(2 + 12)], "without its last event"), ("packed", b"\x1f\x8b" + whole, "still packed")):
        bad = folder / "bad"
        bad.write_bytes(data)
        code, _, err = run(program, "check", "--file", bad)
        need(code == 1 and says in err, f"{name}: {code} {err}")


def everything(program):
    met = sweeps = wrong = 0
    with tempfile.TemporaryDirectory() as name:
        folder = Path(name)
        for seed in range(1, 9):
            path, day, every, out = check(program, folder, seed, chance=0.0 if seed % 4 == 0 else 0.02)
            met, sweeps, wrong = met + day.met, sweeps + day.sweeps, wrong + len(day.wrong)
            if seed in (3, 4):
                tapes(program, folder, path, day, every)
        broken_files(program, folder, path)
    need(met and sweeps and wrong, "a day without the hard cases proves nothing")
    print(f"ok   8 days: {wrong} wrong executions planted, those found and no others. {sweeps} orders took many, {met} times bids met asks in a halt")
    print("ok   tapes: the same trades by the rules in Python, the same book at the end, whole and in parts")


BUGS = [
    ("the newest order trades first", "match.hpp", "const u32 i = q.first;\n        Waiting& maker", "const u32 i = q.last;\n        Waiting& maker"),
    ("the core gives a smaller order a new place", "match.hpp", "bool stays = c.price == in.price && open <= in.open;", "bool stays = false;"),
    ("a replaced order keeps its place", "day/translate.hpp", "if (o.price == old.price && o.open <= old.open) return", "if (false) return"),
    ("what traded already is forgotten", "day/translate.hpp", "o.price, o.filled + o.open - less))[0];", "o.price, o.open - less))[0];"),
    ("orders are not held back in a halt", "day/translate.hpp", "if (!s.may_trade()) return void(s.held = true);", "if (!s.may_trade()) return void(s.held = false);"),
    ("an order out of line keeps its shares", "day/translate.hpp", "if (!shrink(i, shares)) d.cause = Ours;", ""),
    ("an order out of line is left out", "day/translate.hpp", "      differ(d);\n    } else {", "    } else {"),
    ("an older order at the same price is no reason", "day/translate.hpp", "o.price == best ? Older : BetterPrice;", "o.price == best ? None : BetterPrice;"),
    ("the limit is that of the best price", "day/translate.hpp", "TapeLine l{taking_due_, 0, last.price,", "TapeLine l{taking_due_, 0, taking_.front().about.price,"),
]


def bugs():
    missed = []
    for name, file, old, new in BUGS:
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "src"
            shutil.copytree(HERE.parent / "src", source)
            text = (source / file).read_text()
            need(text.count(old) == 1, f"the text for \"{name}\" is there {text.count(old)} times")
            (source / file).write_text(text.replace(old, new))
            program = Path(folder) / "day"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-pthread", str(source / "day/day.cpp"), "-o", str(program)], check=True)
            try:
                everything(program)
                missed.append(name)
                print(f"MISSED  {name}")
            except AssertionError as e:
                print(f"noticed {name}: {str(e).splitlines()[0][:110]}")
    return missed


if __name__ == "__main__":
    if sys.argv[1:] == ["bugs"]:
        sys.exit(1 if bugs() else 0)
    everything(HERE.parent / os.environ.get("OUT", "build") / "day")
