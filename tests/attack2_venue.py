"""Second round of attacks on the exchange. Each says what is claimed and fails if it is not so.
`burst` passes. Its fault shows for certain in tests/attack2_door.cpp and only now and then here.

    python3 tests/attack2_venue.py              every attack
    python3 tests/attack2_venue.py burst        the ones you name
"""

import resource
import shutil
import signal
import statistics
import subprocess
import sys
import time

from venue import BUILD, CHANGE, LIMIT, PACKET, Rig, answers, call, command, question, read


def burst(rig):
    """A trader sends many commands at once and nobody else is active. They should be answered as fast as
    the exchange can work, not when the next heartbeat happens to wake it."""
    rig.ready()
    s, number, took = call(rig.port, 1), 0, {}
    for size in (100, 1300, 100, 1300):
        for _ in range(100):
            data = b"".join(command(LIMIT, number + i + 1, 1, price=5000 + i % 1000) for i in range(size))
            t = time.time()
            s.sendall(data)
            answers(s, size)
            took.setdefault(size, []).append((time.time() - t) * 1000)
            number += size
            time.sleep(0.002)
    show = {n: [round(x, 2) for x in (statistics.median(v), statistics.quantiles(v, n=10)[8], max(v))] for n, v in took.items()}
    print("  ms to answer n commands [p50, p90, worst]:", show)
    slow = statistics.quantiles(took[1300], n=10)[8]
    assert slow < 4, f"1,300 commands took {slow:.1f} ms at p90"


def zombie(rig, hang=6.5):
    """A program hangs, a new one takes its place, the old one wakes up. The old one must stop and the new one go on."""
    rig.ready()
    old = rig.run("venue_client", "--role", "move", "--trader", 1, "--rate", 100, stdout=subprocess.DEVNULL)
    time.sleep(1)
    old.send_signal(signal.SIGSTOP)
    new = rig.run("venue_client", "--role", "move", "--trader", 1, "--rate", 100, stdout=subprocess.DEVNULL)
    time.sleep(hang)
    assert new.poll() is None, "the new one never got going"
    old.send_signal(signal.SIGCONT)
    time.sleep(1.5)
    state = {"old": old.poll(), "new": new.poll()}
    for p in (old, new):
        if p.poll() is None:
            p.kill()
            p.wait()
    print(f"  hung {hang} s, exit codes 1.5 s after it woke:", state, rig.log().strip().splitlines()[1:])
    assert state["old"] == 1 and state["new"] is None, "the old program stopped its replacement"


def power(rig):
    """The machine loses power. The notes say this can cost about --sync-ms (1 second) of commands."""
    rig.kill()  # Use the build that writes down what was synced.
    rig.close(False)
    made = subprocess.run(
        ["c++", "-std=c++20", "-pthread", "-march=native", "-O1", "-include", "tests/attack2_syncs.h", "src/venue.cpp", "-o", BUILD / "attack2_synced"],
        cwd=BUILD.parent, capture_output=True, text=True)
    assert made.returncode == 0, made.stderr
    rig.__init__(BUILD)
    rig.kill()
    shutil.rmtree(rig.dir / "log", ignore_errors=True)
    log = rig.dir / "log"

    def start():
        rig.venue = rig.run("attack2_synced", "--dir", log, "--file-mb", 1)
        rig.ready()

    start()
    s, number, sent = call(rig.port, 1), 0, []

    def say(n):
        nonlocal number
        s.sendall(b"".join(command(LIMIT, number + i + 1, 1) for i in range(n)))
        answers(s, n)
        number += n
        sent.append((time.time(), number))

    for _ in range(12):  # A little more than one file holds.
        say(1000)
    while time.time() - sent[0][0] < 6:
        say(1)
        time.sleep(0.02)
    rig.kill()
    cut = time.time()
    kept = []
    for f in sorted(log.glob("V-*.log")):
        data, safe = bytearray(f.read_bytes()), bytearray(f.stat().st_size)
        marks = f.with_name(f.name + ".synced")
        ranges = [tuple(map(int, x.split())) for x in marks.read_text().splitlines()] if marks.exists() else []
        for a, b in ranges:
            safe[a:b] = data[a:b]
        kept.append((f.name, sum(b != 0 for b in data[::96]), sum(b != 0 for b in safe[::96])))
        f.write_bytes(safe)
        marks.unlink(missing_ok=True)
    print("  records written and records synced in each file, about:", [k for k in kept if k[1]])
    print("  answered in the last 2 s before the cut:", number - max(n for t, n in sent if t < cut - 2))
    try:
        start()
    except AssertionError as e:
        raise AssertionError(f"after the power cut the exchange will not start: {str(e).splitlines()[-1]}") from None
    time.sleep(0.5)
    rig.kill()
    rig.audit()
    have = len(rig.commands[1])
    assert have >= max(n for t, n in sent if t < cut - 2.5), f"only {have} of {number} commands are left"


