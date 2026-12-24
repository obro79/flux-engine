"""Attacks on the running exchange. Each fails while the fault it names is there.

python3 tests/attack_venue.py [crowd begin flood sweep]
"""

import resource
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib

from venue import ACCEPTED, BUILD, COMMAND, LIMIT, LOGIN, MAGIC, MARKET, REPORT, WELCOME, Report, Rig

PACKET = struct.Struct("<IIQqqQqqB3sI")
assert PACKET.size == 64
ASK_RANGE, ASK_SNAPSHOT = 3, 4


def pack(act, number, who, price=5000, qty=1, side=0):
    return COMMAND.pack(0, number, 0, price, qty, who, act, side, MAGIC)


def question(kind, first=0, count=0, session=0):
    h = [0x31544B50, count, first, session, 0, 0, 1, 0, kind, b"\0\0\0", 0]
    h[-1] = zlib.crc32(PACKET.pack(*h))
    return PACKET.pack(*h)


def call(port, who=0):
    s = socket.create_connection(("127.0.0.1", port), 5)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    if who:
        s.sendall(pack(LOGIN, 0, who))
        assert hear(s).what == WELCOME
    return s


def hear(s):
    return Report._make(REPORT.unpack(s.recv(REPORT.size, socket.MSG_WAITALL)))


def drain(s, commands):
    """Reads until this many commands were answered."""
    data = b""
    while commands:
        data += s.recv(1 << 20)
        whole = len(data) // REPORT.size * REPORT.size
        commands -= sum(1 for r in REPORT.iter_unpack(data[:whole]) if r[3])
        data = data[whole:]


def crowd(rig):
    """The exchange claims 255 traders. macOS gives a program 256 open files unless told otherwise."""
    rig.ready()
    trader = call(rig.port, 1)
    others = []
    try:
        for _ in range(255):
            others.append(call(rig.port))
    except OSError as e:
        print(f"  connection {len(others) + 2}: {e}")
    print(f"  {len(others) + 1} connections open")
    began = time.time()
    n = 0
    while time.time() - began < 8:
        assert rig.venue.poll() is None, f"the exchange died {time.time() - began:.1f} s after the crowd came: {rig.log().splitlines()[-1]}"
        n += 1
        trader.sendall(pack(LIMIT, n, 1))
        try:
            assert hear(trader).what == ACCEPTED
        except (struct.error, ConnectionError):
            pass
        time.sleep(0.05)


def begin(rig):
    """Act 7 is the exchange's own mark for a new session."""
    rig.ready()
    s = call(rig.port, 1)
    s.settimeout(1)
    for _ in range(1000):
        s.sendall(pack(7, 1, 1))
    answers = 0
    try:
        while hear(s):
            answers += 1
    except TimeoutError:
        pass
    rig.kill()
    rig.audit()
    forged = sum(c[1] == 1 and c[6] == 7 for c in rig.commands[1])
    print(f"  command 1 sent 1000 times: {forged} written to the log, {answers} answers")
    assert forged <= 1 and answers == 1000, "one command was taken many times and never answered"


def flood(rig, levels=20_000, asks=1000):
    """One client asks for 1000 snapshots at once and reads none."""
    rig.ready()
    s = call(rig.port, 1)
    for at in range(0, levels, 1000):
        s.sendall(b"".join(pack(LIMIT, at + i + 1, 1, price=1 + at + i) for i in range(1000)))
        drain(s, 1000)
    memory = lambda: int(subprocess.check_output(["ps", "-o", "rss=", "-p", str(rig.venue.pid)])) // 1024  # noqa: E731
    polite = call(rig.ports[3])

    def ask():
        t = time.time()
        polite.sendall(question(ASK_SNAPSHOT))
        left = PACKET.size + levels * 32
        while left:
            left -= len(polite.recv(min(left, 1 << 20)))
        return (time.time() - t) * 1000

    quiet, before = min(ask() for _ in range(5)), memory()
    bad = call(rig.ports[3])
    bad.sendall(question(ASK_SNAPSHOT) * asks)
    peak, stop = [0], False

    def look():
        while not stop:
            peak[0] = max(peak[0], memory())

    looker = threading.Thread(target=look)
    looker.start()
    time.sleep(0.02)
    slow = ask()
    stop = True
    looker.join()
    print(f"  64,000 bytes of questions: memory {before} -> {peak[0]} MB, a polite client's snapshot {quiet:.1f} -> {slow:.0f} ms")
    assert peak[0] - before < 200, "one client's unread answers passed the 64 MB limit"


def sweep(rig, orders=500_000):
    """One order trades with every waiting order. How long does everyone else wait?"""
    rig.ready()
    s, taker, other = call(rig.port, 1), call(rig.port, 2), call(rig.port, 3)
    for at in range(0, orders, 1000):
        s.sendall(b"".join(pack(LIMIT, at + i + 1, 1, price=5000 + i, side=1) for i in range(1000)))
        drain(s, 1000)
    worst = {"before": 0.0, "after": 0.0}
    n = 0
    for when in worst:
        if when == "after":
            taker.sendall(pack(MARKET, 1, 2, qty=orders))
            time.sleep(0.002)
        for _ in range(300):
            n += 1
            t = time.time()
            other.sendall(pack(LIMIT, n, 3, price=1))
            assert hear(other).what == ACCEPTED
            worst[when] = max(worst[when], (time.time() - t) * 1000)
    print(f"  slowest answer to another trader: {worst['before']:.1f} ms before, {worst['after']:.0f} ms behind one large order")
    assert worst["after"] < 20 + worst["before"], "one order held up everyone"


TESTS = {"crowd": crowd, "begin": begin, "flood": flood, "sweep": sweep}
if __name__ == "__main__":
    failed = False
    for name in sys.argv[1:] or TESTS:
        limits = resource.getrlimit(resource.RLIMIT_NOFILE)
        if name == "crowd":  # What a program started from the desktop gets.
            resource.setrlimit(resource.RLIMIT_NOFILE, (256, limits[1]))
        rig = Rig(BUILD)
        resource.setrlimit(resource.RLIMIT_NOFILE, limits)
        try:
            TESTS[name](rig)
            print(f"ok   {name}")
        except Exception as e:
            failed = True
            print(f"FAIL {name}: {type(e).__name__}: {e}")
        rig.close(False)
    sys.exit(failed)
