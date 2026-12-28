"""Whole runs with the real programs, judged by build/judge. The exchange is killed and
frozen while build/player plays a made-up day into it, and a price follower writes down what it saw.

    python3 tests/day_judge.py                 every test
    python3 tests/day_judge.py alone two       the ones you name
    python3 tests/day_judge.py --seed 7        the same day and faults again

The judge must say KEPT, and something else as soon as one note is changed.
tests/day_judge.cpp forges thousands of notes; this shows that the formats are the real ones.
"""

import argparse
import json
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import types
from pathlib import Path

import make_itch_day
import player
import safe_rig
import venue
from player import CONT, KILL, STOP

TOP = Path(__file__).parent.parent
BUILD = TOP / "build"
ROW = player.ROW  # Of what was heard.
SEEN = struct.Struct("<qQqQIIHBBBBH")  # when number t qty price orders stock did kind side last zero
assert SEEN.size == 48
CHANGE, GOOD, NOT_GOOD, PICTURE = 1, 2, 3, 4
WORDS = {"KEPT": 0, "BROKEN": 1, "STOPPED": 2, "NOT KNOWN": 3}


def now():
    """The clock of all programs here, as in now_ns()."""
    clock = time.CLOCK_MONOTONIC_RAW if sys.platform == "darwin" else time.CLOCK_BOOTTIME
    return time.clock_gettime_ns(clock)


class Follower(safe_rig.Follower):
    """Writes down each change when it has it, and whether it calls its prices good. If this thread itself
    stood still, it called nothing good meanwhile, and the last moment at which it did was when it looked
    last. The C++ follower says the same (venue_client.cpp). Otherwise the exchange gets the blame."""

    def __init__(self, *ports):
        self.rows, self.noted, self.good, self.last = [SEEN.pack(now(), 0, 0, 0, 0, 0, 0, PICTURE, 0, 0, 0, 0)], 0, False, 1
        self.looked, self.stand_still, self.stood = now(), 0, 0
        super().__init__(*ports)

    def drain(self):
        if self.good and self.stand_still:
            time.sleep(self.stand_still)
            self.stand_still = 0
        n = super().drain()
        self.note()
        return n

    def note(self):
        t = now()
        if self.good and t - self.looked > 20_000_000:
            self.say(self.looked, False)
            self.stood += 1
        self.looked = t
        while self.noted + 1 in self.changes:
            self.noted += 1
            kind, side, self.last, _, price, qty, orders, stock, _, taken = venue.CHANGE.unpack(self.changes[self.noted])
            self.rows.append(SEEN.pack(t, self.noted, taken, qty, price, orders, stock, CHANGE, kind, side, self.last, 0))
        fresh = t - self.last_sent.get(self.session, 0) < 100_000_000
        good = fresh and self.noted == self.newest and self.last == 1
        if good != self.good:
            self.say(t, good)

    def hold_up(self, seconds):
        """This thread alone stands still once, while prices change and it calls them good."""
        end = time.monotonic() + 10
        while self.noted < 1000:
            assert time.monotonic() < end and not self.error, f"the follower heard of no prices: {self.error}"
            time.sleep(0.001)
        self.stand_still = seconds

    def say(self, t, good):
        self.good = good
        self.rows.append(SEEN.pack(t, self.noted, 0, 0, 0, 0, 0, GOOD if good else NOT_GOOD, 0, 0, 0, 0))

    def end(self, path):
        """Once nothing new comes any more."""
        deadline = time.monotonic() + 10
        while self.noted < self.newest or not self.newest:
            assert time.monotonic() < deadline, "the follower did not get to the end"
            time.sleep(0.05)
        self.over = True
        self.join()
        assert not self.error, self.error
        path.write_bytes(b"".join(self.rows))


class Faults:
    """What was planned, and the proof that it happened, from outside the program that was hit."""

    def __init__(self):
        self.lines, self.kills, self.freezes = [], 0, 0

    def kill(self, whom, process, stop):
        begin = now()
        stop()
        self.kills += 1
        return lambda: self.add(begin, "kill", whom, f"signal={-process.returncode}")

    def freeze(self, whom, process, stop):
        begin = now()
        stop()
        time.sleep(0.01)
        state = subprocess.run(["ps", "-o", "state=", "-p", str(process.pid)], capture_output=True, text=True).stdout
        self.freezes += 1
        return lambda: self.add(begin, "freeze", whom, f"state={state[:1]}")

    def add(self, begin, what, whom, proof):
        self.lines.append(f"{begin} {now()} {what} {whom} {proof}\n")


