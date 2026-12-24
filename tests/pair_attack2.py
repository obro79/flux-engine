"""Second attack on the pair. Every test here but `unguarded` fails on b07fc43, on purpose.

    python3 tests/pair_attack2.py [slow_link old_r reader_past_hole lost_end cut_witness flood unguarded] [--seed N]

It uses the rig of pair.py: real programs, real files, only 127.0.0.1.
"""

import argparse
import json
import random
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import reference
from pair import BUILD, KILL, Rig, free_ports


class SlowLink(threading.Thread):
    """Carries bytes from one node to one other at no more than `rate` bytes a second."""

    def __init__(self, target, rate):
        super().__init__(daemon=True)
        self.server = socket.create_server(("127.0.0.1", 0))
        self.port, self.target, self.rate = self.server.getsockname()[1], target, rate
        self.mode, self.over, self.connections, self.carried = "open", False, 0, 0
        self.line, self.free_at = threading.Lock(), 0.0  # One line, shared by every connection over it.
        self.start()

    def run(self):
        self.server.settimeout(0.1)
        while not self.over:
            try:
                a = self.server.accept()[0]
            except OSError:
                continue
            self.connections += 1
            threading.Thread(target=self.carry, args=(a,), daemon=True).start()

    def carry(self, a):
        a.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 16)
        try:
            with a, socket.create_connection(("127.0.0.1", self.target), 1) as b:
                while not self.over and (data := a.recv(1 << 15)):
                    with self.line:
                        self.free_at = max(self.free_at, time.monotonic()) + len(data) / self.rate
                        arrives = self.free_at
                    time.sleep(max(0.0, arrives - time.monotonic()))
                    b.sendall(data)
                    self.carried += len(data)
        except OSError:
            pass


def slow_link(rig, rnd, rate=12_500_000, size=30_000_000):
    """The two copies are joined by a 100 Mbit/s line. A record of 30 MB arrives,
    less than half of what is promised to fit. It needs 2.4 seconds on the line, and the
    leader hangs up on a partner that is silent for 1 second, so it starts again for ever."""
    a = rig.leader()
    b = 1 - a
    slow = SlowLink(rig.ports[b], rate)
    rig.proxy[a, b].over = True
    # Nodes were given the proxy's port, so start both copies again with the slow line between them.
    for i in range(3):
        rig.signal(i, KILL)
    rig.proxy[a, b] = slow
    for i in range(3):
        rig.start(i)
    seen = len(rig.log(99999))
    rig.wait("the pair to form over the slow line", lambda: rig.leader() is not None and not rig.alone(), 10)
    if rig.leader() != a:  # Make the slow direction the one that carries records.
        rig.signal(b, KILL)
        rig.wait("a takeover", lambda: rig.leader() == a)
        rig.start(b)
        rig.wait("the pair to form", lambda: not rig.alone())
    before, carried = slow.connections, slow.carried
    rig.begin("--rate", 100, "--count", 1, "--size", size)
    out, err = rig.load.communicate(timeout=60)
    assert rig.load.returncode == 0 and rig.leader() == a, f"the story needs the record released by the leader: {err}"
    time.sleep(30)
    whole = not rig.alone()
    facts = {"seconds": 30, "needed_seconds": size / rate, "connections": slow.connections - before, "megabytes_sent": round((slow.carried - carried) / 1e6, 1)}
    count = [sum(1 for _ in reference.records(rig.dir / str(i), "R")) for i in range(2)]
    assert whole and count == [1, 1], f"30 s later the second copy still lacks the record: {facts}, records in R {count}, leader says {rig.roles()[a][1]!r}"
    return facts


