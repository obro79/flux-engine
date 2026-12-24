"""Third review of the pair, on real programs.

    python3 tests/pair_attack3.py [names]

These fail on the code as it is: returns, reader, last_page (returns_fast on a slow disk).
These pass, and notice bugs that no test of pair.py notices: two_clients, torn_twice, bad_client,
long_old_log.
"""

import json
import random
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from array import array

import pair
from pair import KILL, Rig, SlowLine


def over_slow_lines(rig, rate):
    for link, to in (((0, 1), 1), ((1, 0), 0)):
        rig.proxy[link].over = True
        rig.proxy[link] = SlowLine(rig.ports[to], rate)
    for i in range(3):
        rig.signal(i, KILL)
    for i in range(3):
        rig.start(i)
    time.sleep(1)
    rig.wait("the pair to form over the slow line", lambda: not rig.alone())


def load(rig, *options):
    """Runs a load to its end and gives what it measured."""
    rig.begin(*options)
    out, err = rig.load.communicate(timeout=120)
    assert rig.load.returncode == 0, err
    return json.loads(out)["delay_ns"]


def returns(rig, rnd, slow=True, count=2000, size=100_000):
    """A copy was away and comes back. The leader and the witness are well all the time."""
    if slow:
        over_slow_lines(rig, 25_000_000)
    a = rig.leader()
    rig.signal(1 - a, KILL)
    rig.wait("the leader to go on alone", rig.alone)
    time.sleep(0.5)
    load(rig, "--client", 3, "--rate", 100, "--count", count, "--size", size)
    before = load(rig, "--client", 4, "--rate", 50, "--count", 300)
    rig.start(1 - a)
    time.sleep(0.1)
    after = load(rig, "--client", 5, "--rate", 50, "--count", 300)
    facts = {"worst_ms_while_away": before["max"] / 1e6, "worst_ms_after_it_came_back": after["max"] / 1e6}
    facts["leader_changed"] = rig.leader() != a
    print(json.dumps(facts), flush=True)
    assert after["max"] < 1e9, f"a copy that comes back stops the service: {facts}"
    return facts


def returns_fast(rig, rnd):
    return returns(rig, rnd, slow=False, count=1500, size=200_000)


def reader(rig, rnd, count=1500, size=400_000):
    """One reader starts from record 1 and is slow. Like pair_load, it asks again every 50 ms
    while nothing arrives. Nobody else may notice."""
    load(rig, "--client", 3, "--rate", 200, "--count", count, "--size", size)
    rig.wait("the pair to be whole", lambda: not rig.alone())
    newest = lambda: max(term for term, _ in rig.roles().values())  # noqa: E731
    led = [newest()]
    before = load(rig, "--client", 4, "--rate", 1000, "--count", 5000)
    led.append(newest())
    frame = lambda m: struct.pack("<II", len(m), zlib.crc32(m)) + m  # noqa: E731
    over = threading.Event()

    def ask():
        copies = [socket.create_connection(("127.0.0.1", port)) for port in rig.ports[:2]]
        for s in copies:
            s.sendall(frame(struct.pack("<I", 9)))
        while not over.wait(0.05):
            for s in copies:
                s.sendall(frame(struct.pack("<BB6x9Q", 8, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0)))
        for s in copies:
            s.close()

    asking = threading.Thread(target=ask)
    asking.start()
    try:
        after = load(rig, "--client", 5, "--rate", 1000, "--count", 5000)
    finally:
        over.set()
        asking.join()
    facts = {"worst_ms_before": before["max"] / 1e6, "worst_ms_with_a_slow_reader": after["max"] / 1e6}
    facts["p50_ms"] = [before["p50"] / 1e6, after["p50"] / 1e6]
    led.append(newest())
    facts["leader_changes"] = [led[1] - led[0], led[2] - led[1]]
    print(json.dumps(facts), flush=True)
    assert facts["leader_changes"][1] <= facts["leader_changes"][0] + 2 and after["max"] < 10e9, (
        f"a slow reader holds up everyone: {facts}"
    )
    return facts


def last_page(rig, rnd):
    """The test `readers` of pair.py again, but it is the newest record of R that went bad. The
    notes promise a reader at the end of the log every record, once, right."""
    load(rig, "--client", 3, "--rate", 5000, "--count", 5000)
    rig.wait("both logs to catch up", lambda: all(rig.released(i) == 5000 for i in range(2)))
    b = 1 - rig.leader()
    where = rig.dir / str(b)
    program = [rig.build / "pair_reader", where, "5000", where, "6000"]
    follower = subprocess.Popen(program, stdout=subprocess.PIPE, text=True)
    assert follower.stdout.readline() == "at 5000\n"
    for i in range(3):
        rig.signal(i, KILL)
    path = where / "R-00000001.log"
    data = path.read_bytes()
    at = data.rfind(b"4999", 0, len(data.rstrip(b"\0")))  # Each payload ends with its number.
    with path.open("r+b") as f:
        f.seek(at - 220)  # Its header too.
        f.write(b"?" * 224)
    rig.start(b)
    rig.wait("the damage to be reported", lambda: "released log R was wrong" in rig.log(9999))
    time.sleep(0.3)  # The other two machines take a moment longer.
    rig.start(1 - b)
    rig.start(2)
    load(rig, "--client", 4, "--rate", 5000, "--count", 1000)
    said = follower.communicate(timeout=70)[0]
    again = subprocess.run(program, capture_output=True, text=True).stdout.splitlines()[-1]
    print(json.dumps({"reader": said, "a new reader": again}), flush=True)
    assert said.startswith("read 6000 records"), f"the reader at the end stopped: {said}"
    return {}


