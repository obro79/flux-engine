"""Kills, freezes and disconnects a real pair under load, then checks every record.

    python3 tests/pair.py               every test
    python3 tests/pair.py kill --seed 7 one test, the same faults again
    python3 tests/pair.py big --real DIR  also copy a real recorder's log A
    python3 tests/pair.py measure       delay per record and takeover times

Three real programs run: copies 0 and 1, and the witness 2. Every connection
between them passes through a small proxy here, so any direction can be cut.
pair_load sends the records and fails if a released record is ever missing,
changed, doubled, or released differently by two leaders. At the end the
numbered logs on both machines must match what it was given, byte for byte.
"""

import argparse
import contextlib
import json
import os
import random
import re
import selectors
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from array import array
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import reference

BUILD = Path(__file__).parent.parent / "build"
KILL, STOP, CONT = signal.SIGKILL, signal.SIGSTOP, signal.SIGCONT


def free_ports(n):
    """Not the ones the system hands out: a connection to somebody else could take one meanwhile."""
    held = []
    while len(held) < n:
        s = socket.socket()
        try:
            s.bind(("127.0.0.1", random.SystemRandom().randint(20_000, 32_000)))
            held.append(s)
        except OSError:
            s.close()
    ports = [s.getsockname()[1] for s in held]
    for s in held:
        s.close()
    return ports


def framed(message):
    """As it goes over the line: its length, its checksum, and a checksum of those two."""
    head = struct.pack("<II", len(message), zlib.crc32(message))
    return head + struct.pack("<I", zlib.crc32(head)) + message


def hello(who, version=4, life=0):
    """What everybody says first. Before version 4 nobody said which life of the program it is."""
    return framed(struct.pack("<II", version, who) + (struct.pack("<Q", life) if version > 3 else b""))


class Proxy(threading.Thread):
    """Carries bytes from one node to one other. `hold` keeps connections open
    but moves nothing, like a cut cable, and delivers the old bytes later.
    `close` breaks them, so whatever was on the way is lost. `spoil`, if it is set,
    changes the next bytes that pass, once."""

    def __init__(self, target):
        super().__init__(daemon=True)
        self.server = socket.create_server(("127.0.0.1", 0))
        self.port, self.target = self.server.getsockname()[1], target
        self.mode, self.over, self.spoil = "open", False, None
        self.start()

    def run(self):
        select = selectors.DefaultSelector()
        self.server.setblocking(False)
        select.register(self.server, selectors.EVENT_READ)
        links = {}  # incoming socket -> outgoing socket

        def drop(a):
            select.unregister(a)
            links.pop(a).close()
            a.close()

        while not self.over:
            if self.mode != "open":
                if self.mode == "close":
                    for a in list(links):
                        drop(a)
                    try:  # The system may have taken a connection for us, with bytes in it.
                        self.server.accept()[0].close()
                    except OSError:
                        pass
                time.sleep(0.002)
                continue
            for key, _ in select.select(0.01):
                a = key.fileobj
                try:
                    if a is self.server:
                        a = self.server.accept()[0]
                        a.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                        try:
                            b = socket.create_connection(("127.0.0.1", self.target), 1)
                        except OSError:
                            a.close()
                            continue
                        b.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                        b.settimeout(1)
                        links[a] = b
                        select.register(a, selectors.EVENT_READ)
                    else:
                        data = a.recv(1 << 18)
                        if not data:
                            raise OSError
                        if spoil := self.spoil:
                            self.spoil, data = None, spoil(data)
                        links[a].sendall(data)
                except OSError:
                    if a in links:
                        drop(a)
        for a in list(links):
            drop(a)
        self.server.close()


class SlowLine(threading.Thread):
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
                        # It may catch up on 0.1 s. On a busy computer each short sleep takes too long.
                        self.free_at = max(self.free_at, time.monotonic() - 0.1) + len(data) / self.rate
                        arrives = self.free_at
                    time.sleep(max(0.0, arrives - time.monotonic()))
                    b.sendall(data)
                    self.carried += len(data)
        except OSError:
            pass


