"""Attacks on the real programs of the exchange on two machines. Each test here fails on 252a014.

    python3 tests/attack_safe_real.py                every attack
    python3 tests/attack_safe_real.py crowd          the ones you name

crowd         60 traders, disk mode, the leader is killed. All of them must be trading again
              after two seconds. The machine takes in one new connection for each disk sync, so
              a trader who gives up after 50 ms finds himself at the end of the line again.
join          The same without any fault: 250 traders start at one moment.
second_start  A second start with --store memory is refused, because the machine is running
              with --store disk. After the next restart of both machines the exchange must
              still have its log. It throws both journals away.
full          The pair's memory is full. A trader can still hear its old reports. After a
              takeover that must still be so. The new leader can not write its session mark.
swapped       Each machine is started with the folder of the other one. It must refuse. It leads,
              and all that was told since the other machine died is gone.
"""

import subprocess
import sys
import time

from attack_safe_real_rig import KILL, Rig, raise_file_limit


def crowd(rig):
    rig.begin()
    traders = [rig.crowd.add(who, 1000 + who, window=4) for who in range(1, 61)]
    rig.wait("everybody to trade", lambda: all(t.told for t in traders), 60)
    rig.crowd.run(1)
    old = max(rig.crowd.sessions)
    rig.signal(rig.leader(), KILL)
    back = lambda: [t for t in traders if t.told[-1][6] > old]  # noqa: E731
    began = time.monotonic()
    rig.crowd.run(20, back)
    first = time.monotonic() - began
    rig.crowd.run(2)
    n = len(back())
    assert n == 60, f"the first trader heard news after {first:.2f} s, and 2 s later {60 - n} of 60 still wait"


def join(rig):
    rig.begin()
    traders = [rig.crowd.add(who, 1000 + who, window=4) for who in range(1, 251)]
    rig.crowd.run(10, lambda: all(t.told for t in traders))
    n = sum(not t.told for t in traders)
    assert not n, f"{n} of 250 traders had no answer after 10 s, and nothing is broken"


def second_start(rig):
    rig.begin()
    for who in range(1, 4):
        rig.crowd.add(who, 1000 + who, rate=500)
    rig.crowd.run(0.5)
    for i in range(2):
        out = subprocess.run(rig.command(i, "--store", "memory"), capture_output=True, text=True, timeout=10)
        assert out.returncode == 1, "two programs run in one folder"
    rig.crowd.run(0.5)
    for i in range(3):
        rig.signal(i, KILL)
    known = set(rig.crowd.sessions)
    for i in range(2):
        rig.reboot(i)  # Everything was synced, so nothing is missing from the journals.
    for i in range(3):
        rig.start(i)
    ok = rig.crowd.run(10, lambda: set(rig.crowd.sessions) - known)
    assert ok, f"with --store disk both machines came back blank: {rig.roles()}"
    rig.compare()


def full(rig):
    rig.begin()
    t = rig.crowd.add(1, 1001, window=50)
    rig.wait("the memory to be full", lambda: "does not fit" in rig.say(0) + rig.say(1), 60)

    def hears_again():
        """The same program, which missed its last ten reports: does it get them?"""
        t.base, t.answered = t.base + t.answered, 0
        whole, t.told = len(t.told), t.told[:-10]
        t.move()
        return rig.crowd.run(5, lambda: len(t.told) >= whole)

    t.asked, t.most = [], 0  # It asks for nothing new from here on.
    assert hears_again(), "this must work before the takeover"
    old = rig.leader()
    rig.signal(old, KILL)
    rig.wait("the other machine to lead", lambda: rig.leader() == 1 - old)
    rig.start(old)
    rig.wait("both to agree", rig.whole)
    assert hears_again(), f"the new leader never says a word, not even what is long done: {rig.say(1 - old)[-250:]}"


def swapped(rig):
    rig.begin()
    traders = [rig.crowd.add(who, 1000 + who, rate=300) for who in range(1, 4)]
    rig.crowd.run(0.5)
    other = 1 - rig.leader()
    rig.signal(other, KILL)
    rig.crowd.run(1)  # The leader goes on alone. Only its folder has this second.
    for i in (1 - other, 2):
        rig.signal(i, KILL)
    rig.start(0, dir=rig.dir / "1")
    rig.start(1, dir=rig.dir / "0")
    rig.start(2)
    rig.crowd.run(5, lambda: all(t.over for t in traders))
    stopped = [i for i in range(2) if rig.up[i].poll()]
    assert stopped, f"it goes on without what it told: {[t.over for t in traders]}, {rig.roles()}"


TESTS = {
    "crowd": ("disk", crowd),
    "join": ("disk", join),
    "second_start": ("disk", second_start),
    "full": ("memory", full),
    "swapped": ("disk", swapped),
}

if __name__ == "__main__":
    raise_file_limit()
    failed = 0
    for name in sys.argv[1:] or TESTS:
        store, test = TESTS[name]
        rig = Rig(store, options=["--max-mb", "1"] if name == "full" else [])
        try:
            test(rig)
            print(name, "passed", flush=True)
        except AssertionError as error:
            failed += 1
            print(name, "FAILED:", error, flush=True)
        finally:
            rig.close()
    sys.exit(failed > 0)