def old_r(rig, rnd):
    """The program says of a lost witness: "Stop all three, check that both copies agree, and
    start a new pair". --new refuses an old journal, so the journals are deleted. R is still there."""
    rig.begin("--rate", 5000, "--count", 5000)
    rig.load.communicate(timeout=60)
    time.sleep(0.5)
    for i in range(3):
        rig.signal(i, KILL)
        (rig.dir / str(i) / "journal").unlink()
    for i in range(3):
        rig.start(i, new=True)
    rig.wait("the new pair to form", lambda: rig.log(9999).count("with 0 records") >= 6 and not rig.alone())
    # 8,000 records of another size. pair_load checks what the clients get.
    rig.begin("--rate", 5000, "--count", 8000, "--size", 77)
    out, err = rig.load.communicate(timeout=60)
    assert rig.load.returncode == 0, err
    time.sleep(1)
    given = list(memoryview((rig.dir / "digest").read_bytes()).cast("I"))
    wrong = [0, 0]
    for i in range(2):
        for (_, _, _, src, *_, payload), want in zip(reference.records(rig.dir / str(i), "R"), given):
            wrong[i] += zlib.crc32(payload, zlib.crc32(src.to_bytes(8, "little"))) != want
    assert wrong == [0, 0], f"of {len(given)} released records, R has a different one under {wrong} numbers, and nothing was printed: {rig.log(200)}"


