"""Days in Nasdaq's published formats, from the tape to the verdict, with the real programs.

    python3 tests/nasdaq_day.py                  every test, about eight minutes
    python3 tests/nasdaq_day.py bytes            the ones you name
    python3 tests/nasdaq_day.py --seed 7         the same days again

    bytes     A day is played and KEPT. Then, in one message of each type, one byte after another is changed: the judge
              has to notice each, with the logs and without them. Also messages that are gone, twice, or in another order
    fields    The same with whole fields: each one of each type, in some messages, for everybody who hears it. In that day,
              and in a small one that has the types and the endings that the first lacks. What the judge can not know
              from outside has a name and a reason in UNKNOWN, and is counted
    faults    Machines and gateways are killed and frozen while prices are lost. KEPT, both ways
    chance    Two more days, each with eleven faults by chance: machines and gateways are killed, machines stand still, the
              leader dies while the other one does, and prices are lost. KEPT, both ways
    same      The same tape in our own format gives the same trades and books
    refused   A tape with something that OUCH has no place for: nothing starts, and the line is named
    apart     The judge includes nothing of the exchange or its gateway
"""

import argparse
import json
import random
import re
import struct
import subprocess
import sys
import tempfile
import time
from collections import Counter
from pathlib import Path

TOP = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(TOP / "day"), str(TOP / "tests")]
import make_itch_day  # noqa: E402
import nasdaq_run  # noqa: E402
import run as runs  # noqa: E402
import scenario  # noqa: E402
import tape as tapes  # noqa: E402

BUILD = TOP / "build"
NOTED = struct.Struct("<qIHH")  # when number who size, then the message
WORDS = {0: "KEPT", 1: "BROKEN", 2: "STOPPED", 3: "NOT KNOWN"}
HEAD = "setup two copies, memory\nspeak nasdaq\nallow trading stops for 5 s\n"


def small_day(folder, rnd):
    """20 stocks, in which everything happens often. Played in some ten seconds."""
    day, _ = make_itch_day.make(rnd.randrange(10**6), 20, 9000, rare=False)
    (folder / "itch").write_bytes(day.out)
    cut = [BUILD / "day", "cut", "--file", folder / "itch", "--out", folder / "day.tape", "--from", "09:30", "--minutes", 390, "--made-up", "yes"]
    subprocess.run([str(x) for x in cut], check=True, capture_output=True)
    return folder / "day.tape"


def play(folder, name, text, build=BUILD):
    """The whole result, and the folder with the notes."""
    said = []
    result = runs.once(scenario.parse(text), build, folder / name, said.append)
    assert "judge" in result, (result, said)
    return result, folder / name


def kept(result):
    """The judges say so, and the run too. On a busy computer the player comes late to its own orders. Then the run says
    NOT KNOWN, because how long trading stopped can not be told. That is no matter here, and nothing else is let through."""
    assert result["judge"]["inside"]["word"] == result["judge"]["outside"]["word"] == "KEPT", (result["word"], result["why"], result["words"])
    assert result["word"] == runs.KEPT or all("the player itself was over" in w for w in result["why"]), result["why"]
    return result["judge"]


def rows(data):
    """Where each noted message begins, and what it is."""
    at, out = 0, []
    while at + NOTED.size <= len(data):
        when, number, who, size = NOTED.unpack_from(data, at)
        if not when:
            break
        out.append((at, who, number, data[at + NOTED.size : at + NOTED.size + size]))
        at += NOTED.size + (size + 7 & ~7)
    return out