def records(folder):
    """How many records the released log in this folder has."""
    count = 0
    for file in sorted(folder.glob("R-*.log")):
        b, at = file.read_bytes(), 0
        while at + 48 <= len(b) and (n := struct.unpack_from("<I", b, at)[0]) not in (0, 0xFFFFFFFF):
            at, count = at + 48 + (n + 7 & ~7), count + 1
    return count


def both_logs_whole(rig):
    """The follower hears a moment later than the leader that a record is on both machines, and only
    then puts it into this log. Stopped in that moment it lacks the last ones, and the judge says so."""
    t0 = time.monotonic()
    while records(rig.dir / "0") != records(rig.dir / "1"):
        assert time.monotonic() < t0 + 10, "one copy never got the end of the log"
        time.sleep(0.01)
    return round((time.monotonic() - t0) * 1e3)


def judge(rig, *options, **changed):
    """Runs the judge. `changed` says which notes to take from another file."""
    files = {"tape": "tape", "sent": "notes/sent", "ready": "notes/ready", "heard": "notes/heard", "seen": "seen", "faults": "faults", **changed}
    command = [BUILD / "judge", "--json", rig.dir / "verdict.json", "--speed", rig.speed, "--allow-ms", 10_000]
    for name, file in files.items():
        command += [f"--{name}", file if file == "none" else rig.dir / file]
    for log in rig.logs:
        command += ["--log", log]
    p = subprocess.run([str(x) for x in [*command, *options]], capture_output=True, text=True)
    assert p.returncode < 4, f"the judge gave up: {p.stderr}"
    said = json.loads((rig.dir / "verdict.json").read_text())
    assert p.returncode == WORDS[said["word"]] and p.stdout.startswith(said["word"])
    said["text"] = p.stdout
    return said


def must(said, word, promise=0, why=""):
    assert said["word"] == word and (word == "NOT KNOWN" or said["promise"] == promise) and why in said["text"], (
        f"the judge should say {word} {promise} {why}, and says: {said['text']}"
    )
    return said


def judged(rig, run, result, faults, one):
    """The verdict on this run, and on this run with one thing changed."""
    rig.speed = run.speed
    (rig.dir / "faults").write_text("".join(faults.lines) or "none")
    how = ["--connections", "one" if one else "many"]
    said = must(judge(rig, *how), "KEPT")
    assert said["in_log"] == said["lines"] == len(run.tape) and said["seen"] == said["changes"] > 0
    assert said["faults"] == len(faults.lines) and said["trades"] > 1000
    if one:
        must(judge(rig, *how, "--same-as", said["fingerprint"]), "KEPT")
        must(judge(rig, *how, "--same-as", "1234"), "BROKEN", 4)
    else:
        assert judge(rig)["word"] in ("BROKEN", "NOT KNOWN"), "with many connections the log can not be the tape"
    must(judge(rig, *how, "--allow-ms", 1), "STOPPED", 8)
    if len(rig.logs) == 2:
        one_log, twice = types.SimpleNamespace(**vars(rig)), types.SimpleNamespace(**vars(rig))
        one_log.logs, twice.logs = rig.logs[1:], [rig.logs[0], rig.logs[0] / "../0"]
        must(judge(one_log, *how), "NOT KNOWN", 0, "the other one is missing")
        try:
            judge(twice, *how)
        except AssertionError as e:
            assert "the same log twice" in str(e), e
        else:
            raise AssertionError("one log passed for two that agree")
    (rig.dir / "bad").write_text("5 6 kill nobody signal=9\n")
    must(judge(rig, *how, faults="bad"), "NOT KNOWN", 0, "no order was due")
    heard, seen = (rig.dir / "notes/heard").read_bytes(), (rig.dir / "seen").read_bytes()
    middle = len(heard) // (2 * ROW) * ROW
    while not struct.unpack_from("<Q", heard, middle + 8)[0]:
        middle += ROW
    (rig.dir / "bad").write_bytes(heard[:middle] + heard[middle + ROW :])
    must(judge(rig, *how, heard="bad"), "BROKEN", 3)
    (rig.dir / "bad").write_bytes(heard[: middle + 50] + bytes([heard[middle + 50] ^ 1]) + heard[middle + 51 :])
    must(judge(rig, *how, heard="bad"), "BROKEN", 3)
    middle = len(seen) // 96 * 48
    while seen[middle + 42] != CHANGE:
        middle += 48
    (rig.dir / "bad").write_bytes(seen[:middle] + seen[middle + 48 :])
    must(judge(rig, *how, seen="bad"), "BROKEN", 5)
    (rig.dir / "bad").write_text("".join(faults.lines) + f"{now()} {now()} kill nobody -\n")
    must(judge(rig, *how, faults="bad"), "NOT KNOWN", 0, "nobody outside saw")
    ms = lambda ns: round(ns / 1e6, 1)  # noqa: E731
    return {
        "lines": said["lines"],
        "trades": said["trades"],
        "reports": said["reports"],
        "changes": said["seen"],
        "kills": faults.kills,
        "freezes": faults.freezes,
        "sessions": said["sessions"],
        "copied": said["copied"],
        "longest_stop_ms": ms(said["longest_stop_ns"]),
        "limit": re.search(r"still allows (\S+)", said["text"])[1],
    }


