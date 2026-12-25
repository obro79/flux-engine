"""The slow, simple version of the matching core, in another language.

It shares no code with src/match.hpp or with the simple book in match.cpp, and
writes the rules and the layout of the bytes down once more. It reads commands
and what the core said about each, and must say the same.
(reference.py does this for the market data engine.) Standard library only.

    python3 tests/reference_match.py [COMMANDS] [SEED] [PROGRAM]
"""

import struct
import subprocess
import sys
from collections import Counter, defaultdict

COMMAND = struct.Struct("<qQQqIIHBBHH")  # t id target program price qty trader act side stock magic
EVENT = struct.Struct("<QQQIIHBBBBH")  # order request qty price open trader what why side maker stock
LIMIT, MARKET, IOC, POST_ONLY, CANCEL, REPLACE = range(6)
ACCEPTED, TRADED, CANCELED, REPLACED, REJECTED, LEVEL = range(6)
NONE, ASKED, NO_MORE, OWN, FILLED, BAD_PRICE, BAD_QTY, BAD_COMMAND, UNKNOWN_ORDER, WOULD_TRADE, FULL = range(11)
TOO_MANY_TRADES, UNKNOWN_STOCK, OTHER_STOCK = 15, 17, 18
STOCKS, PRICES, MAX_QTY, MAX_TRADES = 2**14, 2**30, 10**9, 1000
ROOM = 400  # Orders waiting at once, as `match trace` has it.


class Order:
    def __init__(self, trader, id, stock, side, price, qty, post):
        self.trader, self.id, self.stock, self.side = trader, id, stock, side
        self.price, self.open, self.filled, self.post = price, qty, 0, post


class Exchange:
    def __init__(self, room=ROOM):
        self.room = room
        self.orders = {}  # (trader, id) -> order
        self.waiting = defaultdict(list)  # (stock, side, price) -> orders, oldest first
        self.prices = defaultdict(set)  # (stock, side) -> prices with orders
        self.said = []

    def say(self, what, why, o, request, qty, price=None, maker=0):
        self.said.append((o.id, request, qty, o.price if price is None else price, o.open, o.trader, what, why, o.side, maker, o.stock))

    def level(self, stock, side, price):
        line = self.waiting.get((stock, side, price), [])
        self.said.append((0, 0, sum(o.open for o in line), price, len(line), 0, LEVEL, NONE, side, 0, stock))

    def add(self, o):
        self.orders[o.trader, o.id] = o
        self.waiting[o.stock, o.side, o.price].append(o)
        self.prices[o.stock, o.side].add(o.price)

    def remove(self, o):
        where = o.stock, o.side, o.price
        del self.orders[o.trader, o.id]
        self.waiting[where].remove(o)
        if not self.waiting[where]:
            del self.waiting[where]
            self.prices[o.stock, o.side].discard(o.price)

    def facing(self, stock, side, limit):
        """The best price on the other side, if this limit allows it. No limit is None."""
        there = self.prices[stock, 1 - side]
        if not there:
            return None
        best = max(there) if side else min(there)
        return best if limit is None or (best >= limit if side else best <= limit) else None

    def run(self, o, limit, rests):
        why, trades = NONE if rests else NO_MORE, 0
        while o.open and (price := self.facing(o.stock, o.side, limit)) is not None:
            line, stopped, before = self.waiting[o.stock, 1 - o.side, price], False, trades
            while o.open and line:
                maker = line[0]
                if maker.trader == o.trader or trades == MAX_TRADES:
                    why, stopped = OWN if maker.trader == o.trader else TOO_MANY_TRADES, True
                    break
                trades += 1
                n = min(o.open, maker.open)
                for x in (maker, o):
                    x.open, x.filled = x.open - n, x.filled + n
                self.say(TRADED, NONE, maker, 0, n, price, 1)
                self.say(TRADED, NONE, o, 0, n, price)
                if not maker.open:
                    self.remove(maker)
            if trades > before:
                self.level(o.stock, 1 - o.side, price)
            if stopped:
                break
        if not o.open:
            return
        if why == NONE:
            self.add(o)
            return self.level(o.stock, o.side, o.price)
        left, o.open = o.open, 0
        self.say(CANCELED, why, o, 0, left)

    def end(self, o, request, why):
        self.remove(o)
        left, o.open = o.open, 0
        self.say(CANCELED, why, o, request, left)
        self.level(o.stock, o.side, o.price)

    def apply(self, command):
        _, id, target, _, price, qty, trader, act, side, stock, _ = command
        self.said = []

        def reject(why):
            self.said.append((target, id, qty, price, 0, trader, REJECTED, why, side % 2, 0, stock))

        if act > REPLACE:
            return reject(BAD_COMMAND)
        if not 1 <= stock < STOCKS:
            return reject(UNKNOWN_STOCK)
        bad = NONE
        if act != MARKET and not 1 <= price < PRICES:
            bad = BAD_PRICE
        elif not 1 <= qty <= MAX_QTY:
            bad = BAD_QTY
        if act < CANCEL:
            rests = act in (LIMIT, POST_ONLY)
            if side > 1:
                return reject(BAD_COMMAND)
            if bad:
                return reject(bad)
            if rests and len(self.orders) == self.room:
                return reject(FULL)
            if act == POST_ONLY and self.facing(stock, side, price) is not None:
                return reject(WOULD_TRADE)
            o = Order(trader, id, stock, side, 0 if act == MARKET else price, qty, act == POST_ONLY)
            self.say(ACCEPTED, NONE, o, id, qty)
            return self.run(o, None if act == MARKET else price, rests)
        o = self.orders.get((trader, target))
        if o is None:
            return reject(UNKNOWN_ORDER)
        if o.stock != stock:
            stock = o.stock
            return reject(OTHER_STOCK)
        if act == CANCEL:
            return self.end(o, id, ASKED)
        if bad:
            return reject(bad)
        if qty <= o.filled:
            return self.end(o, id, FILLED)
        open = qty - o.filled
        stays = price == o.price and open <= o.open
        if not stays and o.post and self.facing(stock, o.side, price) is not None:
            return reject(WOULD_TRADE)
        self.said.append((o.id, id, qty, price, open, trader, REPLACED, NONE, o.side, 0, stock))
        if stays:
            del self.orders[trader, o.id]
            self.orders[trader, id] = o
            changed, o.id, o.open = open != o.open, id, open
            if changed:
                self.level(stock, o.side, price)
            return None
        self.remove(o)
        self.level(stock, o.side, o.price)
        o.id, o.price, o.open = id, price, open
        return self.run(o, price, True)


