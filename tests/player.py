"""Plays made-up days into the real exchange while that is killed and frozen, and compares the log with the tape.

    python3 tests/player.py                 every test
    python3 tests/player.py two many        the ones you name
    python3 tests/player.py --seed 7        the same day and faults again

The tape is written here from its layout alone, and the log and the notes are read the
same way. With one connection the log must be the tape, line for line. With many it must
be so for each trader, and no order may stand before one that was answered before it was
sent. What was heard must be what a replay of the log gives.
"""

import argparse
import bisect
import collections
import json
import random
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import types
import zlib
from pathlib import Path

import safe_rig
import venue
from venue import CANCEL, COMMAND, IOC, LIMIT, LOGIN, MARKET, POST_ONLY, REPLACE, REPORT, WELCOME

BUILD = Path(__file__).parent.parent / "build"
HEAD = struct.Struct("<QQQQqqIIII")  # magic lines trades standing first last from ticks crc zero
LINE = struct.Struct("<qIIIIHHHBB")  # due target price qty want wants stock trader act side
assert (HEAD.size, LINE.size) == (64, 32)
ROW = 8 + REPORT.size  # Of what was heard: when, and the report.
MAGIC = 0x3145504154584C46
SECOND = 1_000_000_000
STOCKS = (1, 2, venue.LAST_STOCK)
KILL, STOP, CONT = signal.SIGKILL, signal.SIGSTOP, signal.SIGCONT
CLOCK = time.CLOCK_MONOTONIC_RAW if sys.platform == "darwin" else time.CLOCK_BOOTTIME  # As now_ns().


def now():
    return time.clock_gettime_ns(CLOCK)


def made_up(path, rnd, lines, seconds, traders=60):
    """Traders who cancel and replace orders that others are about to trade with. A first part waits at the start."""
    standing, first = lines // 10, 34_200 * SECOND
    times = sorted(rnd.randrange(int(seconds * SECOND)) for _ in range(lines - standing))
    times = [first, *(first + t for t in times[1:])]
    mine, out = collections.defaultdict(list), []
    for i in range(lines):
        who, side, act, target = rnd.randint(1, traders), rnd.randrange(2), LIMIT, 0
        price = 5000 + rnd.randrange(12)
        if i < standing:
            act, price = POST_ONLY, price + 12 * side
        else:
            act = rnd.choices([LIMIT, POST_ONLY, IOC, MARKET, CANCEL, REPLACE], [30, 15, 12, 3, 30, 10])[0]
        if act in (CANCEL, REPLACE) and mine[who]:
            target = rnd.choice(mine[who][-8:])
        if act != CANCEL:
            mine[who].append(i + 1)
        due = 0 if i < standing else times[i - standing]
        # A cancel names the stock of its order, mostly. The exchange refuses the others.
        stock = out[target - 1][6] if target and rnd.random() < 0.95 else rnd.choice(STOCKS)
        out.append((due, target, price, rnd.randint(1, 100), 0, 0, stock, who, act, side))
    body = b"".join(LINE.pack(*x) for x in out)
    path.write_bytes(HEAD.pack(MAGIC, lines, 0, standing, first, times[-1], 0, 100, zlib.crc32(body), 0) + body)
    return out