def one_exchange(rnd, *options, one=True):
    rig, faults = venue.Rig(BUILD), Faults()
    try:
        rig.ready()
        repair, a, b = rig.ports[3], rig.ports[5], rig.ports[7]
        follower = Follower([a, b], [repair])

        def trouble(run):
            follower.hold_up(0.3)
            for n in range(8):
                time.sleep(rnd.uniform(0.2, 0.6))
                follower.stand_still = 0.3  # As on a busy computer. Nobody may blame the exchange for that.
                time.sleep(0.4)
                run.when_busy()
                # One is always a long freeze. After a kill it can be back in 40 ms, and that is no stop to the judge.
                if n != 4 and rnd.random() < 0.6:
                    over = faults.kill("exchange", rig.venue, rig.kill)
                    rig.start()
                else:
                    over = faults.freeze("exchange", rig.venue, lambda: rig.venue.send_signal(STOP))
                    time.sleep(rnd.uniform(0.1 if n == 4 else 0.02, 0.3))
                    rig.venue.send_signal(CONT)
                over()

        run, result = player.play(rig, rnd, rig.port, trouble, *options, lines=30_000, seconds=40)  # 16 s, and the faults need some 7.
        follower.end(rig.dir / "seen")
        rig.venue.terminate()
        assert rig.venue.wait(20) == 0, rig.log()
        rig.logs = [rig.dir / "log"]
        assert follower.stood, "the follower never stood still"
        return rig, judged(rig, run, result, faults, one)
    except BaseException as e:
        e.rig = rig
        raise


def two_machines(rnd, *options, one=True, day=None):
    rig, faults = safe_rig.Rig(BUILD, "memory", proxies=False), Faults()
    try:
        how = day(rig, rnd) if day else {"lines": 30_000, "seconds": 35}  # 14 s, and the faults need some 6.
        follower = Follower(rig.lines, rig.repair)

        def trouble(run):
            follower.hold_up(0.3)
            for _ in range(5):
                time.sleep(rnd.uniform(0.2, 0.6))
                rig.whole()  # Now, because it can take long.
                run.when_busy()
                leader = rig.led_agreed()
                if rnd.random() < 0.6:
                    over = faults.kill(f"copy{leader + 1}", rig.up[leader], lambda who=leader: rig.signal(who, KILL))
                    time.sleep(rnd.uniform(0.3, 0.6))
                    rig.start(leader)
                else:
                    over = faults.freeze(f"copy{leader + 1}", rig.up[leader], lambda who=leader: rig.signal(who, STOP))
                    time.sleep(rnd.uniform(0.1, 0.7))
                    rig.signal(leader, CONT)
                over()

        ports = ",".join(map(str, rig.ports))
        run, result = player.play(rig, rnd, ports, trouble, *options, **how)
        rig.whole()
        follower.end(rig.dir / "seen")
        waited = both_logs_whole(rig)
        for i in range(3):
            rig.signal(i, player.signal.SIGTERM)
        assert all(p.wait(20) == 0 for p in rig.up.values()), rig.log()
        rig.logs = [rig.dir / "0", rig.dir / "1"]
        said = judged(rig, run, result, faults, one)
        assert said["copied"] > said["lines"]
        said["copies_equal_after_ms"] = waited
        return rig, said
    except BaseException as e:
        e.rig = rig
        raise


