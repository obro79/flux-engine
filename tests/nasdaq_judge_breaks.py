"""Lies that change many messages at once, in a way that fits together. tests/nasdaq_day.py changes one byte at a time, and those
that it can not notice alone it sets aside. The judge of a Nasdaq day is asked about each lie, with the logs and from outside.

    python3 tests/nasdaq_judge_breaks.py [--seed 5]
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


def put(m, at, form, value):
    struct.pack_into(form, m, at, value)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seed", type=int, default=5)
    a = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="flux-lies-") as name:
        folder, rnd = Path(name), random.Random(a.seed)
        result, notes = play(folder, "run", f"tape file {small_day(folder, rnd)}\nspeed 1000\n{HEAD}")
        kept(result)
        judge = Asked(notes, 1000)

        def lie(what, change):
            """change(heard, seen) -> both, changed. The two followers hear the same."""
            heard, seen = change(rows((notes / "heard").read_bytes()), rows((notes / "seen0").read_bytes()))
            h, s = write(folder / "h", heard), write(folder / "s", seen)
            words = [judge(logs, heard=h, seen0=s, seen1=s) for logs in (True, False)]
            print(f"{what}\n    by the logs: {words[0][0]}, from outside: {words[1][0]}")
            for w, text in words:
                if w != "KEPT":
                    print("       ", " ".join(text.split("\n")[1].split())[:170])

        def edit(kinds_heard, kinds_seen, f):
            def change(heard, seen):
                for r in heard:
                    if chr(r[3][0]) in kinds_heard:
                        f(r[3], True)
                for r in seen:
                    if chr(r[3][0]) in kinds_seen:
                        f(r[3], False)
                return heard, seen

            return change

        lie("nothing is changed", lambda h, s: (h, s))
        lie("the answer to every question for the next number is 1", edit("Q", "", lambda m, _: put(m, 9, ">I", 1)))
        lie("no question is ever answered", lambda h, s: ([r for r in h if r[3][:1] != b"Q"], s))
        lie("all trades have the number 7", edit("E", "E", lambda m, mine: put(m, 26 if mine else 23, ">Q", 7)))
        lie("the public never hears that a stock may be traded (Trading Action)", lambda h, s: (h, [r for r in s if r[3][:1] != b"H"]))
        lie("it is midnight all day", edit("SAUCDEJQ", "SRHAEXDU", lambda m, mine: put(m, 1, ">Q", 0) if mine else m.__setitem__(slice(5, 11), bytes(6))))
        last = lambda all_: all_[: -(len(all_) // 100)]  # noqa: E731
        lie("the last 1% of what the public gets never comes", lambda h, s: (h, last(s)))
        lie("the last 1% of what the accounts get never comes", lambda h, s: (last(h), s))


if __name__ == "__main__":
    main()