class Run:
    """One player at work."""

    def __init__(self, rig, tape, ports, *options, name="notes"):
        self.rig, self.tape, self.notes = rig, tape, rig.dir / name
        command = [BUILD / "player", "--tape", rig.dir / "tape", "--notes", self.notes, "--port", ports, *options]
        self.errors = open(rig.dir / f"{name}.stderr", "w+")
        self.p = subprocess.Popen(
            [str(x) for x in command], stdout=subprocess.PIPE, stderr=self.errors, text=True, start_new_session=True
        )

    def sent(self):
        try:
            data = (self.notes / "sent").read_bytes()
        except FileNotFoundError:
            return []
        return [t for (t,) in struct.iter_unpack("<q", data)]

    def heard(self):
        """When, and what, with the bytes as they came. A killed player leaves zeros at the end."""
        data = (self.notes / "heard").read_bytes()
        rows = [
            (struct.unpack_from("<q", data, i)[0], data[i + 8 : i + ROW]) for i in range(0, len(data) // ROW * ROW, ROW)
        ]
        while rows and not rows[-1][0]:
            rows.pop()
        assert all(when for when, _ in rows), "a hole in the notes"
        return rows

    def going(self):
        assert self.p.poll() is None, f"the player stopped too early: {self.said()}"

    def said(self):
        self.errors.seek(0)
        return self.errors.read()[-1000:]

    def begun(self):
        """Waits until the first timed line is due."""
        while "due at" not in self.said():
            self.going()
            time.sleep(0.01)

    def when_busy(self, seconds=0.3, quiet=0.05):
        """Waits for a moment from which on orders are due all the time for so long, with no longer pause than `quiet`. A day
        can have quiet hours, and it has an end. A fault that comes then hits nobody, and shows nothing."""
        self.going()
        start = int(self.said().split("due at ")[1].split()[0])
        times = [x[0] for x in self.tape if x[0]]
        due = [start + (t - times[0]) / self.speed for t in times]
        while True:
            at = now()
            i = bisect.bisect_left(due, at)
            assert i < len(due) and due[-1] > at + seconds * SECOND, "this test wants to break something when the day is over. The day has to be longer"
            before = at
            while before < at + seconds * SECOND and due[i] - before <= quiet * SECOND:
                before, i = due[i], i + 1
            if before >= at + seconds * SECOND:
                return self.going()
            time.sleep(max(0, due[i] - now()) / SECOND)

    def result(self, wait=120):
        out, _ = self.p.communicate(timeout=wait)
        assert self.p.returncode == 0, f"the player gave up: {self.said()}"
        return json.loads(out)

    def close(self):
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()
        self.errors.close()


def check(run, truth, one, whole=True):
    """The log and the notes against the tape. Returns some numbers that show that something was looked at."""
    number, lines_of = [], collections.defaultdict(list)
    for i, x in enumerate(run.tape):
        lines_of[x[7]].append(i)
        number.append(len(lines_of[x[7]]))
    sent, answered = run.sent(), {}
    log = [c for c in COMMAND.iter_unpack((truth / "truth.commands").read_bytes()) if c[6] and c[7] != LOGIN]
    done, order = collections.Counter(), []
    for c in log:
        t, id_, target, _, price, qty, who, act, side, stock, _ = c
        assert id_ == done[who] + 1, f"trader {who}: order {id_} is in the log after {done[who]}"
        line = lines_of[who][done[who]]
        done[who] += 1
        _, meant, *want, _, _, stock_, _, act_, side_ = run.tape[line]
        assert (target, price, qty, stock, act, side) == (number[meant - 1] if meant else 0, *want, stock_, act_, side_), (
            f"line {line + 1} is in the log as another order"
        )
        assert not one or line == len(order), f"after line {len(order)} of the tape the log has line {line + 1}"
        assert sent[line], f"line {line + 1} is in the log, and the notes do not say that it was sent"
        assert sent[line] <= t, f"line {line + 1} was in the log {t - sent[line]} ns before the notes say it was sent"
        order.append(line)
    assert not whole or len(order) == len(run.tape), f"{len(order)} of {len(run.tape)} lines are in the log"

    reports = collections.defaultdict(list)
    for (r,) in struct.iter_unpack(f"{REPORT.size}s", (truth / "truth.reports").read_bytes()):
        reports[REPORT.unpack(r)[10]].append(r)
    heard, repeats, last, welcomed = collections.Counter(), 0, 0, set()
    for when, r in run.heard():
        assert when >= last, "the times in the notes go back"
        last = when
        n, t, request, who, what = (getattr(venue.Report._make(REPORT.unpack(r)), x) for x in ("number", "t", "request", "trader", "what"))
        assert when >= t, "the notes say that something was heard before it happened"
        if not n:  # A welcome or a refusal.
            welcomed |= {who} if what == WELCOME else set()
            continue
        assert n <= heard[who] + 1, f"trader {who} was told report {n} after {heard[who]}"
        assert reports[who][n - 1] == r, f"trader {who} was told a report {n} that the log does not give"
        repeats += n <= heard[who]
        if n > heard[who]:
            heard[who] = n
            if request:
                answered[lines_of[who][request - 1]] = when
    assert welcomed == set(lines_of), "the notes lack the welcome of a trader"
    if whole:
        assert all(heard[who] == len(r) for who, r in reports.items()), "a report was never heard"
        assert len(answered) == len(run.tape), "a line was never answered"
    latest = 0
    for line in order:
        latest = max(latest, sent[line])
        assert latest <= answered.get(line, latest), "an order went ahead of one that was answered before it was sent"
    run.answered = answered
    moved = sum(b < a for a, b in zip(order, order[1:], strict=False))
    return {"in_log": len(order), "reports": sum(heard.values()), "repeats": repeats, "out_of_order": moved}


def on_time(run, result, speed):
    """No line went out before it was due, and that follows from the start alone."""
    sent, first = run.sent(), next(x[0] for x in run.tape if x[0])
    ready = [t for (t,) in struct.iter_unpack("<q", (run.notes / "ready").read_bytes())]
    for (due, *_), came, t in zip(run.tape, ready, sent, strict=True):
        assert not due or came >= result["start"] + (due - first) / speed - 1, "a line was ready before it was due"
        assert 0 < came <= t, "a line was sent before it was ready"
    return ready, sent


def summary(run, result, speed):
    """The delays that the player prints are those of its notes, each counted from when the line was DUE."""
    first = next(x[0] for x in run.tape if x[0])
    ready, sent = on_time(run, result, speed)
    for name, times in {"ready": ready, "late": sent, "answer": run.answered}.items():
        delays = sorted(times[i] - result["start"] - (x[0] - first) / speed for i, x in enumerate(run.tape) if x[0])
        said = result[name]
        assert said["count"] == len(delays), f"{name}: {said['count']} of {len(delays)} timed lines were counted"
        for key, q in {"p50": 0.5, "p99": 0.99, "p999": 0.999, "max": 1}.items():
            true = delays[min(int(len(delays) * q), len(delays) - 1)]
            assert abs(said[key] - true) < 1000 + true * 0.05, (
                f"{name} {key}: {said[key]} was printed, {true:.0f} is true"
            )


def play(rig, rnd, ports, trouble, *options, lines=60_000, seconds=15, speed=2.5, tape=None):
    """Plays a day while trouble(run) does its worst."""
    tape = tape or made_up(rig.dir / "tape", rnd, lines, seconds)
    run = Run(rig, tape, ports, "--speed", speed, *options)
    run.speed = speed
    try:
        run.begun()
        trouble(run)
        result = run.result()
    finally:
        run.close()
    assert result["finished"] and result["answered"] == len(tape)
    return run, result


def judged(run, result, truth, one):
    said = check(run, truth, one)
    summary(run, result, run.speed)
    return said


def told(result, **more):
    keys = ("lines", "opened", "sent_again", "stood_still_ms")
    return {**{k: result[k] for k in keys}, **more}


def one_exchange(rnd, *options, one=True):
    """One exchange, killed and frozen again and again."""
    rig = venue.Rig(BUILD)
    try:
        rig.ready()
        done = collections.Counter()

        def trouble(run):
            for _ in range(10):
                time.sleep(rnd.uniform(0.1, 0.5))
                run.going()
                if rnd.random() < 0.6:
                    rig.kill()
                    time.sleep(rnd.choice([0, 0.05]))
                    rig.start()
                    done["kills"] += 1
                else:
                    rig.venue.send_signal(STOP)
                    time.sleep(rnd.uniform(0.02, 0.3))
                    rig.venue.send_signal(CONT)
                    done["freezes"] += 1

        # Long enough for ten starts on a busy computer.
        run, result = play(rig, rnd, rig.port, trouble, *options, seconds=40)
        rig.venue.terminate()
        assert rig.venue.wait(20) == 0, rig.log()
        rig.audit()
        return rig, told(result, **done, **judged(run, result, rig.dir, one))
    except BaseException as e:
        e.rig = rig
        raise


def alone(rnd):
    return one_exchange(rnd)


def many(rnd):
    rig, said = one_exchange(rnd, "--connections", 40, one=False)
    assert said["out_of_order"], "with 40 connections the log had the tape's order. Then this tested nothing"
    return rig, said


def two_machines(rnd, *options, one=True, store="memory"):
    """Two machines and the witness. Whoever leads is killed or frozen."""
    rig = safe_rig.Rig(BUILD, store, proxies=False)
    try:
        done = collections.Counter()

        def trouble(run):
            for _ in range(6):
                time.sleep(rnd.uniform(0.1, 0.4))
                leader = rig.led_agreed()
                run.going()
                if rnd.random() < 0.6:
                    rig.signal(leader, KILL)
                    done["kills"] += 1
                    time.sleep(rnd.uniform(0.3, 0.6))
                    rig.start(leader)
                else:
                    rig.signal(leader, STOP)
                    done["freezes"] += 1
                    time.sleep(rnd.uniform(0.1, 0.7))
                    rig.signal(leader, CONT)

        ports = ",".join(map(str, rig.ports))
        run, result = play(rig, rnd, ports, trouble, *options, lines=60_000, seconds=30)
        rig.whole()
        time.sleep(1)  # That the last orders are final, the other machine hears with the next heartbeat.
        for i in range(3):
            rig.signal(i, signal.SIGTERM)
        assert all(p.wait(20) == 0 for p in rig.up.values()), rig.log()
        truth = rig.audit("all")
        for i in range(2):
            rig.compare(rig.audit(i), truth, i)  # A machine may have forgotten the start of its log.
        rig.same_snapshots()
        return rig, told(result, **done, sessions=len(truth.sessions), **judged(run, result, truth.dir, one))
    except BaseException as e:
        e.rig = rig
        raise


def two(rnd):
    return two_machines(rnd)


def two_many(rnd):
    return two_machines(rnd, "--connections", 40, one=False)


def frozen(rnd):
    """The player itself stands still. The run must show that, and not blame the exchange for it."""
    rig = venue.Rig(BUILD)
    try:
        rig.ready()
        stops = []

        def trouble(run):
            for _ in range(5):
                time.sleep(rnd.uniform(0.2, 0.5))
                run.going()
                run.p.send_signal(STOP)
                begin = now()
                time.sleep(rnd.uniform(0.4, 0.6))
                stops.append((begin, now()))
                run.p.send_signal(CONT)

        # The exchange has less time to answer than the player stands still.
        run, result = play(rig, rnd, rig.port, trouble, "--give-up-ms", 350)
        rig.venue.terminate()
        assert rig.venue.wait(20) == 0, rig.log()
        rig.audit()
        said = judged(run, result, rig.dir, True)
        ready, _ = on_time(run, result, run.speed)
        first = next(x[0] for x in run.tape if x[0])
        for begin, end in stops:
            due = [result["start"] + (x[0] - first) / run.speed if x[0] else 0 for x in run.tape]
            inside = [i for i, t in enumerate(due) if begin + 20_000_000 < t < end]
            assert inside, "nothing was due while the player stood still. Then this tested nothing"
            assert all(ready[i] >= end for i in inside), "the player stood still, and its notes say that it did not"
        longest = max(end - begin for begin, end in stops) / 1e6
        assert result["stood_still_ms"] > longest - 60, (
            f"it stood still for {longest} ms and says {result['stood_still_ms']}"
        )
        return rig, told(result, freezes=len(stops), **said)
    except BaseException as e:
        e.rig = rig
        raise


def killed(rnd):
    """The player itself is killed. Its notes must still say all that was sent and heard."""
    rig = venue.Rig(BUILD)
    try:
        rig.ready()
        tape = made_up(rig.dir / "tape", rnd, 60_000, 12)
        run = Run(rig, tape, rig.port, "--speed", 4)
        run.begun()
        time.sleep(rnd.uniform(0.5, 1.5))
        run.going()
        run.p.kill()
        run.p.wait()
        rig.venue.terminate()
        assert rig.venue.wait(20) == 0, rig.log()
        rig.audit()
        said = check(run, rig.dir, True, whole=False)
        sent = sum(t > 0 for t in run.sent())
        assert 0 < said["in_log"] <= sent < len(tape), "it was killed before it began or after it was done"
        run.close()
        # Another program must not go on with this day as if it were a new one.
        rig.start()
        rig.ready()
        again = Run(rig, tape, rig.port, name="again")
        assert again.p.wait(20) == 1 and "begins empty" in again.said(), again.said()
        again.close()
        return rig, {"sent": sent, **said}
    except BaseException as e:
        e.rig = rig
        raise


def stopped(rnd):
    """The player is told to stop in the middle. It must not look like a whole day."""
    rig = venue.Rig(BUILD)
    try:
        rig.ready()
        run = Run(rig, made_up(rig.dir / "tape", rnd, 60_000, 12), rig.port, "--speed", 4)
        run.begun()
        time.sleep(rnd.uniform(0.3, 1))
        run.p.terminate()
        out, _ = run.p.communicate(timeout=20)
        said = json.loads(out)
        assert run.p.returncode == 1 and not said["finished"], "it was stopped, and says that it played to the end"
        assert 0 < said["answered"] < 60_000 and len(run.sent()) == 60_000 and len(run.heard()) == said["heard"]
        run.close()
        rig.venue.terminate()
        assert rig.venue.wait(20) == 0, rig.log()
        rig.audit()
        return rig, {"answered": said["answered"], **check(run, rig.dir, True, whole=False)}
    except BaseException as e:
        e.rig = rig
        raise


def bad_tapes(rnd):
    """A tape that is not whole or makes no sense is refused before anything is sent."""
    rig = types.SimpleNamespace(dir=Path(tempfile.mkdtemp(prefix="flux-player-")))
    rig.close = lambda keep: None if keep else shutil.rmtree(rig.dir)
    try:
        made_up(rig.dir / "tape", rnd, 100, 1)
        good = (rig.dir / "tape").read_bytes()

        def changed(line, field, value):
            body = bytearray(good[64:])
            x = list(LINE.unpack_from(body, line * 32))
            x[field] = value
            LINE.pack_into(body, line * 32, *x)
            head = list(HEAD.unpack(good[:64]))
            head[8] = zlib.crc32(body)
            return HEAD.pack(*head) + body

        bad = {
            "cut": (good[:-32], "not all of it"),
            "one bit": (good[:200] + bytes([good[200] ^ 1]) + good[201:], "damaged"),
            "nothing": (b"", "not a tape"),
            "back in time": (changed(60, 0, 1), "out of time"),
            "trader 0": (changed(3, 7, 0), "trader"),
            "a later order": (changed(20, 1, 90), "comes later"),
            "a login": (changed(20, 8, LOGIN), "not an order"),
            "stock 0": (changed(20, 6, 0), "stock"),
            "a stock too many": (changed(20, 6, venue.LAST_STOCK + 1), "stock"),
        }
        for name, (data, why) in bad.items():
            (rig.dir / "tape").write_bytes(data)
            run = Run(rig, [], 1, name=name)
            assert run.p.wait(10) == 1 and why in run.said(), f"{name}: {run.said()}"
            run.close()
        return rig, {"refused": len(bad)}
    except BaseException as e:
        e.rig = rig
        raise


TESTS = {
    "alone": alone,
    "many": many,
    "two": two,
    "two_many": two_many,
    "frozen": frozen,
    "killed": killed,
    "stopped": stopped,
    "bad_tapes": bad_tapes,
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", help=" ".join(TESTS))
    parser.add_argument("--seed", type=int, default=random.SystemRandom().randrange(10**6))
    parser.add_argument("--rounds", type=int, default=1)
    a = parser.parse_args()
    assert not set(a.tests) - set(TESTS), f"the tests are {' '.join(TESTS)}"
    bad = 0
    for k in range(a.rounds):
        for name in a.tests or TESTS:
            seed, t0 = a.seed + k, time.time()
            try:
                rig, said = TESTS[name](random.Random(f"{name} {seed}"))
                rig.close(keep=False)
                print(json.dumps({"test": name, "seed": seed, "ok": True, **said, "s": round(time.time() - t0, 1)}))
            except (AssertionError, OSError, subprocess.SubprocessError) as e:
                bad += 1
                print(json.dumps({"test": name, "seed": seed, "ok": False, "why": str(e)[:600]}))
                if rig := getattr(e, "rig", None):
                    rig.close(keep=True)
            sys.stdout.flush()
    return bad


if __name__ == "__main__":
    sys.exit(main() != 0)
