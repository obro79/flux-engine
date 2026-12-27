"""Lies that change many messages at once, in a way that fits together. tests/nasdaq_day.py changes one byte at a time, and those
that it can not notice alone it sets aside. The judge of a Nasdaq day is asked about each lie, with the logs and from outside.
It must not say KEPT to any of them, and must say it to the lies that are none. What it can not see from outside is here too:
then it has to say so in words.

    python3 tests/nasdaq_judge_breaks.py [--seed 5]              every lie. It ends with 1 if the judge believed one
    python3 tests/nasdaq_judge_breaks.py --notes FOLDER number   only lies with this word, about a day that --keep FOLDER left
"""

import argparse
import random
import struct
import sys
import tempfile
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from nasdaq_day import HEAD, NOTED, Asked, kept, play, small_day


def rows(data):
    at, out = 0, []
    while at + NOTED.size <= len(data):
        when, number, who, size = NOTED.unpack_from(data, at)
        if not when:
            break
        out.append([when, number, who, bytearray(data[at + NOTED.size : at + NOTED.size + size])])
        at += NOTED.size + (size + 7 & ~7)
    return out


def write(path, all_):
    """Numbered again in each stream, as an exchange would that never said more than this."""
    next_, out = Counter(), bytearray()
    for when, _, who, m in all_:
        next_[who] += 1
        out += NOTED.pack(when, next_[who], who, len(m)) + m + bytes(-len(m) % 8)
    path.write_bytes(out)
    return path


def edit(kinds_heard, kinds_seen, f):
    """f(message, whether it is OUCH) changes each message of these types. Both followers of the prices hear the same."""

    def change(heard, *seen):
        for all_, kinds, mine in (heard, kinds_heard, True), *((x, kinds_seen, False) for x in seen):
            for r in all_:
                if chr(r[3][0]) in kinds:
                    f(r[3], mine)

    return change


def drop(kinds_heard, kinds_seen):
    def change(heard, *seen):
        for all_, kinds in (heard, kinds_heard), *((x, kinds_seen) for x in seen):
            all_[:] = [r for r in all_ if chr(r[3][0]) not in kinds]

    return change


def cut(of_heard, of_seen):
    """The last messages never came."""

    def change(heard, *seen):
        del heard[len(heard) - len(heard) // of_heard if of_heard else len(heard) :]
        for x in seen:
            del x[len(x) - len(x) // of_seen if of_seen else len(x) :]

    return change


def clock(m, mine):
    """Where the time stands in a message, and its size."""
    return (1, 8) if mine else (5, 6)


def time_of(m, mine):
    at, size = clock(m, mine)
    return int.from_bytes(m[at : at + size], "big")


def set_time(m, mine, t):
    at, size = clock(m, mine)
    m[at : at + size] = t.to_bytes(size, "big")


def later(heard, *seen):
    """Every clock was an hour ahead, and all messages agree."""
    for all_, mine in (heard, True), *((x, False) for x in seen):
        for r in all_:
            set_time(r[3], mine, time_of(r[3], mine) + 3600 * 10**9)


def stands_still(heard, *seen, swap=False):
    """The clock of the second machine was behind, so for some time every message has the same time. From outside that is no lie:
    time never goes back. The logs tell that it was not so. But if then the second follower hears two of those messages the other way round, number N is not the same for all."""
    middle = len(seen[0]) // 2
    first, last = time_of(seen[0][middle][3], False), time_of(seen[0][middle + 200][3], False)
    for all_, mine in (heard, True), *((x, False) for x in seen):
        for r in all_:
            if first < time_of(r[3], mine) <= last:
                set_time(r[3], mine, first)
    if swap:
        x = seen[1]
        i = next(i for i in range(middle + 1, middle + 199) if x[i][3][1:3] != x[i + 1][3][1:3])
        x[i][3], x[i + 1][3] = x[i + 1][3], x[i][3]


OUTSIDE = "outside"


def lies():
    """What is changed, how, and whether KEPT is the right word for it. OUTSIDE: only for whoever has no logs."""
    yield "nothing is changed", lambda *all_: None, True
    yield "the clock stands still for 200 messages", stands_still, OUTSIDE
    yield "all clocks are an hour ahead", later, OUTSIDE
    yield "the clock stands still, and two followers hear another message under one number", lambda *all_: stands_still(*all_, swap=True), False
    yield "the answer to every question for the next number is 1", edit("Q", "", lambda m, _: struct.pack_into(">I", m, 9, 1)), False
    yield "the answer to every question for the next number is a million too high", edit("Q", "", lambda m, _: struct.pack_into(">I", m, 9, int.from_bytes(m[9:13], "big") + 10**6)), False
    yield "no question is ever answered", drop("Q", ""), False
    yield "all trades have the number 7", edit("E", "E", lambda m, mine: struct.pack_into(">Q", m, 26 if mine else 23, 7)), False
    yield "the public never hears that a stock may be traded", drop("", "H"), False
    yield "it is midnight all day", edit("SAUCDEJQ", "SRHAEXDU", lambda m, mine: set_time(m, mine, 0)), False
    yield "the last 1% of what the public gets never comes", cut(0, 100), False
    yield "the last 1% of what the accounts get never comes", cut(100, 0), False


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("words", nargs="*")
    parser.add_argument("--seed", type=int, default=5)
    parser.add_argument("--keep")
    parser.add_argument("--notes")
    a = parser.parse_args()
    believed = 0
    with tempfile.TemporaryDirectory(prefix="flux-lies-") as name:
        folder = Path(name)
        day = Path(a.notes or a.keep or folder / "day")
        if not a.notes:
            day.mkdir(parents=True, exist_ok=True)
            result, _ = play(day, "run", f"tape file {small_day(day, random.Random(a.seed))}\nspeed 1000\n{HEAD}")
            kept(result)
        judge, data = Asked(day / "run", 1000), [(day / "run" / n).read_bytes() for n in ("heard", "seen0", "seen1")]
        for what, change, fine in lies():
            if a.words and not any(w in what for w in a.words):
                continue
            told = [rows(d) for d in data]
            change(*told)
            h, s, t = (write(folder / n, x) for n, x in zip("hst", told, strict=True))
            for logs in (True, False):
                word, text = judge(logs, heard=h, seen0=s, seen1=t)
                right = (word == "KEPT") == (fine is True or (fine is OUTSIDE and not logs))
                right &= logs or word != "KEPT" or "Whether they are right nobody sees from outside" in text
                believed += not right
                why = "" if word == "KEPT" else ": " + " ".join(text.split("\n")[1].split())[:150]
                print(f"{'ok  ' if right else 'FAIL'} {what}. {'By the logs' if logs else 'From outside'} {word}{why}", flush=True)
    print(f"{believed} answers of the judge are wrong")
    return min(believed, 1)


if __name__ == "__main__":
    sys.exit(main())