# Every field of every type that these days have: where it stands, and its size. From the documents, the type and the options too.
TIME, HEAD_ = ("time", 1, 8), [("type", 0, 1), ("stock number", 1, 2), ("tracking", 3, 2), ("time", 5, 6)]
OUCH = {
    "S": [TIME, ("event", 9, 1)],
    "A": [TIME, ("number", 9, 4), ("side", 13, 1), ("shares", 14, 4), ("stock", 18, 8), ("price", 26, 8), ("time in force", 34, 1), ("display", 35, 1), ("order", 36, 8), ("capacity", 44, 1),
          ("sweep", 45, 1), ("cross", 46, 1), ("state", 47, 1), ("text", 48, 14), ("length", 62, 2)],
    "U": [TIME, ("old number", 9, 4), ("number", 13, 4), ("side", 17, 1), ("shares", 18, 4), ("stock", 22, 8), ("price", 30, 8), ("time in force", 38, 1), ("display", 39, 1), ("order", 40, 8),
          ("capacity", 48, 1), ("sweep", 49, 1), ("cross", 50, 1), ("state", 51, 1), ("text", 52, 14), ("length", 66, 2)],
    "C": [TIME, ("number", 9, 4), ("shares", 13, 4), ("reason", 17, 1), ("length", 18, 2)],
    "D": [TIME, ("number", 9, 4), ("shares", 13, 4), ("reason", 17, 1), ("not traded", 18, 4), ("price", 22, 8), ("liquidity", 30, 1), ("strategy", 31, 1), ("length", 32, 2)],
    "E": [TIME, ("number", 9, 4), ("shares", 13, 4), ("price", 17, 8), ("liquidity", 25, 1), ("trade", 26, 8), ("length", 34, 2)],
    "Q": [TIME, ("next number", 9, 4), ("length", 13, 2)],
}  # fmt: skip
ITCH = {
    "S": [("event", 11, 1)],
    "R": [("stock", 11, 8), ("category", 19, 1), ("financial", 20, 1), ("round lot", 21, 4), ("round lots only", 25, 1), ("class", 26, 1), ("sub-type", 27, 2), ("authenticity", 29, 1),
          ("short sale", 30, 1), ("ipo", 31, 1), ("tier", 32, 1), ("etp", 33, 1), ("leverage", 34, 4), ("inverse", 38, 1)],
    "H": [("stock", 11, 8), ("state", 19, 1), ("reserved", 20, 1), ("reason", 21, 4)],
    "A": [("order", 11, 8), ("side", 19, 1), ("shares", 20, 4), ("stock", 24, 8), ("price", 32, 4)],
    "E": [("order", 11, 8), ("shares", 19, 4), ("trade", 23, 8)],
    "X": [("order", 11, 8), ("shares", 19, 4)],
    "D": [("order", 11, 8)],
    "U": [("old order", 11, 8), ("order", 19, 8), ("shares", 27, 4), ("price", 31, 4)],
}  # fmt: skip
# What nobody can know who has only these messages, and why. All else has to be noticed. unknown() says when a change is one of these.
UNKNOWN = {
    "Q time": "Nothing else happens when a question is answered, so no other message has this time. It can only not be earlier than the"
    " message before it, not later than the one after it, and after the last one not far ahead of all other clocks",
    "Q channel": "What was asked is not in the notes. If the next number is the same in two channels, either can be meant",
    "first event time": "It is the first message of all, and only the public gets it. So nothing says when it was, but that it was not after the next one",
}
FAR = 10**10  # That far ahead a clock may be. kStands in nasdaq_judge.cpp.


def fields(ouch, m):
    """Name, place and size. Each option is three bytes: its size, its name and its value."""
    if not ouch:
        return HEAD_ + ITCH[chr(m[0])]
    out = [("type", 0, 1), *OUCH[chr(m[0])]]
    for i in range(out[-1][1] + out[-1][2], len(m) if out[-1][0] == "length" else 0, 3):
        out += [("option size", i, 1), ("option", i + 1, 1), ({28: "channel", 12: "only wait"}[m[i + 1]], i + 2, 1)]
    assert sum(size for *_, size in out) == len(m), (m, out)
    return out


def noticed(word, text, logs):
    """A change breaks a promise. Only an answer to a question from far in the future, and none after it, can also be a clock that was
    wrong. From outside nobody can tell, so there the judge says that, and NOT KNOWN. Whether a changed bit makes a time later or
    earlier depends on what time it is."""
    return word == "BROKEN" or not logs and word == "NOT KNOWN" and "the time in the answer to a question is" in text and "ahead of all other messages" in text


def next_numbers(before):
    """The next free number in each channel, by what the account has heard: one more than the highest that was used."""
    next_ = {}
    for m in before:
        if chr(m[0]) in "AUJ":
            channel = next((m[at] for name, at, _ in fields(True, m) if name == "channel"), 0)
            at = 13 if m[:1] == b"U" else 9
            next_[channel] = max(next_.get(channel, 1), int.from_bytes(m[at : at + 4]) + 1)
    return next_


