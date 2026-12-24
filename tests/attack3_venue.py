"""Third review of the exchange: honest clients that it hurts.

python3 tests/attack3_venue.py [BUILD_DIR/] [NAME ...]
All four fail on 8a385ea. On 75d426e, maker and follower pass.
"""

import json
import random
import resource
import signal
import socket
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

from venue import BUILD, IOC, LIMIT, LOGIN, REPORT, Rig, answers, call, command, question


def build_helper(rig, name):
    out = rig.dir / name
    subprocess.run(
        ["c++", "-std=c++20", "-pthread", "-march=native", "-O2", "-Isrc", f"tests/{name}.cpp", "-o", out],
        cwd=BUILD.parent,
        check=True,
    )
    return out


def maker(rig):
    """One large order waits and is filled twice a second. Its owner reads every fill at once and has nothing
    else to say. The Door says "Honest clients speak every second", so it must not be cut off as silent."""
    rig.ready()
    program = build_helper(rig, "attack3_maker")
    taker = call(rig.port, 2)
    p = subprocess.Popen([str(x) for x in (program, rig.port, 1, 14)], stdout=subprocess.PIPE, text=True)
    for number in range(1, 29):
        time.sleep(0.5)
        taker.sendall(command(IOC, number, 2, price=5000, qty=1, side=1))
        answers(taker, 1)
    seen = json.loads(p.communicate()[0])
    assert seen["fills"] > 20, seen
    assert seen["connected"] == 1, f"an honest trader was cut off {seen['connected'] - 1} times: {seen}"
    return seen


def history(rig, orders=1_500_000, rate=100_000_000):
    """A trader with a long history starts again with an empty memory and reads it all, without a pause.
    Meanwhile another trader sends one order at a time."""
    rig.ready()
    s = call(rig.port, 1)
    for at in range(0, orders, 1000):
        s.sendall(b"".join(command(LIMIT, at + i, 1, price=0) for i in range(1, 1001)))
        answers(s, 1000)
    other, number, took = call(rig.port, 2), 0, {"alone": [], "during": []}

    def look(when):
        nonlocal number
        number += 1
        t = time.time()
        other.sendall(command(LIMIT, number, 2, price=0))
        answers(other, 1)
        took[when].append((time.time() - t) * 1000)

    end = time.time() + 2
    while time.time() < end:
        look("alone")
    done, seen, connections, last = threading.Event(), 0, 0, None
    result = {}

    def read_all():
        nonlocal seen, connections, last
        began = time.time()
        while seen < orders:
            c = socket.create_connection(("127.0.0.1", rig.port), 5)
            connections += 1
            c.sendall(command(LOGIN, seen, 1, target=last or 0))
            data, start, got = b"", time.time(), 0
            while seen < orders:
                try:
                    more = c.recv(1 << 18)
                except ConnectionError:
                    more = b""
                if not more:
                    break
                got += len(more)
                data += more
                whole = len(data) // REPORT.size * REPORT.size
                for at in range(0, whole, REPORT.size):
                    n = int.from_bytes(data[at : at + 8], "little")
                    if n:
                        assert n == seen + 1, (n, seen)
                        seen = n
                        last = int.from_bytes(data[at + 48 : at + 56], "little")
                data = data[whole:]
                time.sleep(max(0, start + got / rate - time.time()))
            c.close()
        result["seconds"] = round(time.time() - began, 2)
        done.set()

    t = threading.Thread(target=read_all, daemon=True)
    t.start()
    while not done.is_set() and t.is_alive():
        look("during")
    show = {
        k: [round(x, 2) for x in (statistics.median(v), sorted(v)[int(len(v) * 0.99)], max(v))] for k, v in took.items()
    }
    result |= {"connections": connections, "median_p99_worst_ms": show}
    assert connections == 1, f"a trader that never stopped reading was cut off {connections - 1} times: {result}"
    return result


KNOCK = """
import select, socket, sys, time
port, question, many = int(sys.argv[1]), bytes.fromhex(sys.argv[2]), int(sys.argv[3])
def again():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    s.setblocking(False)
    s.connect_ex(("127.0.0.1", port))
    return s
line, asked, count = [again() for _ in range(many)], set(), 0
print("ready", flush=True)
end = time.time() + float(sys.argv[4])
while time.time() < end:
    for i, s in enumerate(line):
        try:
            if s not in asked:
                s.send(question)
                asked.add(s)
                count += 1
            else:
                s.send(question)
        except BlockingIOError:
            pass
        except OSError as e:
            if e.errno in (57, 36, 37, 55):  # Still connecting, or the machine is short of buffers.
                continue
            s.close()
            asked.discard(s)
            line[i] = again()
print(count)
"""


def knock(port, question, many, seconds):
    p = subprocess.Popen(
        [str(x) for x in (sys.executable, "-c", KNOCK, port, question.hex(), many, seconds)],
        stdout=subprocess.PIPE,
        text=True,
    )
    p.stdout.readline()
    return p


def follower(rig, levels=60_000, many=200):
    """Rude clients ask for a snapshot, read nothing, are cut off and come straight back. Is a real price
    follower good in the end?"""

    rig.ready()
    s = call(rig.port, 1)
    for at in range(0, levels, 1000):
        s.sendall(b"".join(command(LIMIT, at + i + 1, 1, price=1 + at + i) for i in range(1000)))
        answers(s, 1000)
    result = {}
    for when in ("alone", "during"):
        if when == "during":
            p = knock(rig.ports[3], question(4), many, 20)
            time.sleep(1)
        began = time.time()
        rig.watch(when, "--until", levels - 1)
        try:
            rig.watchers[when].wait(15)
            result[when] = round(time.time() - began, 2)
        except subprocess.TimeoutExpired:
            result[when] = "not good after 15 s"
    result["snapshots_for_nothing"] = int(p.communicate()[0])
    assert result["during"] != "not good after 15 s", f"a real follower never got its snapshot: {result}"
    return result


def never_logged_in(rig):
    """A program starts while the exchange is down, and hangs before its first login. A new one takes its place
    and trades. Then the old one wakes up. The new one should go on."""
    rig.kill()
    options = ("--role", "move", "--trader", 1, "--rate", 100)
    old = rig.run("venue_client", *options, stdout=subprocess.DEVNULL)
    time.sleep(0.5)
    old.send_signal(signal.SIGSTOP)
    rig.start()
    rig.ready()
    new = rig.run("venue_client", *options, stdout=subprocess.DEVNULL)
    try:
        time.sleep(2)
        assert new.poll() is None, rig.log()
        old.send_signal(signal.SIGCONT)
        time.sleep(2)
        ended = {"old": old.poll(), "new": new.poll()}
        assert ended == {"old": 1, "new": None}, f"how each one ended: {ended}. {rig.log()}"
    finally:
        for p in (old, new):
            p.kill()
            p.wait()
    return {}


ALL = {f.__name__: f for f in (maker, follower, never_logged_in, history)}
if __name__ == "__main__":
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))
    random.seed(1)
    failed = False

    build = Path(sys.argv.pop(1)) if len(sys.argv) > 1 and "/" in sys.argv[1] else BUILD
    for name in sys.argv[1:] or ALL:
        rig = Rig(build)
        try:
            print(json.dumps({"test": name, "passed": True, **ALL[name](rig)}), flush=True)
        except Exception as e:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(e).__name__}: {e}"}), flush=True)
        rig.close(False)
    sys.exit(failed)
