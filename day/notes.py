"""Reads what the player noted, while it is written or after the run.

For numbers on the page and beside the verdict only: how many orders were on their way when
something broke, and how long until the next answer. Whether a promise was kept is decided by
the judge, which shares nothing with this file. The layouts are at the top of src/day/judge.cpp.
"""

import bisect
import struct
from array import array
from pathlib import Path

HEARD = struct.Struct("<q Q 16x Q 16x q 16x H 6x")  # when number request session trader
RECORD = struct.Struct("<II")  # The head of a record in a log: length and checksum. 40 more bytes follow.
COMMAND = struct.Struct("<8x Q 32x")
NEXT_FILE = 2**64 - 1
assert HEARD.size == 88 and COMMAND.size == 48


class Names:
    """Which line of the tape is a trader's command number n?"""

    def __init__(self, tape):
        self.lines, self.due = {}, array("q")
        for n, row in enumerate(tape.rows(), 1):
            self.lines.setdefault(row[7], array("I")).append(n)
            self.due.append(row[0])
        self.standing = tape.standing

    def line(self, trader, number):
        return self.lines[trader][number - 1]


class Heard:
    """The answers, as they come in. Reports that answer nothing and repeats are passed over."""

    CHUNK = HEARD.size << 12

    def __init__(self, path):
        self.path, self.at = Path(path), 0
        self.reports = {}  # trader -> the newest report number
        self.told = {}  # trader -> how many commands were answered
        self.when, self.who, self.session = array("q"), array("H"), array("q")
        self.last = 0  # When anything at all was heard last, also a welcome.

    def read(self):
        """Takes what is new. Returns how many answers that were."""
        before = len(self.when)
        try:
            file = open(self.path, "rb")
        except FileNotFoundError:
            return 0
        with file:
            file.seek(self.at)
            while data := file.read(self.CHUNK):
                whole = len(data) // HEARD.size * HEARD.size
                for when, number, request, session, trader in HEARD.iter_unpack(data[:whole]):
                    if not when:  # The rest of the file is not written yet.
                        return len(self.when) - before
                    self.at += HEARD.size
                    self.last = when
                    if not number or number <= self.reports.get(trader, 0):
                        continue
                    self.reports[trader] = number
                    if request:
                        self.told[trader] = request
                        self.when.append(when)
                        self.who.append(trader)
                        self.session.append(session)
                if whole < self.CHUNK:
                    break
        return len(self.when) - before

    def next_after(self, t):
        """The first answer after t from another leader than the one before, or None."""
        i = bisect.bisect_right(self.when, t)
        old = self.session[i - 1] if i else 0
        for k in range(i, len(self.when)):
            if self.session[k] != old:
                return self.when[k]
        return None

    def answered_at(self, names):
        """For each line, from 1, when it was answered. 0: never."""
        out, done = array("q", bytes(8 * (len(names.due) + 1))), {}
        for when, who in zip(self.when, self.who, strict=True):
            done[who] = done.get(who, 0) + 1
            out[names.line(who, done[who])] = when
        return out


class Log:
    """Counts each trader's orders in the numbered log of one copy, while it grows."""

    def __init__(self, folder):
        self.folder, self.file, self.at, self.taken = Path(folder), 1, 0, {}

    def read(self):
        try:
            while True:
                with open(self.folder / f"R-{self.file:08}.log", "rb") as f:
                    f.seek(self.at)
                    over = self.take(f)
                if not over:
                    return
                self.file, self.at = self.file + 1, 0
        except FileNotFoundError:
            return

    def take(self, f):
        """Until the first record that is not finished. True if the log goes on in the next file."""
        while data := f.read(1 << 18):
            at = 0
            while at + 8 <= len(data):
                word = int.from_bytes(data[at : at + 8], "little")
                if word == NEXT_FILE:
                    return True
                if not word:
                    return False
                size = 48 + (word & 0xFFFFFFFF) + 7 & ~7
                if at + size > len(data):
                    break
                if size == 96:
                    (number,) = COMMAND.unpack_from(data, at + 48)
                    trader, act = struct.unpack_from("<HB", data, at + 88)
                    if trader and act < 6:
                        self.taken[trader] = max(number, self.taken.get(trader, 0))
                at += size
                self.at += size
            if not at:
                return False
            f.seek(self.at)
        return False


def lost(told, taken):
    """Orders that were answered and are not in this log."""
    return sum(max(0, n - taken.get(who, 0)) for who, n in told.items())


def sent_at(path):
    """For each line, from 1, when it was first sent. 0: never."""
    out = array("q", bytes(8))
    data = Path(path).read_bytes()
    out.frombytes(data[: len(data) // 8 * 8])
    return out