def unknown(ouch, stream, i, new):
    """The name in UNKNOWN, if message i of this stream could as well have been this one. Else nothing."""
    old = stream[i]
    changed = [f for f in fields(ouch, old) if old[f[1] : f[1] + f[2]] != new[f[1] : f[1] + f[2]]]
    assert len(changed) == 1, changed
    name, at, size = changed[0]
    when = lambda m: int.from_bytes(m[1:9] if ouch else m[5:11])  # noqa: E731
    if name == "time":
        in_place = (not i or when(stream[i - 1]) <= when(new)) and (when(new) <= when(stream[i + 1]) if i + 1 < len(stream) else when(new) < when(old) + 2 * FAR)
        if ouch and old[:1] == b"Q" and in_place:
            return "Q time"
        if not ouch and not i and in_place:
            return "first event time"
    if ouch and old[:1] == b"Q" and name == "channel" and new[at]:
        next_ = next_numbers(stream[:i])
        if next_.get(new[at], 1) == int.from_bytes(old[9:13]):
            return "Q channel"
    return None


class Asked:
    """The judge on the notes of one run, with some of them changed."""

    def __init__(self, folder, speed):
        self.folder, self.speed, self.asked = folder, speed, 0

    def __call__(self, logs, *options, **changed):
        f = {n: self.folder / n for n in ("heard", "seen0", "seen1", "0", "1")} | {"tape": self.folder / "../day.tape"} | {k: Path(v) for k, v in changed.items()}
        command = [BUILD / "nasdaq_judge", "--tape", f["tape"], "--sent", self.folder / "sent", "--ready", self.folder / "ready"]
        command += ["--heard", f["heard"], "--seen", f["seen0"], "--seen", f["seen1"], "--faults", "none", "--speed", self.speed, "--allow-ms", 60_000]
        command += ["--log", f["0"], "--log", f["1"]] if logs else []
        p = subprocess.run([str(x) for x in [*command, *options]], capture_output=True, encoding="utf-8", errors="replace")  # It may repeat a damaged name.
        assert p.returncode in WORDS, p.stderr
        self.asked += 1
        return WORDS[p.returncode], p.stdout


