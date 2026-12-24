"""Destroys machines of the exchange that runs on two, while traders trade at full speed.

    python3 tests/safe.py                       every test
    python3 tests/safe.py kill --kills 100      the ones you name
    python3 tests/safe.py --store memory        the same without disk syncs
    python3 tests/safe.py speed --rounds 5      against the exchange on one machine, in turn

Three traders and a price follower stand outside. They are written from the message
layout alone (see venue.py) and share no code with the C++ ones. What they check:
  each report a trader was told is in the final log, with the same number and content;
  each command is in the final log once, as it was sent;
  both machines end with the same log, and a change of prices has one number and one
  content, whichever machine sent it, before and after any takeover;
  an old leader does not call its prices fresh once another one leads.
The two machines are really this one computer.
"""

import argparse
import json
import random
import resource
import shutil
import statistics
import subprocess
import sys
import time
from pathlib import Path

import pair
import venue
from safe_rig import CONT, KILL, STOP, Rig, Trader


def now():
    """Taken before anything is broken: a large program takes longer to die than the other one to take over."""
    return time.monotonic(), set(Trader.heard)


def first_answer(rig, before, seconds=20):
    """How long after that moment a trader heard of something that a new leader did."""
    since, sessions = before

    def new():
        rig.look()
        return set(Trader.heard) - sessions

    rig.wait("an answer from a new leader", new, seconds)
    return (Trader.heard[min(new())] - since) * 1000


def manners(rig):
    """The leader lets a new program in on its first connection, and answers about prices. The
    other machine does not answer, says no to a trader at once, and hangs up."""
    i = rig.leader()
    s = venue.call(rig.ports[i])
    s.sendall(venue.command(venue.LOGIN, 0, 77, program=5))
    assert venue.hear(s).what == venue.WELCOME
    assert rig.follower.asked_of(rig.repair[i]), "the leader does not answer about prices"
    i = 1 - i
    s = venue.call(rig.ports[i])
    s.sendall(venue.command(venue.LOGIN, 0, 77))
    assert venue.hear(s).why == venue.NOT_LOGGED_IN and venue.gone(s)
    before = rig.follower.asked_of(rig.repair[i])
    assert before is None, f"the machine that follows answered a question about prices: {before}"