def alone(rnd):
    return one_exchange(rnd)


def many(rnd):
    return one_exchange(rnd, "--connections", 40, one=False)


def two(rnd):
    return two_machines(rnd)


def two_many(rnd):
    return two_machines(rnd, "--connections", 40, one=False)


def day_of_nasdaq(rig, rnd):
    """A made-up day in Nasdaq's format, cut by build/day. 200 stocks, seven hours in some 14 seconds."""
    day, _ = make_itch_day.make(rnd.randrange(10**6), 200, 60_000, rare=False)
    (rig.dir / "itch").write_bytes(day.out)
    cut = [BUILD / "day", "cut", "--file", rig.dir / "itch", "--out", rig.dir / "tape", "--from", "09:00"]
    cut += ["--minutes", 420, "--traders", 40, "--made-up", "yes"]
    p = subprocess.run([str(x) for x in cut], capture_output=True, text=True)
    assert p.returncode == 0, p.stderr
    tape = (rig.dir / "tape").read_bytes()
    _, lines, trades, *_ = player.HEAD.unpack_from(tape)
    assert trades > 1000
    end = player.HEAD.size + lines * player.LINE.size
    return {"tape": list(player.LINE.iter_unpack(tape[player.HEAD.size : end])), "speed": 1800}


def cut(rnd):
    """The cutter, the player, two machines and the judge. The tape says which orders have to trade, also
    after they were replaced, and the judge says KEPT only if all of them did."""
    rig, said = two_machines(rnd, day=day_of_nasdaq)
    v = json.loads((rig.dir / "verdict.json").read_text())
    assert v["expected"] == v["lines"] and v["with_trades"] > 1000 and v["different"] == 0, v
    assert len(v["stocks"]) > 100
    return rig, said | {"stocks": len(v["stocks"]), "lines_with_trades": v["with_trades"]}


def same_books(rnd):
    """The judge's books say the same as those written in Python, about random commands."""
    seed = rnd.randrange(10**6)
    check = [sys.executable, TOP / "tests/reference_match.py", "200000", str(seed), BUILD / "day_judge"]
    p = subprocess.run([str(x) for x in check], capture_output=True, text=True)
    assert p.returncode == 0, p.stdout + p.stderr
    return nothing(), {"said": p.stdout.strip()}


def shares_nothing(_):
    """The judge includes nothing of the exchange. The tape is the only file that both know."""
    seen = set()
    for name in ("judge.cpp", "plain_book.hpp", "tape.hpp"):
        seen |= set(re.findall(r'#include\s+"([^"]+)"', (TOP / "src/day" / name).read_text()))
    assert seen == {"plain_book.hpp", "tape.hpp"}, f"the judge includes {seen}"
    return nothing(), {"includes": sorted(seen)}


def nothing():
    rig = types.SimpleNamespace(dir=Path(tempfile.mkdtemp(prefix="flux-judge-")))
    rig.close = lambda keep: shutil.rmtree(rig.dir)
    return rig


TESTS = {"shares_nothing": shares_nothing, "same_books": same_books, "alone": alone, "many": many, "two": two, "two_many": two_many, "cut": cut}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", help=" ".join(TESTS))
    parser.add_argument("--seed", type=int, default=random.SystemRandom().randrange(10**6))
    a = parser.parse_args()
    assert not set(a.tests) - set(TESTS), f"the tests are {' '.join(TESTS)}"
    bad = 0
    for name in a.tests or TESTS:
        t0 = time.time()
        try:
            rig, said = TESTS[name](random.Random(f"{name} {a.seed}"))
            rig.close(keep=False)
            print(json.dumps({"test": name, "seed": a.seed, "ok": True, **said, "s": round(time.time() - t0, 1)}))
        except (AssertionError, OSError, subprocess.SubprocessError) as e:
            bad += 1
            print(json.dumps({"test": name, "seed": a.seed, "ok": False, "why": str(e)[:1500]}))
            if rig := getattr(e, "rig", None):
                rig.close(keep=True)
        sys.stdout.flush()
    return bad


if __name__ == "__main__":
    sys.exit(main() != 0)