def bytes_(folder, rnd):
    tape = small_day(folder, rnd)
    result, notes = play(folder, "run", f"tape file {tape}\nspeed 1000\n{HEAD}")
    kept(result)
    judge = Asked(notes, 1000)
    for logs in (True, False):
        word, text = judge(logs)
        assert word == "KEPT", text
        print_ = re.search(r"fingerprint (\w+)", text)[1]
        assert judge(logs, "--same-as", print_)[0] == "KEPT" and "promise 4" in judge(logs, "--same-as", "1234")[1]
    missed, not_known, tried, bad = [], Counter(), 0, folder / "bad"

    def must_break(what, why=None, **changed):
        nonlocal tried
        for logs in (True, False):
            tried += 1
            word, text = judge(logs, **changed)
            if noticed(word, text, logs):
                continue
            if why and not logs:
                not_known[why] += 1
            else:
                missed.append(f"{what} {'by the logs' if logs else 'outside'}: {word}")

    counts = {}
    for name in ("heard", "seen0"):
        data = (notes / name).read_bytes()
        all_, middle = rows(data), len(rows(data)) // 3
        streams = {}
        for _, w, _, m in all_:
            streams.setdefault(w, []).append(m)
        for kind in sorted({chr(m[0]) for *_, m in all_}):
            of = [r for r in all_[middle:] if chr(r[3][0]) == kind] or [r for r in all_ if chr(r[3][0]) == kind]
            at, who, number, message = of[len(of) // 2]
            counts[f"{name[:5]} {kind}"] = len(message)
            for i in range(len(message)):
                new = message[:i] + bytes([message[i] ^ 1]) + message[i + 1 :]
                bad.write_bytes(data[: at + NOTED.size] + new + data[at + NOTED.size + len(new) :])
                # Only one follower hears the changed price here, and the other one tells. So there nothing is unknown.
                must_break(f"{name} {kind} byte {i}", unknown(True, streams[who], number - 1, new) if name == "heard" else None, **{name: bad})
        # A message is gone, and the ones after it have moved up, as if the exchange had never sent it.
        for what in ("gone", "twice", "swapped"):
            for _ in range(5):
                pick = rnd.randrange(middle, len(all_) - 1)
                at, who, number, message = all_[pick]
                if message[0:1] == b"Q":
                    continue
                new, k = [], 0
                for j, (_, w, n, m) in enumerate(all_):
                    if w == who and j == pick:
                        k += {"gone": -1, "twice": 1, "swapped": 0}[what]
                        if what == "gone":
                            continue
                        if what == "twice":
                            new.append((j, w, n, m))
                    new.append((j, w, n + (k if w == who and j >= pick else 0), m))
                if what == "swapped":
                    other = next((j for j in range(pick + 1, len(new)) if new[j][1] == who), None)
                    if other is None or new[other][3] == message:
                        continue
                    new[pick], new[other] = (*new[pick][:3], new[other][3]), (*new[other][:3], message)
                out, whens = bytearray(), {j: NOTED.unpack_from(data, a)[0] for j, (a, *_) in enumerate(all_)}
                for j, w, n, m in new:
                    out += NOTED.pack(whens[j], n, w, len(m)) + m + bytes(-len(m) % 8)
                bad.write_bytes(out)
                must_break(f"{name} message {number} {chr(message[0])} {what}" + (f" {message.hex()} {all_[other][3].hex()}" if what == "swapped" else ""), **{name: bad})
    # Another tape than the one that was played is the same as an exchange that did something else.
    data = tape.read_bytes()
    lines = tapes.HEAD.unpack_from(data)[1]
    for act in (0, 2, 4, 5):  # Limit, trade now, cancel, replace.
        of = [n for n in range(lines // 3, lines) if data[64 + 32 * n + 30] == act]
        for field, at in {"price": 12, "shares": 16, "trader": 28, "side": 31}.items():
            if of and not (act == 4 and field in ("price", "shares")) and not (act > 3 and field == "trader"):  # A cancel has neither, and nobody can touch an order of another trader.
                new, n = bytearray(data), rnd.choice(of)
                new[64 + 32 * n + at] ^= 3 if field == "trader" else 1
                struct.pack_into("<I", new, 56, tapes.zlib.crc32(new[64:]))
                bad.write_bytes(new)
                for logs in (True, False):
                    tried += 1
                    word, text = judge(logs, tape=bad)
                    if word != "BROKEN" and "has no place in OUCH" not in text:
                        missed.append(f"line {n + 1} with another {field}, act {act}: {text}")
    # The two logs. A copy that lacks the end, a damaged one, and only one of two.
    files = sorted((notes / "0").glob("R-*.log"))
    damaged = folder / "damaged"
    damaged.mkdir()
    for f in files:
        (damaged / f.name).write_bytes(f.read_bytes())
    b = bytearray(files[0].read_bytes())
    b[5000] ^= 1
    (damaged / files[0].name).write_bytes(b)
    word, text = judge(True, **{"0": damaged})
    assert word == "BROKEN" and "damaged" in text, text
    return {"messages_of": counts, "changed": tried, "noticed": tried - len(missed) - not_known.total(), "not_noticed": missed, "nobody_can_know": not_known}


def every_kind(folder):
    """A short day by hand, with what the other days lack: market orders, orders that may only wait, somebody who meets himself, a
    replace of an order that has traded all of it, and in most channels a replace that comes too late as the last thing."""
    lines, trades = [], []

    def line(stock, trader, act, side, price, qty, target=0, *meets):
        lines.append((target, price, qty, len(trades), len(meets), stock, trader, act, side))
        trades.extend(meets)
        return len(lines)

    limit, market, now, wait, cancel, replace, buy, sell = 0, 1, 2, 3, 4, 5, 0, 1
    for s in range(1, 13):
        p = 1000 + 10 * s
        a = line(s, 1, limit, sell, p, 100)
        line(s, 2, market, buy, 0, 30, 0, (a, 30))
        line(s, 2, now, buy, p, 100, 0, (a, 70))
        d = line(s, 1, wait, sell, p + 1, 50)
        line(s, 2, wait, buy, p + 1, 10)
        line(s, 1, limit, buy, p + 1, 20)
        g = line(s, 3, limit, buy, p - 5, 40)
        g = line(s, 3, replace, buy, p - 4, 60, g)
        less = line(s, 3, replace, buy, p - 4, 25, g)
        line(s, 2, limit, sell, p - 4, 10, 0, (less, 10))
        d = line(s, 1, replace, sell, p + 3, 40, d)
        line(s, 1, cancel, sell, 0, 0, d)
        b = line(s, 1, limit, sell, p, 100)
        line(s, 2, now, buy, p, 40, 0, (b, 40))
        line(s, 1, replace, sell, p + 2, 40, b)
        line(s, 2, now, sell, p - 4, 15, 0, (less, 15))
        line(s, 1, limit, sell, p + 5, 10 * s)
        line(s, 1, market, buy, 0, 7)
        if s % 4:
            line(s, 3, cancel, buy, 0, 0, less)
            line(s, 3, replace, buy, p - 2, 30, less)
    start, step = 34200 * 10**9, 5 * 10**7
    body = b"".join(tapes.LINE.pack(start + n * step, *x) for n, x in enumerate(lines)) + b"".join(tapes.TRADE.pack(*t) for t in trades)
    path = folder / "day.tape"
    path.write_bytes(tapes.HEAD.pack(tapes.MAGIC, len(lines), len(trades), 0, start, start + (len(lines) - 1) * step, 0, 100, tapes.zlib.crc32(body), 0) + body)
    return path


def fields_(folder, rnd, often=3):
    tried, missed, not_known, had = 0, [], Counter(), {}
    for day in ("small", "by hand"):
        (folder / day).mkdir()
        tape = small_day(folder / day, rnd) if day == "small" else every_kind(folder / day)
        result, notes = play(folder / day, "run", f"tape file {tape}\nspeed {1000 if day == 'small' else 10}\n{HEAD}")
        kept(result)
        judge, bad = Asked(notes, 1000 if day == "small" else 10), folder / "bad"
        for name in ("heard", "seen0"):
            ouch, data, streams, of = name == "heard", (notes / name).read_bytes(), {}, {}
            for at, who, number, m in rows(data):
                streams.setdefault(who, []).append(m)
                kind = chr(m[0]) + ("+" if ouch and len(m) > {"A": 67, "U": 71}.get(chr(m[0]), 99) else "")  # One that may only wait says so.
                of.setdefault(kind, []).append((at, who, number - 1, m))
            for kind, all_ in of.items():
                # The first and the last too: what comes before or after a message can be all that tells.
                for at, who, i, m in dict.fromkeys([all_[0], all_[-1], *rnd.sample(all_, min(often, len(all_)))]):
                    for field, begin, size in fields(ouch, m):
                        old = int.from_bytes(m[begin : begin + size])
                        full = 256**size
                        for value in {old ^ 1, (old + 1) % full, (old - 1) % full, old ^ full >> 1, 0, rnd.randrange(full)} - {old}:
                            new = m[:begin] + value.to_bytes(size) + m[begin + size :]
                            bad.write_bytes(data[: at + NOTED.size] + new + data[at + NOTED.size + len(new) :])
                            why = unknown(ouch, streams[who], i, new)
                            for logs in (True, False):
                                tried += 1
                                # Every follower hears the same, so they can not tell on each other.
                                word, text = judge(logs, **({"heard": bad} if ouch else {"seen0": bad, "seen1": bad}))
                                if noticed(word, text, logs):
                                    continue
                                if why and not logs:
                                    not_known[why] += 1
                                else:
                                    missed.append(f"{day}, {name} {kind} message {i + 1} of {who}, {field} {value} for {old} {'by the logs' if logs else 'outside'}: {word}")
                had[f"{name[:5]} {kind}"] = len(fields(ouch, all_[0][3]))
    assert {k[6:7] for k in had if k[0] == "h"} == {*OUCH} and {k[6:7] for k in had if k[0] == "s"} == {*ITCH}, had
    return {"fields_of": had, "changed": tried, "noticed": tried - len(missed) - not_known.total(), "not_noticed": missed, "nobody_can_know": not_known, "because": UNKNOWN}


def faults(folder, rnd):
    text = f"tape file {small_day(folder, rnd)}\nspeed 1000\n{HEAD}\n"
    text += "10:30:00 kill the leader, back after 1 s\n11:20:00 lose 30% of prices on line A, for 3 s\n12:00:00 kill the leader's gateway, back after 200 ms\n"
    text += "12:50:00 freeze the follower, for 300 ms\n50 ms later kill the leader, back after 1 s\n14:40:00 freeze the leader, for 600 ms\n"
    result, _ = play(folder, "run", text)
    judge = kept(result)
    assert len(result["faults"]) == 6 and all(f["proof"] for f in result["faults"]), result["faults"]
    return {"lines": judge["lines"], "trades": judge["trades"], "messages": judge["reports"], "sessions": result["judge"]["inside"]["sessions"]}


def chance(folder, rnd):
    said = []
    for day in "ab":
        (folder / day).mkdir()
        text = f"tape file {small_day(folder / day, rnd)}\nspeed 600\n{HEAD}\n"
        for (first, last), n in zip(tapes.BUSY, (1, 1, 4, 5)):
            text += f"random {n} faults, seed {rnd.randrange(10**6)}, between {first} and {last}, only kill freeze lose double gateway\n"
        result, _ = play(folder / day, "run", text)
        judge = kept(result)
        assert result["faults"] and all(f["proof"] for f in result["faults"]), result["faults"]
        said.append({"lines": judge["lines"], "trades": judge["trades"], "faults": [f["line"] for f in result["faults"]]})
    return {"days": said}


def same(folder, rnd):
    text = f"tape file {small_day(folder, rnd)}\nspeed 1000\n{HEAD}"
    prints = {}
    for speak in scenario.SPEAK:
        result, _ = play(folder, speak, text.replace("speak nasdaq", f"speak {speak}"))
        assert result["judge"]["word"] == "KEPT", (speak, result["why"])
        prints[speak] = result["judge"]["fingerprint"]
    assert prints["flux"] == prints["nasdaq"], prints
    return prints


def refused(folder, _):
    lines = [
        ((1_000_000, 100, 0, 0), "999,999"),
        ((100, 0, 0, 0), "price"),
        ((100, 100, 0, 4), "means no order"),
    ]
    for i, ((qty, price, target, act), why) in enumerate(lines):
        path = folder / f"{i}.tape"
        good = [tapes.LINE.pack(10**9 + n, 0, 100, 100, 0, 0, 1, 1, 0, 0) for n in range(3)]
        good.append(tapes.LINE.pack(2 * 10**9, target, price, qty, 0, 0, 1, 1, act, 0))
        body = b"".join(good)
        path.write_bytes(tapes.HEAD.pack(tapes.MAGIC, 4, 0, 0, 10**9, 2 * 10**9, 0, 10_000, tapes.zlib.crc32(body), 0) + body)
        p = subprocess.run([BUILD / "nasdaq_player", "--tape", path, "--setup", folder / "setup"], capture_output=True, text=True)
        assert p.returncode == 1 and "line 4" in p.stderr and why in p.stderr, p.stderr
    try:
        runs.once(scenario.parse(f"tape file {folder}/0.tape\n{HEAD}"), BUILD)
    except runs.Refused as e:
        assert "can not be said in OUCH" in str(e), e
    else:
        raise AssertionError("a day that can not be said was played")
    return {"lines": len(lines)}


def apart(*_):
    seen = set()
    for name in ("nasdaq_judge.cpp", "judge.cpp", "plain_ouch.hpp", "plain_book.hpp", "tape.hpp"):
        seen |= set(re.findall(r'#include\s+"([^"]+)"', (TOP / "src/day" / name).read_text()))
    assert seen == {"judge.cpp", "plain_ouch.hpp", "plain_book.hpp", "tape.hpp"}, f"the judge includes {seen}"
    return {}


TESTS = {"bytes": bytes_, "fields": fields_, "faults": faults, "chance": chance, "same": same, "refused": refused, "apart": apart}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", choices=[[], *TESTS])
    parser.add_argument("--seed", type=int, default=random.randrange(10**6))
    o = parser.parse_args()
    bad = 0
    for name in o.tests or TESTS:
        began = time.monotonic()
        with tempfile.TemporaryDirectory(prefix="flux-nasdaq-day-") as folder:
            try:
                said = TESTS[name](Path(folder), random.Random(o.seed))
                wrong = said.get("not_noticed")
            except AssertionError as e:
                said, wrong = {"why": str(e)[:3000]}, True
        bad += bool(wrong)
        print(f"{'FAIL' if wrong else 'ok  '} {name:8} {time.monotonic() - began:.0f} s, seed {o.seed}: {json.dumps(said)}", flush=True)
    return min(bad, 1)


if __name__ == "__main__":
    sys.exit(main())