def two_clients(rig, rnd, times=6):
    """`split` with two clients. A leader that is cut off takes records that are dropped later,
    and with two clients the new leader puts others in their place. None may ever be in R.
    (With one client they are the same records again, so `split` cannot tell.)"""
    ports = f"{rig.ports[0]},{rig.ports[1]}"
    program = [rig.build / "pair_load", "--ports", ports, "--rate", "3000", "--count", "45000"]
    both = [
        subprocess.Popen([*program, "--client", str(c), "--digest", rig.dir / f"digest{c}"], stdout=subprocess.DEVNULL)
        for c in (3, 4)
    ]
    for _ in range(times):
        time.sleep(rnd.uniform(0.1, 0.5))
        old = rig.leader()
        for link, proxy in rig.proxy.items():
            if old in link:
                proxy.mode = "close"
        rig.wait("a takeover", lambda o=old: rig.leader() == 1 - o)
        time.sleep(rnd.uniform(0, 0.6))
        rig.heal()
        rig.wait("the pair to form again", lambda: not rig.alone())
    for p in both:
        assert p.wait(120) == 0, "a load failed"
    rig.wait("both logs to catch up", lambda: all(rig.released(i) == 90_000 for i in range(2)))
    told = max((array("I", (rig.dir / f"digest{c}").read_bytes()) for c in (3, 4)), key=len)
    for i in range(2):
        for record, want in zip(pair.reference.records(rig.dir / str(i), "R"), told, strict=False):
            assert pair.checksum(record) == want, f"R on machine {i} has a record {record[0]} that was never released"
    return {}


def torn_twice(rig, rnd):
    """After a power cut left a bad end, the copy starts. It must also start the next time."""
    load(rig, "--client", 3, "--rate", 5000, "--count", 2000)
    b = 1 - rig.leader()
    rig.signal(b, KILL)
    with (rig.dir / str(b) / "journal").open("ab") as f:
        f.write(b"\0" * 700 + b"later part of the same write" * 20)
    rig.start(b)
    rig.wait("the bad end to be cut", lambda: "cut a bad end" in rig.log(9999))
    rig.wait("the pair to form again", lambda: not rig.alone())
    load(rig, "--client", 4, "--rate", 5000, "--count", 2000)
    rig.signal(b, KILL)
    rig.start(b)
    time.sleep(1)
    assert rig.up[b].poll() is None, f"it does not start a second time: {rig.log(200)}"
    rig.wait("its log to be whole", lambda: rig.released(b) == 4000)
    return {}


def bad_client(rig, rnd):
    """A client sends a record too short to be one of a log. Nobody may store it."""
    for i in range(2):
        with socket.create_connection(("127.0.0.1", rig.ports[i])) as s:
            m = struct.pack("<BB6x9Q", 7, *[0] * 10) + struct.pack("<QQII", 0, 1, 0, 4) + b"oops"
            for part in (struct.pack("<I", 7), m):
                s.sendall(struct.pack("<II", len(part), zlib.crc32(part)) + part)
            time.sleep(0.5)
    load(rig, "--client", 3, "--rate", 5000, "--count", 2000)
    assert rig.log(9999).count("not made of whole log records") == 2, rig.log()
    rig.wait("both logs to catch up", lambda: all(rig.released(i) == 2000 for i in range(2)))
    return {}


def long_old_log(rig, rnd):
    """`old_files`, but the old pair's R has several files, and the new pair writes only one."""
    load(rig, "--client", 3, "--rate", 5000, "--count", 6000, "--size", 3000)
    rig.wait("both logs to catch up", lambda: all(rig.released(i) == 6000 for i in range(2)))
    for i in range(3):
        rig.signal(i, KILL)
        (rig.dir / str(i) / "journal").unlink()
    for i in range(3):
        rig.start(i, new=True)
    rig.wait("the new pair to form", lambda: rig.log(9999).count("with 0 records") == 6 and not rig.alone())
    load(rig, "--client", 4, "--rate", 5000, "--count", 1000)
    rig.wait("both logs to catch up", lambda: all(rig.released(i) == 1000 for i in range(2)))
    used = sorted(p.name for p in (rig.dir / "0").glob("R-*.log") if any(p.read_bytes()[:8]))
    assert used == ["R-00000001.log"], f"files of the old pair are still in R: {used}"
    return {}


OPTIONS = ["--flush", "os"]  # Not the disk is what is slow here.
TESTS = {"returns": returns, "returns_fast": returns_fast, "reader": reader, "last_page": last_page}
TESTS |= {"two_clients": two_clients, "torn_twice": torn_twice, "bad_client": bad_client}
TESTS |= {"long_old_log": long_old_log}

if __name__ == "__main__":
    failed = False
    for name in sys.argv[1:] or TESTS:
        rig = Rig(options=OPTIONS)
        try:
            print(json.dumps({"test": name, "passed": True, **TESTS[name](rig, random.Random(1))}), flush=True)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
        rig.close(False)
    sys.exit(failed)
