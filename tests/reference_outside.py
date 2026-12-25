"""The rules for commands from nasdaq_gate, once more in Python. See reference_match.py, whose book this uses.

    python3 tests/reference_outside.py [COMMANDS] [SEEDS] [PROGRAM]

It reads commands and what the core said about each, and must say the same. One day for each seed.
"""

import struct
import subprocess
import sys
from collections import Counter, defaultdict

from reference_match import (
    ACCEPTED, ASKED, BAD_COMMAND, BAD_PRICE, BAD_QTY, CANCELED, COMMAND, EVENT, FULL, IOC, LIMIT, MARKET, MAX_QTY, NONE, OWN, NO_MORE,
    POST_ONLY, PRICES, REJECTED, REPLACE, REPLACED, STOCKS, TRADED, UNKNOWN_STOCK, WOULD_TRADE, Exchange, Order,
)  # fmt: skip

GATE, DAY, LIST, ACCOUNT, OPEN_DAY, END_DAY, ENTER, REFUSE, SWAP, REDUCE, MODIFY, MASS_CANCEL, BLOCK, UNBLOCK, QUERY = range(8, 23)
MODIFIED, DONE = 8, 9
BAD_SWAP, DAY_OVER, BLOCKED, NOT_TAKEN = range(19, 23)
ROOM = 120
WISH = struct.Struct("<BBBBHH")  # more kind sale bad group code
KEEP = 3


class Outside(Exchange):
    def __init__(self):
        super().__init__(ROOM)
        self.accounts, self.blocked, self.last, self.day = set(), set(), defaultdict(int), "before"

    def add(self, o):
        super().add(o)
        o.group, o.sale = getattr(o, "group", 0), getattr(o, "sale", 0)

    def apply(self, command):
        _, id, target, program, price, qty, trader, act, side, stock, _ = command
        if not GATE <= act <= QUERY:
            super().apply(command)
            if trader in self.accounts:  # Refused, whatever it is.
                raise AssertionError("the caller has to look first")
            return
        self.said = []
        _, kind, sale, bad, group, code = WISH.unpack(struct.pack("<q", program))
        channel, number = divmod(id, 2**32)

        def refuse(why, code=0):
            self.said.append((id, id, code, price, 0, trader, REJECTED, why, side % 2, 0, stock))

        def done(what=0):
            self.said.append((0, id, what, 0, 0, trader, DONE, NONE, 0, 0, stock))

        if act == DAY and self.day == "before":
            self.day = "day"
        if act == END_DAY and self.day == "day":
            self.day = "over"
            for o in self.in_order(lambda o: o.trader in self.accounts):
                self.end(o, 0, DAY_OVER)
        if act in (DAY, END_DAY) or not 1 <= trader < 256:
            return
        if act == ACCOUNT and not any(t == trader for t, _ in self.orders):
            self.accounts.add(trader)
        if act in (GATE, LIST, ACCOUNT, OPEN_DAY) or trader not in self.accounts or channel > 255 or target >= 2**40:
            return
        new = number > self.last[trader, channel]
        o = self.orders.get((trader, target))
        if act == QUERY:
            return done(self.last[trader, channel])
        if act in (REDUCE, MODIFY):
            return o and self.reduce(o, act, qty, side, sale)
        if not new:
            return
        if act == SWAP:
            return o and channel == target >> 32 and self.swap(o, id, price, qty, side, kind, sale, bad, refuse)
        self.last[trader, channel] = number
        if act == REFUSE:
            refuse(NOT_TAKEN, code)
        elif act == MASS_CANCEL:
            done()
            hit = lambda o: o.trader == trader and (not stock or o.stock == stock) and (not bad or o.group == group) and (not sale or sale >> (o.side + o.sale) & 1)  # noqa: E731
            for o in self.in_order(hit):
                self.end(o, 0, ASKED)
        elif act == BLOCK:
            self.blocked.add(trader), done()
        elif act == UNBLOCK:
            self.blocked.discard(trader), done()
        elif act == ENTER:
            if self.day != "day":
                return refuse(DAY_OVER)
            if trader in self.blocked:
                return refuse(BLOCKED)
            if not 1 <= stock < STOCKS:
                return refuse(UNKNOWN_STOCK)
            if kind > POST_ONLY or side > 1 or sale > 2 or sale and not side:
                return refuse(BAD_COMMAND)
            if wrong := self.wrong(kind, price, qty):
                return refuse(wrong)
            if kind in (LIMIT, POST_ONLY) and len(self.orders) == self.room:
                return refuse(FULL)
            o = Order(trader, id, stock, side, 0 if kind == MARKET else price, qty, kind == POST_ONLY)
            o.group, o.sale = group, sale
            self.say(ACCEPTED, NONE, o, id, qty)
            self.enter(o, kind)

    @staticmethod
    def wrong(kind, price, qty):
        return BAD_PRICE if kind != MARKET and not 1 <= price < PRICES else BAD_QTY if not 1 <= qty <= MAX_QTY else NONE

    def enter(self, o, kind):
        limit = None if kind == MARKET else o.price
        if kind == POST_ONLY and self.facing(o.stock, o.side, limit) is not None:
            left, o.open = o.open, 0
            return self.say(CANCELED, WOULD_TRADE, o, 0, left)
        self.run(o, limit, kind in (LIMIT, POST_ONLY))

    def swap(self, o, id, price, qty, side, kind, sale, bad, refuse):
        if o.trader in self.blocked:
            self.last[o.trader, id >> 32] = id % 2**32
            return refuse(BLOCKED)
        # Buying stays buying, and every kind of selling can become every other.
        fits = sale == KEEP or (side == 1 and sale < 3 if o.side else side == 0 and sale == 0)
        if bad or not fits or kind > POST_ONLY or self.wrong(kind, price, qty):
            return self.end(o, 0, BAD_SWAP)
        self.last[o.trader, id >> 32] = id % 2**32
        self.remove(o)
        self.level(o.stock, o.side, o.price)
        o.price, o.open, o.post = 0 if kind == MARKET else price, max(qty - o.filled, 0), kind == POST_ONLY
        if sale != KEEP:
            o.sale = sale
        self.say(REPLACED, NONE, o, id, qty)
        o.id = id
        if o.open:
            self.enter(o, kind)

    def reduce(self, o, act, qty, side, sale):
        left = max(qty - o.filled, 0)
        if act == REDUCE:
            if left >= o.open:
                return None
            if not left:
                return self.end(o, 0, ASKED)
        elif left > o.open or sale > 2 or side != o.side or sale and not side:
            return None
        less, o.open = o.open - left, left
        self.say(CANCELED if act == REDUCE else MODIFIED, ASKED if act == REDUCE else NONE, o, 0, less)
        if act == MODIFY:
            o.sale = sale
        if not left:
            self.remove(o)
        if less:
            self.level(o.stock, o.side, o.price)

    def in_order(self, test):
        """By stock, then buyers before sellers, then from low prices to high ones, then the older one."""
        found = []
        for stock, side in sorted({(o.stock, o.side) for o in self.orders.values()}):
            for price in sorted(self.prices[stock, side]):
                found += [o for o in self.waiting[stock, side, price] if test(o)]
        return found