class Rig:
    def __init__(self, proxies=True, options=(), build=BUILD):
        self.dir = Path(tempfile.mkdtemp(prefix="flux-pair-"))
        self.build, self.options = build, list(options)
        self.ports = free_ports(3)
        self.proxy = {(i, j): Proxy(self.ports[j]) for i in range(3) for j in range(3) if i != j and proxies}
        self.up, self.load = {}, None
        self.errors = [open(self.dir / f"stderr{i}", "a") for i in range(3)]
        for i in range(3):
            self.start(i, new=True)
        self.wait("the pair to form", lambda: self.leader() is not None and not self.alone())

    def start(self, i, new=False, rejoin=False):
        ports = [self.proxy[i, j].port if (i, j) in self.proxy else self.ports[j] for j in range(3)]
        # What it said in its last life is over, or leader() could name a program that just started.
        self.errors[i].write(f"pair {i}: term 0 starts\n")
        self.errors[i].flush()
        self.up[i] = subprocess.Popen(
            [self.build / "pair", "--id", str(i), "--dir", self.dir / str(i), "--listen", f"127.0.0.1:{self.ports[i]}"]
            + ["--peers", ",".join(f"127.0.0.1:{p}" for p in ports), "--new", "yes" if new else "no", "--file-mb", "4"]
            + ["--rejoin", "yes" if rejoin else "no", *self.options],
            stderr=self.errors[i],
        )  # fmt: skip

    def signal(self, i, number):
        assert self.up[i].poll() is None, f"node {i} died by itself: {self.log()}"
        self.up[i].send_signal(number)
        if number == KILL:
            self.up[i].wait()

    def begin(self, *options):
        ports = f"{self.ports[0]},{self.ports[1]}"
        self.load = subprocess.Popen(
            [self.build / "pair_load", "--ports", ports, "--digest", self.dir / "digest", *map(str, options)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )  # fmt: skip

    def roles(self):
        """The newest role each copy announced: (term, words)."""
        found = {}
        for i in range(2):
            for term, words in re.findall(r": term (\d+) (.*)", (self.dir / f"stderr{i}").read_text()):
                found[i] = (int(term), words)
        return found

    def leader(self):
        """Who leads the newest term, as far as they have said."""
        leading = [(term, i) for i, (term, words) in self.roles().items() if words.startswith("leading")]
        return max(leading)[1] if leading else None

    def led(self):
        """The same, but waits until there is one."""
        self.wait("somebody to lead", lambda: self.leader() is not None)
        return self.leader()

    def alone(self):
        leader = self.leader()
        return leader is None or "both copies agree" not in self.roles()[leader][1]

    def released(self, i):
        """How many records R holds on machine i."""
        return sum(1 for _ in reference.records(self.dir / str(i), "R"))

    def log(self, most=400):
        return " | ".join((self.dir / f"stderr{i}").read_text()[-most:] for i in range(3))

    def wait(self, what, test, seconds=20):
        end = time.monotonic() + seconds
        while not test():
            assert time.monotonic() < end, f"timed out waiting for {what}: {self.log()}"
            time.sleep(0.005)

    def busy(self):
        return self.load.poll() is None

    def heal(self):
        for p in self.proxy.values():
            p.mode = "open"
        for i, p in self.up.items():
            if p.poll() is None:
                p.send_signal(CONT)
            else:
                assert p.returncode == -KILL, f"node {i} died by itself: {self.log()}"
                self.start(i)

    def finish(self, seconds=120):
        """Heals everything, lets the load finish and checks both machines."""
        self.heal()
        try:
            out, err = self.load.communicate(timeout=seconds)
        except subprocess.TimeoutExpired:
            raise AssertionError(f"the load never finished: {self.log()}") from None
        assert self.load.returncode == 0, err or "the load stopped early"
        result = json.loads(out)
        digest = array("I", (self.dir / "digest").read_bytes())
        assert len(digest) == result["numbers"]
        self.wait("both logs to catch up", lambda: all(self.released(i) >= len(digest) for i in range(2)))
        for i in range(2):
            for record, want in zip(reference.records(self.dir / str(i), "R"), digest, strict=True):
                assert checksum(record) == want, f"machine {i} differs at record {record[0]}"
        for i, p in self.up.items():
            assert p.poll() is None, f"node {i} died by itself: {self.log()}"
            p.terminate()
            assert p.wait(10) == 0
        slow = [
            int(ms) for i in range(3) for ms in re.findall(r"disk took (\d+)", (self.dir / f"stderr{i}").read_text())
        ]
        result["disk_stalls_over_100ms"] = {"count": len(slow), "worst": max(slow, default=0)}
        gaps = result.pop("gaps")
        result["takeover_ms"] = summary([g["ms"] for g in gaps if g["from_term"] != g["to_term"]])
        result["pause_same_leader_ms"] = summary([g["ms"] for g in gaps if g["from_term"] == g["to_term"]])
        result["delay_ms"] = {k: round(v / 1e6, 2) for k, v in result.pop("delay_ns").items() if k != "count"}
        return result

    def close(self, keep):
        for p in [*self.up.values(), self.load]:
            if p and p.poll() is None:
                p.kill()
                p.wait()
        for p in self.proxy.values():
            p.over = True
        for f in self.errors:
            f.close()
        if keep:
            print(f"  kept {self.dir}")
        else:
            shutil.rmtree(self.dir)


def checksum(record):
    """Of a record in R, the way pair_load works out its digest."""
    return zlib.crc32(record[-1], zlib.crc32(record[3].to_bytes(8, "little")))


def summary(ms):
    return {"count": len(ms), "median": round(statistics.median(ms), 1), "worst": max(ms)} if ms else {"count": 0}


def kill(rig, rnd, times=20):
    """kill -9 the leader over and over, under load. Every fourth time its disk is lost too."""
    rig.begin("--rate", 5000, "--count", 5000 * 30)
    kills = 0
    while kills < times and rig.busy():
        time.sleep(rnd.uniform(0.05, 0.5))
        old = rig.led()
        rig.signal(old, KILL)
        kills += 1
        rig.wait("a takeover", lambda o=old: rig.leader() == 1 - o)
        time.sleep(rnd.uniform(0, 0.3))
        if lost := kills % 4 == 0:
            shutil.rmtree(rig.dir / str(old))
        rig.start(old, rejoin=lost)
        rig.wait("the pair to form again", lambda: not rig.alone())
    result = rig.finish()
    # A leader may die before it releases anything, and a busy machine may change
    # leaders when nobody asked. Neither is wrong, so only the rough number is checked.
    assert kills >= times / 2 and result["terms"] >= kills * 0.8, f"{kills} kills, {result['terms']} leaders"
    return {"kills": kills, **result}


def cut(rig, rnd):
    """Cut and mend the links between the three, one or both ways."""
    rig.begin("--rate", 5000, "--count", 5000 * 25)
    cuts = 0
    while rig.busy() and cuts < 40:
        a, b = rnd.sample(range(3), 2)
        mode = rnd.choice(["hold", "close"])
        links = rnd.choice(
            [[(a, b)], [(a, b), (b, a)], [(a, x) for x in range(3) if x != a] + [(x, a) for x in range(3) if x != a]]
        )
        for link in links:
            rig.proxy[link].mode = mode
        cuts += 1
        time.sleep(rnd.uniform(0.05, 0.8))
        if rnd.random() < 0.8:
            rig.heal()
            time.sleep(rnd.uniform(0, 0.4))
    return {"cuts": cuts, **rig.finish()}


def split(rig, rnd, times=10):
    """Cut the leader off from both others while the outside can still reach it.
    It keeps taking records that it must not release."""
    rig.begin("--rate", 5000, "--count", 5000 * 30)
    done = 0
    while done < times and rig.busy():
        time.sleep(rnd.uniform(0.1, 0.5))
        old = rig.led()
        mode = rnd.choice(["hold", "close"])
        for link, proxy in rig.proxy.items():
            if old in link:
                proxy.mode = mode
        rig.wait("a takeover", lambda o=old: rig.leader() == 1 - o)
        time.sleep(rnd.uniform(0, 0.6))
        rig.heal()
        rig.wait("the pair to form again", lambda: not rig.alone())
        done += 1
    result = rig.finish()
    assert done >= times * 0.8, done
    # A new leader that lacks a released record refuses the client's later ones, so it releases nothing.
    assert result["terms"] > done, f"after {done} splits only {result['terms']} leaders released anything"
    return {"splits": done, **result}


def stale(rig, rnd, times=8):
    """Freeze the leader, let the other take over, then wake it as a stale leader."""
    rig.begin("--rate", 5000, "--count", 5000 * 30)
    times_done = 0
    while times_done < times and rig.busy():
        time.sleep(rnd.uniform(0.1, 0.5))
        old = rig.led()
        rig.signal(old, STOP)
        rig.wait("a takeover", lambda o=old: rig.leader() == 1 - o)
        assert rig.roles()[old][1].startswith("leading"), "the frozen one should still believe it leads"
        time.sleep(rnd.uniform(0, 0.6))
        rig.signal(old, CONT)
        rig.wait("the old leader to give way", lambda o=old: rig.roles()[o][1] == "following")
        rig.wait("the pair to form again", lambda: not rig.alone())
        times_done += 1
    result = rig.finish()
    assert times_done >= times * 0.8 and result["terms"] > times_done, (
        f"{times_done} freezes, {result['terms']} leaders"
    )
    return {"frozen": times_done, **result}


def chaos(rig, rnd):
    """Kills, freezes and cuts of any of the three, on top of each other."""
    rig.begin("--rate", 4000, "--count", 4000 * 25)
    faults = {"kill": 0, "freeze": 0, "cut": 0, "heal": 0}
    while rig.busy() and sum(faults.values()) < 90:
        what = rnd.choice(list(faults))
        i = rnd.randrange(3)
        if what == "heal":
            rig.heal()
        elif what == "cut":
            rnd.choice(list(rig.proxy.values())).mode = rnd.choice(["hold", "close"])
        elif rig.up[i].poll() is None:
            rig.signal(i, KILL if what == "kill" else STOP)
        else:
            continue
        faults[what] += 1
        time.sleep(rnd.uniform(0, 0.4))
    return {"faults": faults, **rig.finish()}


def halt(rig, rnd):
    """With one copy away and the other dying too, the pair must stop, not guess."""
    rig.begin("--rate", 5000, "--count", 5000 * 8)
    time.sleep(0.5)
    ahead = rig.led()
    behind = 1 - ahead
    rig.signal(behind, KILL)
    rig.wait("the leader to go on alone", rig.alone)
    time.sleep(1)
    rig.signal(ahead, KILL)
    rig.start(behind)
    time.sleep(2)
    assert rig.leader() == ahead, "an old copy took over"
    refused = subprocess.run(
        [rig.build / "pair", "--id", "0", "--dir", rig.dir / "blank", "--listen", "127.0.0.1:0"]
        + ["--peers", ",".join(["127.0.0.1:1"] * 3)],
        capture_output=True, text=True, timeout=5,
    )  # fmt: skip
    assert refused.returncode == 1 and "missing or empty" in refused.stderr, "a blank disk was accepted without a word"
    return rig.finish()


def feed(rig, rnd):
    """The real use: a recorder's live log is copied, and the leader dies on the way."""
    port = str(free_ports(1)[0])
    exchange = subprocess.Popen(
        [rig.build / "exchange", "--port", port, "--rate", "10000", "--count", "60000", "--wait-clients", "1"],
        stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
    )  # fmt: skip
    recorder = subprocess.Popen(
        [rig.build / "recorder", "--dir", rig.dir / "source", "--name", "A", "--port", port, "--file-mb", "8"],
        stderr=subprocess.DEVNULL,
    )
    try:
        rig.wait("the recorder", lambda: (rig.dir / "source" / "A-00000001.log").exists())
        rig.begin("--from", rig.dir / "source", "--count", 60_000)
        time.sleep(2)
        rig.signal(rig.led(), KILL)
        result = rig.finish()
        pairs = zip(reference.records(rig.dir / "source", "A"), reference.records(rig.dir / "0", "R"), strict=False)
        same = sum(1 for a, b in pairs if a == b or sys.exit(f"record {a[0]} differs"))
        assert same == 60_000, f"only {same} records matched the recorder's own log"
        return {"same_as_recorder": same, **result}
    finally:
        for p in (recorder, exchange):
            p.kill()
            p.wait()


def blank(rig, rnd, times=8):
    """Replace the follower's disk, and kill the leader while the new disk is still being filled."""
    rig.begin("--rate", 5000, "--count", 5000 * 25)
    led, names = 0, set()
    for _ in range(times):
        time.sleep(rnd.uniform(0.2, 0.6))
        a = rig.led()
        rig.signal(1 - a, KILL)
        shutil.rmtree(rig.dir / str(1 - a))
        rig.start(1 - a, rejoin=True)
        time.sleep(rnd.uniform(0, 0.15))
        rig.signal(a, KILL)
        time.sleep(0.6)
        led += rig.led() != a  # Only right if it was filled in time. The load checks every record.
        rig.start(a)
        rig.wait("the pair to form again", lambda: not rig.alone())
        # The first thing in a new disk's journal is its state, and that ends with its name.
        names.add(struct.unpack("<Q", (rig.dir / str(1 - a) / "journal").read_bytes()[56:64])[0])
    assert len(names) == times and 0 not in names, f"{times} new disks had the names {names}"
    return {"replaced": times, "led_after_refilling": led, **rig.finish()}


def newest_journal(folder):
    """The part of a machine's journal that it is writing to. Before it begins one, the others are on the disk."""
    parts = [p for p in folder.glob("journal*") if p.name.removeprefix("journal").removeprefix("-").isdigit()]
    return max(parts, key=lambda p: int(p.name[8:]), default=folder / "journal")


def power_cut(rig, i, gap=False):
    """Kill the program and take away what its disk was never told to keep.
    With `gap` the drive had written a later part of that but not an earlier one."""
    journal = newest_journal(rig.dir / str(i))
    noted = journal.with_name(journal.name + ".synced")
    if rig.up[i].poll() is None:
        # Not while slow_sync.h is writing that number down. The file is empty for a moment then.
        while True:
            rig.signal(i, STOP)
            os.waitpid(rig.up[i].pid, os.WUNTRACED)
            journal = newest_journal(rig.dir / str(i))  # A copy that forgets begins new ones.
            noted = journal.with_name(journal.name + ".synced")
            if not noted.exists() or noted.read_text():
                break
            rig.signal(i, CONT)
            time.sleep(0.001)
        rig.signal(i, KILL)
    synced = int(noted.read_text()) if noted.exists() else 0
    data = bytearray(journal.read_bytes())
    if gap:
        assert len(data) - synced > 3000, "nothing was waiting for the disk"
        data[synced : synced + 1500] = bytes(1500)
    else:
        del data[synced:]
    journal.write_bytes(data)


def unsynced(rig, rnd):
    """The witness is killed while the disk is storing the note "only A may lead". It
    restarts and reads the note from the system's memory. Then the room loses power."""
    rig.begin("--rate", 5000, "--count", 5000 * 10)
    time.sleep(1)
    a, w = rig.led(), 2
    b = 1 - a
    hang = rig.dir / "2" / "journal.hang"
    hang.touch()
    size = (rig.dir / "2" / "journal").stat().st_size
    rig.signal(b, KILL)
    rig.wait("the note to be written", lambda: (rig.dir / "2" / "journal").stat().st_size > size)
    rig.signal(w, KILL)
    hang.unlink()
    rig.start(w)
    time.sleep(1.5)  # A leads alone and releases.
    power_cut(rig, w)
    power_cut(rig, a)
    rig.start(w)
    rig.start(b)
    time.sleep(2)
    assert rig.leader() == a, "the other copy leads without the records A released alone"
    return rig.finish()


def torn(rig, rnd):
    """Both machines lose power while storing. A drive kept a later part of the last write,
    not an earlier one. That is no damage. A changed byte in the synced part is."""
    rig.begin("--rate", 20000, "--count", 20000 * 5)
    time.sleep(1)
    waiting = lambda i: (  # noqa: E731
        (rig.dir / str(i) / "journal").stat().st_size - int((rig.dir / str(i) / "journal.synced").read_text() or 0)
    )
    for _ in range(20):  # Until one at least is caught with a big write on its way to the disk.
        for i in range(2):
            (rig.dir / str(i) / "journal.hang").touch()
        time.sleep(0.1)
        if any(3000 < waiting(i) < 1e6 for i in range(2)):
            break
        for i in range(2):
            (rig.dir / str(i) / "journal.hang").unlink()
        time.sleep(0.05)
    for i in range(3):
        rig.signal(i, KILL)
    for i in range(2):
        (rig.dir / str(i) / "journal.hang").unlink()
        power_cut(rig, i, gap=waiting(i) > 3000)
    for i in range(3):
        rig.start(i)
    result = rig.finish()
    assert "cut a bad end" in rig.log(9999), "the story needs a torn end"
    journal = rig.dir / "0" / "journal"
    data = bytearray(journal.read_bytes())
    data[len(data) // 2] ^= 1
    journal.write_bytes(data)
    rig.start(0)
    rig.wait("the copy with damage to synced bytes to refuse", lambda: rig.up[0].poll() == 1, 5)
    assert "is damaged at byte" in rig.log()
    return result


def big(rig, rnd, real=None):
    """Records as big as a recorder allows, one too big, and a real log if there is one."""
    results = {}
    for client, (size, count) in enumerate([(4_200_000, 20), (67_108_863, 2)], 3):
        rig.begin("--client", client, "--rate", 100, "--count", count, "--size", size)
        out, err = rig.load.communicate(timeout=60)
        assert rig.load.returncode == 0, f"{size} bytes: {err}"
        results[f"{size}_bytes_ms"] = round(json.loads(out)["delay_ns"]["p99"] / 1e6, 1)
    if real:
        rig.begin("--client", 5, "--from", real, "--count", 20_000)
        out, err = rig.load.communicate(timeout=60)
        assert rig.load.returncode == 0, err
        results["real"] = json.loads(out)["back"]
    # Two clients keep sending records that are too big. It must be said, but not every time.
    seconds, loads = 4, []
    for client in (8, 9):
        rig.begin("--client", client, "--rate", 100, "--count", 1, "--size", 67_108_864, "--give-up-s", seconds)
        loads.append(rig.load)
    for load in loads:
        load.wait()
    for i in range(2):
        said = (rig.dir / f"stderr{i}").read_text().count("refused a message from node")
        assert said, f"a record was refused without a word: {rig.log()}"
        assert said <= seconds + 2, f"in {seconds} s it said {said} times that it refused something"
    return results


def witness(rig, rnd):
    """A witness that is gone must be reported. And without it two healthy copies must go on, after
    the one was replaced by the other and then both stopped."""
    words = lambda i: rig.roles()[i][1]  # noqa: E731
    rig.begin("--rate", 5000, "--count", 5000 * 12)
    time.sleep(0.5)
    a, w = rig.led(), 2
    b = 1 - a
    for link, proxy in rig.proxy.items():
        if w in link:
            proxy.mode = "close"
    rig.wait("the witness to miss the leader", lambda: "NO LEADER" in (rig.dir / "stderr2").read_text())
    assert "or this machine is cut off" in rig.log(), "it is cut off, and says that the service is down"
    rig.heal()
    rig.wait("the leader to hear it", lambda: "WITNESS" not in words(a))
    rig.signal(w, KILL)
    rig.wait("the leader to miss the witness", lambda: "NO WITNESS" in words(a))
    rig.start(w)
    rig.wait("the leader to hear it again", lambda: "WITNESS" not in words(a))
    for link, proxy in rig.proxy.items():
        if a in link:
            proxy.mode = "close"
    rig.wait("a takeover", lambda: rig.leader() == b)
    time.sleep(0.3)
    rig.signal(w, KILL)
    rig.signal(b, KILL)
    rig.wait("the copy left over to say so", lambda: a in rig.roles() and "NO LEADER" in words(a))
    for proxy in rig.proxy.values():
        proxy.mode = "open"
    rig.start(b)
    rig.wait("the two copies to go on", lambda: not rig.alone() and rig.leader() == b, 5)
    rig.wait("the leader to miss the witness", lambda: "NO WITNESS" in words(b))
    return rig.finish()


def holes(rig, rnd):
    """Damage the released log R on one machine in three ways. It must be written again."""
    rig.begin("--rate", 20000, "--count", 20000 * 6)
    for step in range(3):
        time.sleep(1.5)
        b = 1 - rig.led()

        def used(b=b):
            return sorted(p for p in (rig.dir / str(b)).glob("R-*.log") if any(p.read_bytes()[:8]))

        rig.wait("two files in use", lambda: len(used()) > 1)
        rig.signal(b, KILL)
        old = used()[-2]
        if step < 2:
            data = bytearray(old.read_bytes())
            at = len(data) - 12288 + rnd.randrange(4096)
            data[at : at + 4096] = bytes(4096) if step else bytes(x ^ 1 for x in data[at : at + 4096])
            old.write_bytes(data)
        else:
            old.unlink()
        rig.start(b)
        rig.wait("the damage to be reported", lambda n=step: rig.log(9999).count("released log R was wrong") == n + 1)
        rig.wait("the pair to form again", lambda: not rig.alone())
    return rig.finish()


def readers(rig, rnd):
    """Programs follow R on a machine while a page in the middle of it goes bad and the pair
    writes R again. Wherever they were, none may miss a record, get a wrong one, or wait for ever."""
    count = 100_000
    rig.begin("--rate", 20_000, "--count", count)
    time.sleep(2.5)
    b = 1 - rig.led()
    where, go = rig.dir / str(b), rig.dir / "go"
    rig.signal(b, KILL)
    files = sorted(p for p in where.glob("R-*.log") if any(p.read_bytes()[:8]))
    records = list(reference.records(where, "R"))
    data, page = bytearray(files[1].read_bytes()), rnd.randrange(100, 800) * 4096
    seq, at = struct.unpack("<Q", data[8:16])[0] - 1, 0  # The last record before the bad page.
    while (at := at + reference.HEADER.size + (len(records[seq][-1]) + 7 & ~7)) <= page:
        seq += 1

    def reader(stop, go):
        return subprocess.Popen(
            [rig.build / "pair_reader", where, str(stop), go, str(count)], stdout=subprocess.PIPE, text=True
        )

    # In the first file. Just before the bad page. Past it, in the same file. At the end of the
    # log, and that one does not wait for us but looks for more all the time.
    places = {"before": rnd.randrange(1, 1000), "at": seq, "after": seq + 100, "end": len(records)}
    ran = {name: reader(stop, where if name == "end" else go) for name, stop in places.items()}
    for name, stop in places.items():
        assert ran[name].stdout.readline() == f"at {stop}\n", name
    data[page : page + 4096] = bytes(x ^ 1 for x in data[page : page + 4096])
    with files[1].open("r+b") as f:  # In place: the readers have this very file open.
        f.write(data)
    early = reader(count, go).communicate(timeout=30)[0]
    assert early.startswith(f"stopped after {seq}: log R: damaged"), (
        f"a reader reached the bad page before the repair: {early}"
    )
    rig.start(b)
    rig.wait("the damage to be reported", lambda: "released log R was wrong" in rig.log(9999))
    go.touch()
    result = rig.finish()
    right = f"read {count} records, checksum {zlib.crc32((rig.dir / 'digest').read_bytes())}\n"
    for name, p in ran.items():
        said = p.communicate(timeout=60)[0]
        assert said == right, f"the reader {name} should have {right!r} and said {said!r}"
    return {"places": places, **result}


def old_files(rig, rnd):
    """A lost witness means starting a new pair. The journals are deleted, as they must be, but the
    R files of the old pair are still there. The new pair's records must not hide behind them."""
    rig.begin("--rate", 5000, "--count", 5000)
    rig.load.communicate(timeout=60)
    rig.wait("both logs to catch up", lambda: all(rig.released(i) == 5000 for i in range(2)))
    reader = subprocess.Popen(
        [rig.build / "pair_reader", rig.dir / "0", "5000", rig.dir, "8000"], stdout=subprocess.PIPE, text=True
    )
    assert reader.stdout.readline() == "at 5000\n"
    before = [checksum(r) for r in reference.records(rig.dir / "0", "R")]
    for i in range(3):
        rig.signal(i, KILL)
        (rig.dir / str(i) / "journal").unlink()
    for i in range(3):
        rig.start(i, new=True)
    rig.wait("the new pair to form", lambda: rig.log(9999).count("with 0 records") == 6 and not rig.alone())
    rig.begin("--rate", 5000, "--count", 8000, "--size", 77)
    result = rig.finish()  # Compares R on both machines with what the clients got.
    kept = [checksum(r) for r in reference.records(rig.dir / "0" / "R.old-1", "R")]
    assert kept == before, "the old pair's records were not kept"
    said = reader.communicate(timeout=70)[0]
    assert "was cut or replaced" in said, f"a reader of the old pair's log was not told: {said}"
    return result


def slow_line(rig, rnd, rate=12_500_000, size=30_000_000):
    """The two copies are joined by a 100 Mbit/s line. A record of 30 MB needs 2.4 seconds on
    it, far longer than the silence after which a connection is given up."""
    lines = [SlowLine(rig.ports[to], rate) for to in (1, 0)]
    for link, line in zip([(0, 1), (1, 0)], lines, strict=True):
        rig.proxy[link].over = True
        rig.proxy[link] = line
    led = lambda: {int(term) for term in re.findall(r"term (\d+) leading, both", rig.log(9999))}  # noqa: E731
    before = led()
    for i in range(3):  # Nodes are told the proxy's port when they start.
        rig.signal(i, KILL)
    for i in range(3):
        rig.start(i)
    rig.wait("the pair to form over the slow line", lambda: led() - before)
    before = led()
    rig.begin("--rate", 100, "--count", 1, "--size", size)
    start = time.monotonic()
    moved, carried = start, 0
    while not (all(rig.released(i) == 1 for i in range(2)) and not rig.alone()):
        if (now := sum(line.carried for line in lines)) != carried:
            moved, carried = time.monotonic(), now
        # A slow computer makes the line slower. So it gets long, but not when nothing moves.
        assert time.monotonic() - moved < 20 and moved - start < 120, f"the record is stuck after {carried} bytes: {rig.log()}"
        assert carried < 4 * size, f"the record is sent again and again: {rig.log()}"
        time.sleep(0.05)
    facts = {
        "copied_after_s": round(time.monotonic() - start, 1),
        "megabytes_sent": round(sum(line.carried for line in lines) / 1e6, 1),
        "connections": sum(line.connections for line in lines),
        "leaders": 1 + len(led() - before),
    }
    # A machine that stalls on its disk can lose the lead meanwhile. The next leader sends it back.
    assert 0.9 < facts["megabytes_sent"] / (size / 1e6) < facts["leaders"] + 0.5, f"a leader sent it twice: {facts}"
    # The same to a blank disk. Such a copy asks for no votes, so it is silent while it receives.
    b = 1 - rig.led()
    rig.signal(b, KILL)
    rig.wait("the leader to go on alone", rig.alone)
    shutil.rmtree(rig.dir / str(b))
    rig.start(b, rejoin=True)
    rig.wait("the new disk to be filled", lambda: not rig.alone(), 30)
    return {**facts, **rig.finish()}


def refusals(rig, rnd):
    """What must not be let in, and what an operator must be told."""
    words = lambda i: rig.roles()[i][1]  # noqa: E731
    with socket.create_connection(("127.0.0.1", rig.ports[0])) as s:
        s.sendall(hello(7) + framed(b"right").replace(b"right", b"wrong"))
        rig.wait("a wrong checksum to be refused", lambda: "node 7: wrong checksum" in rig.log(9999), 5)
    # A machine that was not updated. Before there were versions it only said its number, in a shorter frame.
    old = struct.pack("<I", 1)
    for first, answer in (
        (hello(1, 2), "it runs version 2, and this is version 4"),  # It knows no snapshots between the copies.
        (hello(1, 3), "it runs version 3, and this is version 4"),
        (hello(1, 5), "it runs version 5, and this is version 4"),
        (framed(old), "it did not say who it is"),
        (struct.pack("<II", 4, zlib.crc32(old)) + old, "wrong checksum at its first word, so it may run an old version"),
    ):
        time.sleep(1.1)  # It says one such line a second.
        with socket.create_connection(("127.0.0.1", rig.ports[0])) as s:
            s.sendall(first)
            rig.wait("another version to be refused", lambda a=answer: f"node ?: {a}. Hung up" in rig.log(9999), 5)
            s.settimeout(5)
            assert s.recv(1) == b"", "it let in a machine with another version"

    def start_another(i, *more):
        at = ["--listen", "127.0.0.1:0", "--peers", ",".join(["127.0.0.1:1"] * 3)]
        p = subprocess.Popen(
            [rig.build / "pair", "--id", str(i), "--dir", rig.dir / str(i), *at, *more],
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            return p.communicate(timeout=3)[1]
        except subprocess.TimeoutExpired:
            p.kill()
            return "it runs: " + p.communicate()[1]

    said = start_another(0)
    assert "journal" in said and "it runs" not in said, f"a second program took the same journal: {said}"
    a = rig.led()
    b = 1 - a
    rig.signal(2, KILL)
    rig.signal(b, KILL)
    shutil.rmtree(rig.dir / str(b))
    rig.start(b, rejoin=True)
    rig.wait("the word BLANK DISK", lambda: b in rig.roles() and "BLANK DISK" in words(b), 10)
    rig.wait("the words RELEASING NOTHING", lambda: "RELEASING NOTHING" in words(a), 10)
    shutil.rmtree(rig.dir / "2")
    said = start_another(2, "--rejoin", "yes")
    assert "may not vote again" in said, f"a witness without its votes was let in: {said}"
    return {}


def answers(rig, rnd, times=5):
    """The witness answers on a connection of its own. When we ask for a vote, that one may just be hung up,
    because we dialed again. Or it leads to our life before, if we were away for only a moment, and nobody
    says so. The answer has to come at once all the same, or the election takes another round."""
    heard, over = [], threading.Event()  # Everything it said: when, the number of the connection, the kind.
    ours, count = socket.create_server(("127.0.0.1", 0)), 0
    port = free_ports(1)[0]
    at = ["--listen", f"127.0.0.1:{port}", "--peers", f"127.0.0.1:{ours.getsockname()[1]},127.0.0.1:1,127.0.0.1:1"]
    witness = subprocess.Popen([rig.build / "pair", "--id", "2", "--dir", rig.dir / "alone", "--new", "yes", *at], stderr=rig.errors[2])

    def listen(n, s):
        with contextlib.suppress(OSError), s:
            while data := s.recv(1 << 16):
                while data:  # Few and small, so they come in one piece each.
                    size = struct.unpack_from("<I", data)[0]
                    heard.append((time.monotonic(), n, data[12] if size == 80 else 0))
                    data = data[12 + size :]

    def accept():
        nonlocal count
        with contextlib.suppress(OSError):
            while not over.is_set():
                s = ours.accept()[0]
                count += 1
                threading.Thread(target=listen, args=(count, s), daemon=True).start()

    def ask(life):
        """Dials, and asks if it would vote for us, in one go. Gives the connection that the answer came on."""
        before = len(heard)
        lines.append(s := socket.create_connection(("127.0.0.1", port)))
        s.sendall(hello(0, life=life) + framed(struct.pack("<BB6x9Q", 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0)))
        rig.wait("an answer from the witness", lambda: any(kind == 2 for _, _, kind in heard[before:]), 0.9)
        return next(n for _, n, kind in heard[before:] if kind == 2)

    threading.Thread(target=accept, daemon=True).start()
    lines = []
    try:
        rig.wait("the witness to dial", lambda: heard, 5)
        ask(7)
        for life in range(8, 8 + times):
            time.sleep(0.7)
            ask(life - 1)  # We have heard nothing for a while. It hangs up, because perhaps we did not get it.
            known = count
            time.sleep(0.05)
            assert ask(life) > known, "the answer went to the life before"
            known = count
            assert ask(life) == known == count, "it dials again although it has only just done so"
    finally:
        over.set()
        ours.close()
        for s in lines:
            s.close()
        witness.kill()
        witness.wait()
    return {"times": times}


def altered(rig, rnd, times=12):
    """One bit is wrong on the line between the copies, in any place of a message. It is never used, and
    the two are level again soon. The worst place is the length: whoever believes it waits for megabytes
    that never come, and looks alive all the time."""

    def flip(bit):
        return lambda data: data[: bit // 8] + bytes([data[bit // 8] ^ 1 << bit % 8]) + data[bit // 8 + 1 :]

    slowest = 0
    # 20 and 24 make the length a megabyte or 16 more. The others are anywhere in the first message.
    for bit in [20, 24, *(rnd.randrange(92 * 8) for _ in range(times - 2))]:
        rig.wait("both copies to agree", lambda: not rig.alone())
        a = rig.led()
        refused = lambda b=1 - a: (rig.dir / f"stderr{b}").read_text().count(f"refused a message from node {1 - b}")  # noqa: E731
        before, began = refused(), time.monotonic()
        rig.proxy[a, 1 - a].spoil = flip(bit)
        rig.wait(f"wrong bit {bit} to be noticed", lambda: refused() > before, 5)
        rig.wait("both copies to agree again", lambda: not rig.alone(), 5)
        slowest = max(slowest, time.monotonic() - began)
        time.sleep(1.1)  # Longer than any silence that is allowed, and it says at most one such line a second.
        assert not rig.alone(), f"still not well after wrong bit {bit}: {rig.log()}"
    load(rig, "--client", 3, "--rate", 5000, "--count", 2000)
    rig.wait("both logs to catch up", lambda: all(rig.released(i) == 2000 for i in range(2)))
    return {"wrong_bits": times, "slowest_seconds": round(slowest, 2)}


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


def returns(rig, rnd, count=1000, size=100_000):
    """A copy was away and comes back. The leader and the witness are well all the time."""
    over_slow_lines(rig, 25_000_000)
    a = rig.led()
    rig.signal(1 - a, KILL)
    rig.wait("the leader to go on alone", rig.alone)
    time.sleep(0.5)
    load(rig, "--client", 3, "--rate", 100, "--count", count, "--size", size)
    before = load(rig, "--client", 4, "--rate", 50, "--count", 300)
    rig.start(1 - a)
    time.sleep(0.1)
    after = load(rig, "--client", 5, "--rate", 50, "--count", 300)
    facts = {"worst_ms_while_away": before["max"] / 1e6, "worst_ms_after_it_came_back": after["max"] / 1e6}
    facts["leader_changed"] = rig.led() != a
    assert after["max"] < 1e9, f"a copy that comes back stops the service: {facts}"
    return facts


def slow_reader(rig, rnd, count=1500, size=400_000):
    """One reader starts from record 1 and is slow. Like pair_load, it asks again every 50 ms
    while nothing arrives. Nobody else may notice."""
    load(rig, "--client", 3, "--rate", 200, "--count", count, "--size", size)
    rig.wait("the pair to be whole", lambda: not rig.alone())
    newest = lambda: max(term for term, _ in rig.roles().values())  # noqa: E731
    led = [newest()]
    before = load(rig, "--client", 4, "--rate", 1000, "--count", 5000)
    led.append(newest())
    over = threading.Event()

    def ask():
        copies = [socket.create_connection(("127.0.0.1", port)) for port in rig.ports[:2]]
        for s in copies:
            s.sendall(hello(9))
        while not over.wait(0.05):
            for s in copies:
                s.sendall(framed(struct.pack("<BB6x9Q", 8, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0)))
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
    assert facts["leader_changes"][1] <= facts["leader_changes"][0] + 2 and after["max"] < 10e9, (
        f"a slow reader holds up everyone: {facts}"
    )
    return facts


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
        old = rig.led()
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
        for record, want in zip(reference.records(rig.dir / str(i), "R"), told, strict=False):
            assert checksum(record) == want, f"R on machine {i} has a record {record[0]} that was never released"
    return {}


def torn_twice(rig, rnd):
    """After a power cut left a bad end, the copy starts. It must also start the next time."""
    load(rig, "--client", 3, "--rate", 5000, "--count", 2000)
    b = 1 - rig.led()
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


def lied(rig, rnd):
    """One disk confirmed more than it kept, and that copy then leads with a log that is too short. The other one
    comes back with records that it had released. It must stop, and not put others in their place."""
    load(rig, "--client", 3, "--rate", 5000, "--count", 100)
    b = 1 - rig.led()
    rig.signal(b, KILL)
    kept = (rig.dir / str(b) / "journal").read_bytes()
    rig.start(b)
    rig.wait("the pair to form again", lambda: not rig.alone())
    load(rig, "--client", 4, "--rate", 5000, "--count", 1000)
    rig.wait("both logs to catch up", lambda: all(rig.released(i) == 1100 for i in range(2)))
    before = [checksum(r) for r in reference.records(rig.dir / str(1 - b), "R")]
    for i in (b, 1 - b):
        rig.signal(i, KILL)
    (rig.dir / str(b) / "journal").write_bytes(kept)
    rig.start(b)
    rig.wait("it to lead", lambda: rig.leader() == b)
    load(rig, "--client", 5, "--rate", 5000, "--count", 3000)
    for _ in range(2):  # Whoever starts it again gets the same answer.
        rig.start(1 - b)
        assert rig.up[1 - b].wait(20) == 1, "it goes on"
        said = (rig.dir / f"stderr{1 - b}").read_text().splitlines()[-1]
        assert "asked to replace a released record" in said, f"it does not say why it stopped: {said}"
        assert [checksum(r) for r in reference.records(rig.dir / str(1 - b), "R")] == before, "R was changed"
    assert rig.up[b].poll() is None, "the other one stopped too"
    return {"it_said": said}


def bad_client(rig, rnd):
    """A client sends a record too short to be one of a log. Nobody may store it."""
    for i in range(2):
        with socket.create_connection(("127.0.0.1", rig.ports[i])) as s:
            m = struct.pack("<BB6x9Q", 7, *[0] * 10) + struct.pack("<QQII", 0, 1, 0, 4) + b"oops"
            s.sendall(hello(7) + framed(m))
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


def measure(rounds):
    """Delay per record and takeover time. One line for each, medians over several rounds."""

    def delay(rate, options, with_partner=True, seconds=3):
        rig = Rig(proxies=False, options=options)
        try:
            if not with_partner:
                rig.signal(1 - rig.led(), KILL)
                rig.wait("the leader to go on alone", rig.alone)
                time.sleep(0.3)
            rig.begin("--rate", rate, "--count", rate * seconds)
            out, err = rig.load.communicate(timeout=60)
            assert rig.load.returncode == 0, err
            return json.loads(out)
        finally:
            rig.close(False)

    ways = {
        "both copies, on disk": (["--flush", "disk"], True),
        "one copy, on disk": (["--flush", "disk"], False),
        "both copies, in memory": (["--flush", "os"], True),
        "one copy, in memory": (["--flush", "os"], False),
    }
    for rate in (1000, 20_000):
        runs = {name: [] for name in ways}
        for _ in range(rounds):  # Taking turns, so a busy moment hits all of them.
            for name, (options, partner) in ways.items():
                runs[name].append(delay(rate, options, partner)["delay_ns"])
        for name, all_runs in runs.items():
            row = {q: [round(r[q] / 1e6, 3) for r in all_runs] for q in ("p50", "p99")}
            print(
                json.dumps(
                    {
                        "rate": rate,
                        "way": name,
                        **{
                            f"{q}_ms": {"median": statistics.median(v), "from": min(v), "to": max(v)}
                            for q, v in row.items()
                        },
                    }
                ),
                flush=True,
            )
    for flush in ("disk", "os"):
        got = [
            delay(2_000_000, ["--flush", flush], True, 0.25 if flush == "disk" else 0.5)["per_second"]
            for _ in range(rounds)
        ]
        print(
            json.dumps({"most_per_second": flush, "median": statistics.median(got), "from": min(got), "to": max(got)}),
            flush=True,
        )


def takeovers(settings):
    for quiet, beat in settings:
        for name, test in (("kill -9", kill), ("frozen", stale)):
            rig = Rig(proxies=False, options=["--quiet-ms", str(quiet), "--beat-ms", str(beat)])
            try:
                result = test(rig, random.Random(quiet))
                print(
                    json.dumps(
                        {
                            "quiet_ms": quiet,
                            "leader": name,
                            "takeover_ms": result["takeover_ms"],
                            "pause_same_leader_ms": result["pause_same_leader_ms"],
                        }
                    ),
                    flush=True,
                )
            finally:
                rig.close(False)


TESTS = {"kill": kill, "cut": cut, "split": split, "stale": stale, "chaos": chaos, "halt": halt, "feed": feed}
TESTS |= {"blank": blank, "unsynced": unsynced, "torn": torn, "big": big, "witness": witness, "holes": holes}
TESTS |= {"readers": readers, "old_files": old_files, "slow_line": slow_line, "refusals": refusals}
TESTS |= {"returns": returns, "slow_reader": slow_reader, "two_clients": two_clients, "torn_twice": torn_twice}
TESTS |= {"bad_client": bad_client, "long_old_log": long_old_log, "altered": altered, "lied": lied}
TESTS |= {"answers": answers}
WATCHED = ("unsynced", "torn")  # These hold back a disk sync. slow_sync.h can only do that on macOS.


def watched_build(build):
    """pair.cpp again, with slow_sync.h watching its disk syncs."""
    out = build / "watched"
    out.mkdir(exist_ok=True)
    here = Path(__file__).parent
    subprocess.run(
        [
            "c++",
            "-std=c++20",
            "-O2",
            "-pthread",
            "-march=native",
            "-include",
            here / "slow_sync.h",
            here.parent / "src/pair.cpp",
            "-o",
            out / "pair",
        ],
        check=True,
    )
    shutil.copy(build / "pair_load", out)
    return out


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join([*TESTS, "measure", "takeovers"]))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--build", type=Path, default=BUILD)
    parser.add_argument("--real", type=Path, help="for big: the directory of a real recorder's log A")
    parser.add_argument("--keep", action="store_true", help="keep each run's files")
    parser.add_argument("--rounds", type=int, default=5, help="for measure")
    parser.add_argument("--quiet-ms", type=int, nargs="*", default=[200, 100, 50], help="for takeovers")
    options = parser.parse_args()
    if options.tests in (["measure"], ["takeovers"]):
        measure(options.rounds) if options.tests == ["measure"] else takeovers([(q, q // 10) for q in options.quiet_ms])
        sys.exit()
    failed = False
    for name in options.tests or TESTS:
        if name in WATCHED and sys.platform != "darwin":
            print(json.dumps({"test": name, "skipped": "only macOS can hold back the sync"}), flush=True)
            continue
        # For refusals a copy has to be back before the leader gives up.
        more = ["--quiet-ms", "1000"] if name == "refusals" else []
        if name in ("returns", "slow_reader"):
            more = ["--flush", "os"]  # Not the disk is what is slow here.
        rig = Rig(options=more, build=watched_build(options.build) if name in WATCHED else options.build)
        if name == "big":
            TESTS[name] = lambda rig, rnd: big(rig, rnd, options.real)
        try:
            print(
                json.dumps({"test": name, "passed": True, **TESTS[name](rig, random.Random(options.seed))}), flush=True
            )
            rig.close(options.keep)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
            rig.close(True)
    sys.exit(failed)
