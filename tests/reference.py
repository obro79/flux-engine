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
from fractions import Fraction
from pathlib import Path

HEADER = struct.Struct("<IIQqqQHBBI")
SEED = 0x58554C46  # Payload CRCs start from this.
QUOTE = struct.Struct("<2Q2I6q8B4I")
FRAME, SNAPSHOT, OPEN, CLOSE, TICK, END = range(1, 7)
ASSETS = "BTC ETH SOL XRP DOGE ADA LINK AVAX LTC SUI XLM DOT".split()
ORDER = [1, 10, 100, 5000, 20000, 5000, 200, 200, 50, 2000, 20000, 1000]
PROVEN = [25, 10, 25, 25]
ONE = 10**8
STALE, SILENT, APART = 10**9, 30 * 10**9, 250 * 10**6
SLOT = 128  # One shared-memory answer: an 8-byte version, the quote, padding.
QUOTED = re.compile(r'("(?:price|qty)":)([\d.]+)')


def record(payload, seq, t, sent, src, stream, kind, fmt):
    """One whole record, as the C++ writes it."""
    head = HEADER.pack(len(payload), zlib.crc32(payload, SEED), seq, t, sent, src, stream, kind, fmt, 0)
    head = head[:44] + zlib.crc32(head[:44]).to_bytes(4, "little")
    return head + payload + bytes(-len(payload) % 8)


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
            assert zlib.crc32(data[at : at + 44]) == head[-1], f"damaged header after {expected - 1}"
            assert zlib.crc32(payload, SEED) == crc, f"damaged record after {expected - 1}"
            assert seq == expected, "log numbers are not continuous"
            expected += 1
            yield (seq, *head[3:], payload)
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
        self.heard = 0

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
        self.seq = self.last = self.boot = 0
        self.head = 0  # The checksum of the last record's header, which says which one it was.

    def step(self):
        record = next(self.records, None)
        if record is None:
            return False
        self.seq, self.last, sent, src, stream, kind, _, self.head, payload = record
        if kind in (OPEN, CLOSE):
            self.boot = sent or self.boot  # Which start of the machine the times belong to.
            for i in range(48) if stream == 0xFFFF else [stream]:
                self.books[i] = Book()
        elif kind in (FRAME, SNAPSHOT) and self.asset in (None, stream % 12):
            self.books[stream].heard = self.last
            self.books[stream].apply(src, payload)
        return True


def pick(copies, stream):
    a, b = (c.books[stream] for c in copies)
    # Times only compare within one start of the machine, so look at the newest alone.
    boot = max(c.boot for c in copies)
    now = max(c.last for c in copies if c.boot == boot)
    good = [
        x.valid and c.boot == boot and now - c.last <= STALE and now - x.heard <= SILENT
        for c, x in zip(copies, (a, b), strict=True)
    ]
    if all(good):
        return int(b.stamp > a.stamp if a.stamp != b.stamp else b.heard - a.heard > APART)
    return good.index(True) if any(good) else 2