def day(program, commands, seed, kinds):
    core = subprocess.Popen([program, "trace", str(commands), str(seed)], stdout=subprocess.PIPE)
    mine, checked = Outside(), 0
    while head := core.stdout.read(COMMAND.size + 4):
        command = COMMAND.unpack_from(head)
        count = int.from_bytes(head[COMMAND.size :], "little")
        said = list(EVENT.iter_unpack(core.stdout.read(count * EVENT.size)))
        _, id, target, _, price, qty, trader, act, side, stock, _ = command
        if act <= REPLACE and trader in mine.accounts:  # An account has no other door.
            mine.said = [(target, id, qty, price, 0, trader, REJECTED, BAD_COMMAND, side % 2, 0, stock)]
        else:
            mine.apply(command)
        checked += 1
        if said != mine.said:
            print(f"FAIL seed {seed}, command {checked}: {command}, {WISH.unpack(struct.pack('<q', command[3]))}\n  the core: {said}\n  expected: {mine.said}")
            core.kill()
            return False
        kinds.update((e[6], e[7], act >= GATE) for e in said)
    if core.wait() or checked != commands:
        print(f"FAIL only {checked} of {commands} commands came")
        return False
    return True


def main():
    commands = int(sys.argv[1]) if len(sys.argv) > 1 else 5000
    seeds = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    program = sys.argv[3] if len(sys.argv) > 3 else "build/outside"
    kinds = Counter()
    if not all(day(program, commands, seed, kinds) for seed in range(1, seeds + 1)):
        return 1
    # A check that never sees something says nothing about it. Too many trades: outside.cpp.
    wanted = {(REJECTED, w) for w in (NOT_TAKEN, DAY_OVER, BLOCKED, UNKNOWN_STOCK, BAD_COMMAND, BAD_PRICE, BAD_QTY, FULL)}
    wanted |= {(CANCELED, w) for w in (ASKED, NO_MORE, OWN, WOULD_TRADE, DAY_OVER, BAD_SWAP)}
    wanted |= {(w, NONE) for w in (ACCEPTED, TRADED, REPLACED, MODIFIED, DONE)}
    if missing := {(what, why, True) for what, why in wanted} - set(kinds):
        print(f"FAIL never happened: {sorted(missing)}")
        return 1
    print(f"ok   {seeds} days of {commands} commands, {kinds.total()} events: the same in Python")
    return 0


if __name__ == "__main__":
    sys.exit(main())