def main():
    commands = int(sys.argv[1]) if len(sys.argv) > 1 else 300_000
    seed = sys.argv[2] if len(sys.argv) > 2 else "1"
    program = sys.argv[3] if len(sys.argv) > 3 else "build/match"
    core = subprocess.Popen([program, "trace", str(commands), seed], stdout=subprocess.PIPE)
    mine, checked, kinds, most = Exchange(), 0, Counter(), 0
    while head := core.stdout.read(COMMAND.size + 4):
        command = COMMAND.unpack_from(head)
        count = int.from_bytes(head[COMMAND.size :], "little")
        said = list(EVENT.iter_unpack(core.stdout.read(count * EVENT.size)))
        mine.apply(command)
        checked += 1
        if said != mine.said:
            print(f"FAIL command {checked}: {command}\n  the core: {said}\n  expected: {mine.said}")
            core.kill()
            return 1
        kinds.update((e[6], e[7]) for e in said)
        most = max(most, len(mine.orders))
    if core.wait() or checked != commands:
        print(f"FAIL only {checked} of {commands} commands came")
        return 1
    # A check that never sees something says nothing about it. Too many trades cannot
    # happen with this little room: match.cpp tests that.
    wanted = {(REJECTED, w) for w in (BAD_PRICE, BAD_QTY, BAD_COMMAND, UNKNOWN_ORDER, WOULD_TRADE, FULL, UNKNOWN_STOCK, OTHER_STOCK)}
    wanted |= {(CANCELED, w) for w in (ASKED, NO_MORE, OWN, FILLED)} | {(ACCEPTED, NONE), (TRADED, NONE), (REPLACED, NONE)}
    if missing := wanted - set(kinds):
        print(f"FAIL never happened: {sorted(missing)}")
        return 1
    print(f"ok   {checked} commands and {kinds.total()} events, {kinds[TRADED, NONE] // 2} trades, up to {most} orders: the same in Python, seed {seed}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