def kill(rig, rnd, times=100):
    """kill -9 the whole leading machine, again and again. Every fifth time more is lost than the program."""
    rig.trade(rnd)
    gaps = []
    for n in range(1, times + 1):
        rig.rest(rnd.uniform(0.05, 0.6))
        old = rig.leader()
        before = now()
        rig.signal(old, KILL)
        gaps.append(first_answer(rig, before))
        rig.rest(rnd.uniform(0, 0.3))
        rig.start(old, *(rig.lose(old, rnd) if n % 5 == 0 else []))
        rig.whole()
    return {"kills": times, "machines_lost": times // 5, "first_answer_ms": pair.summary(gaps), **rig.finish()}


def freeze(rig, rnd, times=10):
    """Freeze the leader, and wake it when another one leads."""
    rig.trade(rnd)
    for _ in range(times):
        rig.rest(rnd.uniform(0.1, 0.6))
        old = rig.leader()
        before = now()
        rig.signal(old, STOP)
        first_answer(rig, before)
        rig.rest(rnd.uniform(0, 0.6))
        rig.signal(old, CONT)
        rig.whole()
    return {"frozen": times, **rig.finish()}


def cut(rig, rnd, times=10):
    """Cut the leader off from the other two. Everybody outside still reaches it."""
    rig.trade(rnd)
    rig.rest(0.3)
    manners(rig)
    for _ in range(times):
        rig.rest(rnd.uniform(0.1, 0.6))
        old, mode, before = rig.leader(), rnd.choice(["hold", "close"]), now()
        for link, proxy in rig.proxy.items():
            if old in link:
                proxy.mode = mode
        first_answer(rig, before)
        rig.rest(rnd.uniform(0, 0.6))
        rig.heal()
        rig.whole()
    return {"cuts": times, **rig.finish()}


def witness(rig, rnd):
    """Without the witness trading goes on. If the leader dies too it stops, and goes on when it is back."""
    rig.trade(rnd)
    rig.rest(0.3)
    rig.signal(2, KILL)
    rig.rest(1)
    before = sum(t.answered for t in rig.crowd)
    rig.rest(1)
    assert sum(t.answered for t in rig.crowd) > before, "trading stopped when only the witness was gone"
    old = rig.leader()
    rig.signal(old, KILL)
    rig.rest(1)
    heard = len(Trader.heard)
    rig.rest(1)
    assert len(Trader.heard) == heard, "it went on without a second vote"
    before = now()
    rig.start(2)
    ms = first_answer(rig, before)
    rig.start(old)
    rig.whole()
    return {"back_after_ms": round(ms), **rig.finish()}


def together(rig, rnd, times=5):
    """kill -9 all three at one moment, and start them again."""
    rig.trade(rnd)
    for _ in range(times):
        rig.rest(rnd.uniform(0.2, 0.8))
        for i in range(3):
            rig.signal(i, KILL)
        before = now()
        for i in rnd.sample(range(3), 3):
            rig.start(i)
            time.sleep(rnd.uniform(0, 0.05))
        first_answer(rig, before)
        rig.whole()
    return {"times": times, **rig.finish()}


def power(rig, rnd, times=3):
    """With syncs, and power is lost everywhere at full speed. Nobody may miss anything."""
    rig.trade(rnd)
    for _ in range(times):
        rig.rest(rnd.uniform(0.5, 1))
        for i in range(3):
            pair.power_cut(rig, i)  # Kills it, and takes away what the disk was never told to keep.
        before = now()
        for i in range(3):
            rig.start(i)
        first_answer(rig, before)
        rig.whole()
    return {"times": times, **rig.finish()}


def no_power(rig, rnd):
    """Without syncs, and power is lost everywhere. The exchange must stay down and say why.
    If somebody then starts a new one with empty disks, every trader must be told."""
    rig.trade(rnd)
    rig.rest(0.5)
    for i in range(3):
        rig.signal(i, KILL)
    for i in range(2):
        rig.start(i, *rig.lose(i, rnd))
    rig.start(2)
    heard = len(Trader.heard)
    rig.wait("both to say that they are blank", lambda: all("BLANK" in w for _, w in rig.roles().values()))
    rig.rest(2)
    assert len(Trader.heard) == heard and rig.leader() is None, "it went on after it had lost answers"
    for i in range(3):
        rig.signal(i, KILL)
        shutil.rmtree(rig.dir / str(i))
        rig.start(i, "--new", "yes")
    rig.wait("every trader to be told", lambda: all(t.error for t in rig.crowd))
    for t in rig.crowd:
        assert t.told and f"why={venue.UNKNOWN_REPORT}" in str(t.error), t.error
    return {"answers_after": 0, "told_that_the_log_is_gone": len(rig.crowd)}


def chaos(rig, rnd, seconds=30):
    """Kills, freezes and cuts of any of the three, on top of each other."""
    rig.trade(rnd)
    faults, end = {"kill": 0, "freeze": 0, "cut": 0, "heal": 0}, time.monotonic() + seconds
    while time.monotonic() < end:
        what, i = rnd.choice(list(faults)), rnd.randrange(3)
        if what == "heal":
            rig.heal()
        elif what == "cut":
            rnd.choice(list(rig.proxy.values())).mode = rnd.choice(["hold", "close"])
        elif rig.up[i].poll() is None:
            rig.signal(i, KILL if what == "kill" else STOP)
        faults[what] += 1
        rig.rest(rnd.uniform(0, 0.5))
    return {"faults": faults, **rig.finish()}


TESTS = {test.__name__: test for test in (kill, freeze, cut, witness, together, chaos, power, no_power)}
STORE = {"power": "disk", "no_power": "memory"}  # The others are run either way.


def watched(build):
    """The programs again, with slow_sync.h writing down what their disk syncs really saved."""
    out, here = build / "watched-safe", Path(__file__).parent
    out.mkdir(exist_ok=True)
    for name in ("safe", "pair"):
        command = ["c++", "-std=c++20", "-O2", "-pthread", "-march=native", "-include", here / "slow_sync.h"]
        subprocess.run([*command, here.parent / f"src/{name}.cpp", "-o", out / name], check=True)
    for name in ("venue", "venue_client"):
        shutil.copy(build / name, out)
    return out


def speed(rounds, build):
    """The exchange on one machine, and on two without and with disk syncs, taking turns."""

    def client(ports, role, *options):
        command = [build / "venue_client", "--role", role, *ports, *options]
        return subprocess.Popen([str(x) for x in command], stdout=subprocess.PIPE, text=True)

    def measure(ports, loops, orders, window):
        time.sleep(3)  # At first each program makes spare log files, and that keeps the disk busy.
        move = client(ports, "move", "--trader", 1, "--rate", 1000)
        react = json.loads(client(ports, "react", "--trader", 2, "--count", loops).communicate(timeout=300)[0])
        move.terminate()
        move.wait()
        crowd = [
            client(ports, "load", "--trader", 3 + i, "--seed", i + 1, "--window", window, "--count", orders)
            for i in range(2)
        ]
        rates = [json.loads(p.communicate(timeout=300)[0])["commands_per_second"] for p in crowd]
        answer = react["order_to_report_ns"]
        return answer["p50"] / 1000, answer["p99"] / 1000, sum(rates)

    def one(loops, orders, window):
        rig = venue.Rig(build)
        rig.ready()
        try:
            return measure(rig.ports, loops, orders, window)
        finally:
            rig.close(False)

    def two(store, *what):
        rig = Rig(build, store, proxies=False)
        try:
            return measure(rig.client_ports(), *what)
        finally:
            rig.close(False)

    ways = {
        "one machine": lambda: one(1000, 500_000, 512),
        "two, in memory": lambda: two("memory", 1000, 500_000, 512),
        "two, on disk": lambda: two("disk", 200, 100_000, 512),
        "two, on disk, 16384 orders on their way": lambda: two("disk", 100, 300_000, 8192),
    }
    found = {name: [] for name in ways}
    for n in range(rounds):
        for name in list(ways)[n % len(ways) :] + list(ways)[: n % len(ways)]:
            found[name].append(ways[name]())
            print(name, [round(x) for x in found[name][-1]], flush=True)
    for name, runs in found.items():
        print(name)
        for what, values in zip(
            ("order to report p50, us", "p99, us", "commands a second"), zip(*runs, strict=True), strict=True
        ):
            print(f"  {what}: {statistics.median(values):,.0f} [{min(values):,.0f} to {max(values):,.0f}]")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--kills", type=int, default=100)
    parser.add_argument("--store", choices=["disk", "memory"], default="disk")
    parser.add_argument("--build", type=Path, default=venue.BUILD)
    parser.add_argument("--rounds", type=int, default=5, help="for speed")
    parser.add_argument("--keep", action="store_true", help="keep each run's files")
    options = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))
    if options.tests == ["speed"]:
        speed(options.rounds, options.build)
        sys.exit()
    failed = False
    for name in options.tests or TESTS:
        if name == "power" and sys.platform != "darwin":
            print(json.dumps({"test": name, "skipped": "only macOS can tell what was synced"}), flush=True)
            continue
        rig = Rig(watched(options.build) if name == "power" else options.build, STORE.get(name, options.store))
        more = {"times": options.kills} if name == "kill" else {}
        try:
            result = TESTS[name](rig, random.Random(options.seed), **more)
            print(json.dumps({"test": name, "passed": True, **result}), flush=True)
            rig.close(options.keep)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
            rig.close(True)
    sys.exit(failed)