def reader_past_hole(rig, rnd):
    """Somebody follows R on one machine and has read all of it. The pair program there restarts
    and finds a bad page in an older file. Does the reader still get what comes next?"""
    rig.begin("--rate", 20000, "--count", 20000 * 8)
    time.sleep(2)
    b = 1 - rig.leader()
    where = rig.dir / str(b)
    source = rig.dir / "tail.cpp"
    source.write_text(TAIL)
    subprocess.run(["c++", "-std=c++20", "-O2", "-march=native", "-I", Path(__file__).parent.parent / "src", source, "-o", rig.dir / "tail"], check=True)
    tail = subprocess.Popen([rig.dir / "tail", where, "160000", "20"], stdout=subprocess.PIPE, text=True)
    try:
        time.sleep(1)
        rig.signal(b, KILL)
        files = sorted(p for p in where.glob("R-*.log") if any(p.read_bytes()[:8]))
        with files[-2].open("r+b") as f:
            f.seek(files[-2].stat().st_size // 2 & ~4095)
            f.write(bytes(4096))
        rig.start(b)
        rig.wait("the damage to be reported", lambda: "released log R has" in rig.log(9999))
        out, err = rig.load.communicate(timeout=60)
        assert rig.load.returncode == 0, err
        said = tail.communicate(timeout=60)[0].strip()
    finally:
        if tail.poll() is None:
            tail.kill()
            tail.wait()
    on_disk = sum(1 for _ in reference.records(where, "R"))
    assert said == "160000", f"R on that machine has {on_disk} records, but the reader said: {said}"


TAIL = """
#include "log.hpp"
using namespace flux;
int main(int, char** a) {
  LogReader r(a[1], 'R');
  Rec rec;
  const char* p;
  i64 end = now_ns() + std::stoll(a[3]) * 1'000'000'000;
  try {
    while (r.seq() < std::stoull(a[2]) && now_ns() < end)
      if (!r.next(rec, p)) usleep(200);
    printf("%llu\\n", (unsigned long long)r.seq());
  } catch (const std::exception& e) { printf("stopped after %llu: %s\\n", (unsigned long long)r.seq(), e.what()); }
}
"""


def lost_end(rig, rnd):
    """The last 512 bytes of the witness's journal go bad after they were synced. The mark that says
    "this was synced" is in the same sector, so the program says the disk never confirmed them."""
    rig.begin("--rate", 5000, "--count", 5000 * 20)
    rig.wait("the first records", lambda: rig.leader() is not None)
    a, w = rig.leader(), 2
    b = 1 - a
    journal = rig.dir / "2" / "journal"
    while True:  # Until the last sector holds the whole note "only A", and is not the only one.
        rig.signal(b, KILL)
        rig.wait("the leader to go on alone", rig.alone)
        time.sleep(0.3)
        size = journal.stat().st_size
        if size > 512 and size % 512 > 100:
            break
        rig.start(b)
        rig.wait("the pair to form again", lambda: not rig.alone())
    time.sleep(1)  # A leads alone, and releases.
    assert rig.leader() == a
    rig.signal(a, KILL)
    rig.signal(w, KILL)
    data = bytearray(journal.read_bytes())
    lost = len(data) % 512
    data[-lost:] = bytes(lost)
    journal.write_bytes(data)
    rig.start(w)
    rig.start(b)
    time.sleep(2)
    said = [x for x in (rig.dir / "stderr2").read_text().splitlines() if "torn" in x or "damaged" in x]
    assert rig.leader() != b, f"synced bytes were lost, the witness only said {said}, and copy {b} took over without what copy {a} had released alone"


def cut_witness(rig, rnd):
    """Only the witness is cut off. The two copies go on. What does the witness say?"""
    rig.begin("--rate", 5000, "--count", 5000 * 5)
    time.sleep(0.5)
    for link, proxy in rig.proxy.items():
        if 2 in link:
            proxy.mode = "close"
    time.sleep(2.5)
    said = (rig.dir / "stderr2").read_text().splitlines()[-1]
    out, err = rig.load.communicate(timeout=60)
    assert rig.load.returncode == 0, err
    result = json.loads(out)
    assert "service is down" not in said, f"{result['back']} records came back, the longest pause was {max([g['ms'] for g in result['gaps']], default=0)} ms, and the witness said: {said}"


def flood(rig, rnd, seconds=5):
    """Two clients each send a record that is refused. "The same line repeats at most every 10 seconds"."""
    loads = []
    for client in (8, 9):
        rig.begin("--client", client, "--rate", 100, "--count", 1, "--size", 67_108_864, "--give-up-s", seconds)
        loads.append(rig.load)
    for load in loads:
        load.communicate()
    lines = [x for i in range(2) for x in (rig.dir / f"stderr{i}").read_text().splitlines() if "refused" in x]
    each = {x: lines.count(x) for x in set(lines)}
    assert max(each.values()) <= 1 + seconds // 10 + 1, f"in {seconds} s: {each}"


def unguarded(rig, rnd):
    """Passes on b07fc43. These work today, but pair.py stays green when any of them is broken."""
    words = lambda i: rig.roles()[i][1]  # noqa: E731
    with socket.create_connection(("127.0.0.1", rig.ports[0])) as s:
        s.sendall(struct.pack("<III", 4, zlib.crc32(struct.pack("<I", 7)), 7) + struct.pack("<II", 5, 1) + b"wrong")
        rig.wait("a wrong checksum to be refused", lambda: "node 7: wrong checksum" in rig.log(9999), 5)

    def run(i, *more):
        at = ["--listen", "127.0.0.1:0", "--peers", ",".join(["127.0.0.1:1"] * 3)]
        p = subprocess.Popen([rig.build / "pair", "--id", str(i), "--dir", rig.dir / str(i), *at, *more], stderr=subprocess.PIPE, text=True)
        try:
            return p.communicate(timeout=3)[1]
        except subprocess.TimeoutExpired:
            p.kill()
            return "it runs: " + p.communicate()[1]

    said = run(0)
    assert "journal" in said and "it runs" not in said, f"a second program took the same journal: {said}"
    a = rig.leader()
    b = 1 - a
    rig.signal(2, KILL)
    rig.signal(b, KILL)
    shutil.rmtree(rig.dir / str(b))
    rig.start(b, rejoin=True)
    rig.wait("BLANK DISK", lambda: b in rig.roles() and "BLANK DISK" in words(b), 5)
    rig.wait("RELEASING NOTHING", lambda: "RELEASING NOTHING" in words(a), 5)
    shutil.rmtree(rig.dir / "2")
    said = run(2, "--rejoin", "yes")
    assert "may not vote again" in said, f"a witness without its votes was let in: {said}"


TESTS = {"unguarded": unguarded, "slow_link": slow_link, "old_r": old_r, "reader_past_hole": reader_past_hole, "lost_end": lost_end, "cut_witness": cut_witness, "flood": flood}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*")
    parser.add_argument("--seed", type=int, default=1)
    options = parser.parse_args()
    failed = 0
    for name in options.tests or TESTS:
        rig = Rig(build=BUILD)
        try:
            print(json.dumps({"test": name, "passed": True, **(TESTS[name](rig, random.Random(options.seed)) or {})}), flush=True)
        except Exception as error:
            failed += 1
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
        finally:
            rig.close(False)
    sys.exit(failed)