def quote(copies, asset, fees):
    source = [pick(copies, v * 12 + asset) for v in range(4)]
    books = {v: copies[s].books[v * 12 + asset] for v, s in enumerate(source) if s != 2}

    def best(s):
        found = [(b.levels(s, 1)[0][0], v) for v, b in books.items()]
        if not found:
            return 0, 255
        price = max(p for p, _ in found) if s == 0 else min(p for p, _ in found)
        return price, min(v for p, v in found if p == price)

    def route(s):
        # Every level at its price after the fee, as an exact fraction. Only the sum is rounded.
        kept = [1 + Fraction(fee if s else -fee, 10**6) for fee in fees]
        rows = [(p * kept[v], q) for v, b in books.items() for p, q in b.levels(s, PROVEN[v])]
        rows.sort(key=lambda row: row[0], reverse=not s)
        left, total = ORDER[asset] * ONE, 0
        for price, size in rows:
            take = min(left, size)
            total += price * take
            left -= take
        return min(total // ONE, 2**63 - 1), ORDER[asset] * ONE - left

    (bid, bid_venue), (ask, ask_venue) = best(0), best(1)
    (buy, bought), (sell, sold) = route(1), route(0)
    heads = [c.head for c in copies]
    return (*heads, bid, ask, buy, sell, bought, sold, bid_venue, ask_venue, asset, len(books), *source, *fees)


def truth(directory, used):
    """Counts the books used in answers that the market never had.

    Agreeing with the C++ engine is not enough: both could believe a damaged
    book. So play every message once, in the exchange's own order, taking each
    from whichever log has it, and compare. After a message missing from both
    logs nothing is known until the next snapshot.
    """
    frames, snapshots = [{} for _ in range(48)], [{} for _ in range(48)]
    for name in "AB":
        for _, _, _, src, stream, kind, _, _, payload in records(directory, name):
            if kind in (FRAME, SNAPSHOT):
                (frames if kind == FRAME else snapshots)[stream].setdefault(src, payload)
    false = 0
    for i in {stream for stream, _ in used}:
        book, known = Book(), False
        for n in range(max(src for stream, src in used if stream == i) + 1):
            if known and n in frames[i]:
                book.apply(n, frames[i][n])
            elif known := n in snapshots[i]:
                book.apply(n, snapshots[i][n])
            assert book.valid or not known, "the exchange sent a message that does not fit its own book"
            if known and (i, n) in used:
                false += used[i, n] != proven(book)
    return false


def proven(book):
    """The fake exchange speaks Kraken on every market, so ten levels is all its checksum can vouch for."""
    return [book.levels(s, 10) for s in (0, 1)]


def check(directory):
    audit = (Path(directory) / "audit").read_bytes()
    board = (Path(directory) / "board").read_bytes()
    audit = audit[: len(audit) // QUOTE.size * QUOTE.size]  # A killed engine can leave half an answer at the end.
    # What viewers see comes from the board, not the audit file. Check both.
    shown = [board[i * SLOT + 8 : i * SLOT + 8 + QUOTE.size] for i in range(12)]
    shown.sort(key=lambda q: QUOTE.unpack(q)[:2])
    audit += b"".join(shown)
    # The engine's workers run at their own pace, so only one asset's answers are
    # in order. Follow each asset by itself.
    follow, wrong, checked, used = {}, 0, 0, {}
    for at in range(0, len(audit), QUOTE.size):
        a, b, *answer = QUOTE.unpack_from(audit, at)
        asset = answer[10]
        copies = follow.get(asset)
        if copies is None or copies[0].seq > a or copies[1].seq > b:
            copies = follow[asset] = [Copy(directory, "A", asset), Copy(directory, "B", asset)]
        for copy, position in zip(copies, (a, b), strict=True):
            while copy.seq < position and copy.step():
                pass
        checked += 1
        wrong += quote(copies, asset, answer[16:]) != tuple(answer)
        for v, source in enumerate(answer[12:16]):
            if source != 2:
                stream = v * 12 + asset
                book = copies[source].books[stream]
                used[stream, book.src] = proven(book)
    copies = [Copy(directory, "A"), Copy(directory, "B")]
    for copy in copies:
        while copy.step():
            pass
    # Once everything is quiet the board must match the end of the logs.
    late = [QUOTE.unpack(q)[2:] for q in shown]
    late = sum(quote(copies, q[10], q[16:])[2:] != q[2:] for q in late)
    books = {}
    for i in range(48):
        source = pick(copies, i)
        if source != 2:
            book = copies[source].books[i]
            books[i] = {"src": book.src, "bids": book.levels(0), "asks": book.levels(1)}
    return {
        "answers_checked": checked,
        "answers_wrong": wrong,
        "answers_false": truth(directory, used),
        "board_late": late,
        "books": books,
    }


if __name__ == "__main__":
    result = check(sys.argv[1])
    result["books"] = len(result["books"])
    print(json.dumps(result))
    sys.exit(bool(result["answers_wrong"]))
