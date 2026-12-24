"""The slow, simple version of the engine, written from the format rules alone.

It shares no code with the C++ engine. Both read the same logs and must agree
on every book and on every answer the live engine wrote to its audit file.
Standard library only.
"""

import json
import re
import struct
import sys
import zlib
from pathlib import Path

HEADER = struct.Struct("<IIQqqQHBBI")
QUOTE = struct.Struct("<2Q6q8B")
FRAME, SNAPSHOT, OPEN, CLOSE, TICK, END = range(1, 7)
ASSETS = "BTC ETH SOL XRP DOGE ADA LINK AVAX LTC SUI XLM DOT".split()
ORDER = [1, 10, 100, 5000, 20000, 5000, 200, 200, 50, 2000, 20000, 1000]
PROVEN = [25, 10, 25, 25]
ONE = 10**8
QUOTED = re.compile(r'("(?:price|qty)":)([\d.]+)')


def records(directory, name):
    expected = 1
    for path in sorted(Path(directory).glob(f"{name}-*.log")):
        data = path.read_bytes()
        at = 0
        while len(data) - at >= HEADER.size:
            word = data[at : at + 8]
            if word == bytes(8):
                return  # Nothing finished here yet.
            if word == b"\xff" * 8:
                break  # Carry on in the next file.
            head = HEADER.unpack_from(data, at)
            length, crc, seq = head[:3]
            size = HEADER.size + (length + 7 & ~7)
            payload = data[at + HEADER.size : at + HEADER.size + length]
            check = zlib.crc32(data[at : at + 4])
            check = zlib.crc32(data[at + 8 : at + HEADER.size], check)
            assert zlib.crc32(payload, check) == crc, f"damaged record after {expected - 1}"
            assert seq == expected, "log numbers are not continuous"
            expected += 1
            yield (seq, *head[3:9], payload)
            at += size


def units(text):
    whole, _, part = text.partition(".")
    return int(whole + part.ljust(8, "0"))


class Book:
    def __init__(self):
        self.sides = ({}, {})
        self.valid = False
        self.stamp = 0
        self.src = 0

    def apply(self, src, payload):
        message = json.loads(QUOTED.sub(r'\1"\2"', payload.decode()))
        snapshot = message["type"] == "snapshot"
        if not snapshot and not self.valid:
            return
        data = message["data"][0]
        if snapshot:
            self.sides = ({}, {})
        for side, key in zip(self.sides, ("bids", "asks"), strict=True):
            for row in data[key]:
                price, size = units(row["price"]), units(row["qty"])
                if size:
                    side[price] = (size, row["price"], row["qty"])
                else:
                    side.pop(price, None)
        for s in (0, 1):
            for price in self.ranked(s)[25:]:
                del self.sides[s][price]
        text = "".join(
            word.replace(".", "").lstrip("0")
            for s in (1, 0)
            for price in self.ranked(s)[:10]
            for word in self.sides[s][price][1:]
        )
        self.valid = zlib.crc32(text.encode()) == data["checksum"]
        self.stamp = data["timestamp"]
        self.src = src

    def ranked(self, s):
        return sorted(self.sides[s], reverse=not s)

    def levels(self, s, depth=25):
        return [[p, self.sides[s][p][0]] for p in self.ranked(s)[:depth]]


class Copy:
    """Everything known from one recorder's log."""

    def __init__(self, directory, name, asset=None):
        self.records = records(directory, name)
        self.asset = asset  # Only this one's books are kept. None keeps them all.
        self.books = [Book() for _ in range(48)]
        self.seq = self.last = 0

    def step(self):
        record = next(self.records, None)
        if record is None:
            return False
        self.seq, self.last, _, src, stream, kind, _, payload = record
        if kind in (OPEN, CLOSE):
            for i in range(48) if stream == 0xFFFF else [stream]:
                self.books[i] = Book()
        elif kind in (FRAME, SNAPSHOT) and self.asset in (None, stream % 12):
            self.books[stream].apply(src, payload)
        return True


def pick(copies, stream):
    good = [c.books[stream].valid and copies[1 - i].last - c.last <= 10**9 for i, c in enumerate(copies)]
    if all(good):
        return int(copies[1].books[stream].stamp > copies[0].books[stream].stamp)
    return good.index(True) if any(good) else 2


def quote(copies, asset):
    source = [pick(copies, v * 12 + asset) for v in range(4)]
    books = {v: copies[s].books[v * 12 + asset] for v, s in enumerate(source) if s != 2}

    def best(s):
        found = [(b.levels(s, 1)[0][0], v) for v, b in books.items()]
        if not found:
            return 0, 255
        price = max(p for p, _ in found) if s == 0 else min(p for p, _ in found)
        return price, min(v for p, v in found if p == price)

    def route(s):
        rows = [(p, q) for v, b in books.items() for p, q in b.levels(s, PROVEN[v])]
        rows.sort(key=lambda row: row[0], reverse=not s)
        left, total = ORDER[asset] * ONE, 0
        for price, size in rows:
            take = min(left, size)
            total += price * take
            left -= take
        return total // ONE, ORDER[asset] * ONE - left

    (bid, bid_venue), (ask, ask_venue) = best(0), best(1)
    (buy, bought), (sell, sold) = route(1), route(0)
    return (bid, ask, buy, sell, bought, sold, bid_venue, ask_venue, asset, len(books), *source)


def check(directory):
    audit = (Path(directory) / "audit").read_bytes()
    # The engine's workers run at their own pace, so only one asset's answers are
    # in order. Follow each asset by itself.
    follow, wrong, checked = {}, 0, 0
    for at in range(0, len(audit), QUOTE.size):
        a, b, *answer = QUOTE.unpack_from(audit, at)
        asset = answer[8]
        copies = follow.get(asset)
        if copies is None or copies[0].seq > a or copies[1].seq > b:
            copies = follow[asset] = [Copy(directory, "A", asset), Copy(directory, "B", asset)]
        for copy, position in zip(copies, (a, b), strict=True):
            while copy.seq < position and copy.step():
                pass
        checked += 1
        wrong += quote(copies, asset) != tuple(answer)
    copies = [Copy(directory, "A"), Copy(directory, "B")]
    for copy in copies:
        while copy.step():
            pass
    books = {}
    for i in range(48):
        source = pick(copies, i)
        if source != 2:
            book = copies[source].books[i]
            books[i] = {"src": book.src, "bids": book.levels(0), "asks": book.levels(1)}
    return {"answers_checked": checked, "answers_wrong": wrong, "books": books}


if __name__ == "__main__":
    result = check(sys.argv[1])
    result["books"] = len(result["books"])
    print(json.dumps(result))
    sys.exit(bool(result["answers_wrong"]))