def queue(rig, levels=60_000, bad=500):
    """The flood again, but the polite client connects after the rude ones. In tests/venue.py it was there first,
    and turns go round in the order people came."""
    rig.ready()
    s = call(rig.port, 1)
    for at in range(0, levels, 1000):
        s.sendall(b"".join(command(LIMIT, at + i + 1, 1, price=1 + at + i) for i in range(1000)))
        answers(s, 1000)
    first = call(rig.ports[3])
    rude = [call(rig.ports[3], buffer=8192) for _ in range(bad)]
    polite = call(rig.ports[3])
    for b in rude:  # One question each, no more. None reads the answer.
        b.sendall(question(4))

    def ask(who):
        t = time.time()
        who.settimeout(60)
        who.sendall(question(4))
        try:
            read(who, PACKET.size + levels * CHANGE.size)
        except (AssertionError, ConnectionError):
            return f"cut off after {time.time() - t:.1f} s"
        return round(time.time() - t, 2)

    waits = ask(polite), ask(first)
    print(f"  {bad} rude clients, {levels} prices. Seconds for the one who came last, then the one who came first:", waits)
    assert waits[0] not in (None,) and not isinstance(waits[0], str) and waits[0] < 1, f"a polite client waited: {waits[0]}"


SPAM = """
import select, socket, sys, time
sys.path.insert(0, sys.argv[1])
from venue import LIMIT, call, command
line = [call(int(sys.argv[2])) for _ in range(int(sys.argv[3]))]
text, at = command(LIMIT, 1, 0) * 1300, {s: 0 for s in line}
for s in line:
    s.setblocking(False)
print("ready", flush=True)
end = time.time() + 5
while time.time() < end:
    for s in select.select([], line, [], 0.01)[1]:
        at[s] = (at[s] + s.send(text[at[s] :])) % len(text)
"""


def spam(rig, count=500):
    """Notes: a hostile client 'can waste only its own turn'. These never log in. They send commands from trader 0,
    which get no answer, and a turn is taken for every connection before the honest trader's comes round again."""
    rig.ready()
    s, number, middle = call(rig.port, 1), 0, []
    resource.setrlimit(resource.RLIMIT_NOFILE, (1000, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))  # select() takes no more.
    for bad in (0, count):
        if bad:
            p = subprocess.Popen([sys.executable, "-c", SPAM, str(BUILD.parent / "tests"), str(rig.port), str(bad)], stdout=subprocess.PIPE)
            p.stdout.readline()
        took, end = [], time.time() + 3
        while time.time() < end:
            number += 1
            t = time.time()
            s.sendall(command(LIMIT, number, 1))
            answers(s, 1)
            took.append((time.time() - t) * 1000)
        middle.append(round(statistics.median(took), 2))
        print(f"  {bad} connections sending nonsense: p50 {middle[-1]} ms, worst {max(took):.1f}")
    p.wait()
    assert middle[1] < 5, f"a trader's orders took {middle[1]} ms instead of {middle[0]}"


ATTACKS = {"spam": spam, "queue": queue, "burst": burst, "zombie": zombie, "power": power}
if __name__ == "__main__":
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))
    failed = False
    for name in sys.argv[1:] or ATTACKS:
        rig = Rig(BUILD)
        try:
            ATTACKS[name](rig)
            print("ok  ", name)
        except AssertionError as error:
            failed = True
            print("FAIL", name, "-", error)
        rig.close(False)
    sys.exit(failed)
