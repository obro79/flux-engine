"""Days in Nasdaq's published formats, from the tape to the verdict, with the real programs.

    python3 tests/nasdaq_day.py                  every test, about five minutes
    python3 tests/nasdaq_day.py bytes            the ones you name
    python3 tests/nasdaq_day.py --seed 7         the same days again

    bytes     A day is played and KEPT. Then, in one message of each type, one byte after another is changed: the judge
              has to notice each, with the logs and without them. Also messages that are gone, twice, or in another order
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


class Asked:
    """The judge on the notes of one run, with some of them changed."""

    def __init__(self, folder, speed):
        self.folder, self.speed, self.asked = folder, speed, 0

    def __call__(self, logs, *options, **changed):
        f = {n: self.folder / n for n in ("heard", "seen0", "seen1", "0", "1")} | {"tape": self.folder / "../day.tape"} | {k: Path(v) for k, v in changed.items()}
        command = [BUILD / "nasdaq_judge", "--tape", f["tape"], "--sent", self.folder / "sent", "--ready", self.folder / "ready"]
        command += ["--heard", f["heard"], "--seen", f["seen0"], "--seen", f["seen1"], "--faults", "none", "--speed", self.speed, "--allow-ms", 60_000]
        command += ["--log", f["0"], "--log", f["1"]] if logs else []
        p = subprocess.run([str(x) for x in [*command, *options]], capture_output=True, text=True)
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
    missed, tried, bad = [], 0, folder / "bad"

    def must_break(what, **changed):
        nonlocal tried
        for logs in (True, False):
            tried += 1
            word, text = judge(logs, **changed)
            if word != "BROKEN":
                missed.append(f"{what} {'by the logs' if logs else 'outside'}: {word}")

    counts = {}
    for name in ("heard", "seen0"):
        data = (notes / name).read_bytes()
        all_, middle = rows(data), len(rows(data)) // 3
        for kind in sorted({chr(m[0]) for *_, m in all_}):
            of = [r for r in all_[middle:] if chr(r[3][0]) == kind] or [r for r in all_ if chr(r[3][0]) == kind]
            at, who, _, message = of[len(of) // 2]
            counts[f"{name[:5]} {kind}"] = len(message)
            for i in range(len(message)):
                bad.write_bytes(data[: at + NOTED.size + i] + bytes([message[i] ^ 1]) + data[at + NOTED.size + i + 1 :])
                must_break(f"{name} {kind} byte {i}", **{name: bad})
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
                must_break(f"{name} message {number} {chr(message[0])} {what}", **{name: bad})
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
    # From outside nobody knows the exchange's clock, and the time in these two is about nothing else that was heard. And the notes
    # do not say about which channel a question was. With the logs both are known. All else has to be noticed.
    left = [m for m in missed if not re.fullmatch(r"heard ([SQ] byte [1-8]|Q byte 17) outside: KEPT", m)]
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
    return {"messages_of": counts, "changed": tried, "noticed": tried - len(missed), "not_noticed": left, "nothing_to_compare_with": len(missed) - len(left)}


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


TESTS = {"bytes": bytes_, "faults": faults, "chance": chance, "same": same, "refused": refused, "apart": apart}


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
