"""Kills, freezes and disconnects a real pair under load, then checks every record.

    python3 tests/pair.py               every test
    python3 tests/pair.py kill --seed 7 one test, the same faults again
    python3 tests/pair.py measure       delay per record and takeover times

Three real programs run: copies 0 and 1, and the witness 2. Every connection
between them passes through a small proxy here, so any direction can be cut.
pair_load sends the records and fails if a released record is ever missing,
changed, doubled, or released differently by two leaders. At the end the
numbered logs on both machines must match what it was given, byte for byte.
"""

import argparse
import json
import random
import re
import selectors
import shutil
import signal
import socket
import statistics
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
    sockets = [socket.create_server(("127.0.0.1", 0)) for _ in range(n)]
    ports = [s.getsockname()[1] for s in sockets]
    for s in sockets:
        s.close()
    return ports


class Proxy(threading.Thread):
    """Carries bytes from one node to one other. `hold` keeps connections open
    but moves nothing, like a cut cable, and delivers the old bytes later.
    `close` breaks them, so whatever was on the way is lost."""

    def __init__(self, target):
        super().__init__(daemon=True)
        self.server = socket.create_server(("127.0.0.1", 0))
        self.port, self.target = self.server.getsockname()[1], target
        self.mode, self.over = "open", False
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
                        links[a].sendall(data)
                except OSError:
                    if a in links:
                        drop(a)
        for a in list(links):
            drop(a)
        self.server.close()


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

    def alone(self):
        leader = self.leader()
        return leader is None or "ALONE" in self.roles()[leader][1]

    def log(self):
        return " | ".join((self.dir / f"stderr{i}").read_text()[-400:] for i in range(3))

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

        def ends():
            return [sum(1 for _ in reference.records(self.dir / str(i), "R")) for i in range(2)]

        self.wait("both logs to catch up", lambda: min(ends()) >= len(digest))
        for i in range(2):
            for (seq, _, _, src, *_, payload), want in zip(reference.records(self.dir / str(i), "R"), digest):
                assert zlib.crc32(payload, zlib.crc32(src.to_bytes(8, "little"))) == want, f"machine {i} differs at record {seq}"
        for i, p in self.up.items():
            assert p.poll() is None, f"node {i} died by itself: {self.log()}"
            p.terminate()
            assert p.wait(10) == 0
        slow = [int(ms) for i in range(3) for ms in re.findall(r"disk took (\d+)", (self.dir / f"stderr{i}").read_text())]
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


def summary(ms):
    return {"count": len(ms), "median": round(statistics.median(ms), 1), "worst": max(ms)} if ms else {"count": 0}


def kill(rig, rnd, times=20):
    """kill -9 the leader over and over, under load. Every fourth time its disk is lost too."""
    rig.begin("--rate", 5000, "--count", 5000 * 30)
    kills = 0
    while kills < times and rig.busy():
        time.sleep(rnd.uniform(0.05, 0.5))
        old = rig.leader()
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
    assert kills >= times * 0.8 and result["terms"] >= kills * 0.8, f"{kills} kills, {result['terms']} leaders"
    return {"kills": kills, **result}


def cut(rig, rnd):
    """Cut and mend the links between the three, one or both ways."""
    rig.begin("--rate", 5000, "--count", 5000 * 25)
    cuts = 0
    while rig.busy() and cuts < 40:
        a, b = rnd.sample(range(3), 2)
        mode = rnd.choice(["hold", "close"])
        links = rnd.choice([[(a, b)], [(a, b), (b, a)], [(a, x) for x in range(3) if x != a] + [(x, a) for x in range(3) if x != a]])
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
        old = rig.leader()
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
        old = rig.leader()
        rig.signal(old, STOP)
        rig.wait("a takeover", lambda o=old: rig.leader() == 1 - o)
        assert rig.roles()[old][1].startswith("leading"), "the frozen one should still believe it leads"
        time.sleep(rnd.uniform(0, 0.6))
        rig.signal(old, CONT)
        rig.wait("the old leader to give way", lambda o=old: rig.roles()[o][1] == "following")
        rig.wait("the pair to form again", lambda: not rig.alone())
        times_done += 1
    result = rig.finish()
    assert times_done >= times * 0.8 and result["terms"] > times_done, f"{times_done} freezes, {result['terms']} leaders"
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
    ahead = rig.leader()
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
        rig.signal(rig.leader(), KILL)
        result = rig.finish()
        pairs = zip(reference.records(rig.dir / "source", "A"), reference.records(rig.dir / "0", "R"))
        same = sum(1 for a, b in pairs if a == b or sys.exit(f"record {a[0]} differs"))
        assert same == 60_000, f"only {same} records matched the recorder's own log"
        return {"same_as_recorder": same, **result}
    finally:
        for p in (recorder, exchange):
            p.kill()
            p.wait()


def measure(rounds):
    """Delay per record and takeover time. One line for each, medians over several rounds."""

    def delay(rate, options, with_partner=True, seconds=3):
        rig = Rig(proxies=False, options=options)
        try:
            if not with_partner:
                rig.signal(1 - rig.leader(), KILL)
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
            print(json.dumps({"rate": rate, "way": name, **{f"{q}_ms": {"median": statistics.median(v), "from": min(v), "to": max(v)} for q, v in row.items()}}), flush=True)
    for flush in ("disk", "os"):
        got = [delay(2_000_000, ["--flush", flush], True, 0.25 if flush == "disk" else 0.5)["per_second"] for _ in range(rounds)]
        print(json.dumps({"most_per_second": flush, "median": statistics.median(got), "from": min(got), "to": max(got)}), flush=True)


def takeovers(settings):
    for quiet, beat in settings:
        for name, test in (("kill -9", kill), ("frozen", stale)):
            rig = Rig(proxies=False, options=["--quiet-ms", str(quiet), "--beat-ms", str(beat)])
            try:
                result = test(rig, random.Random(quiet))
                print(json.dumps({"quiet_ms": quiet, "leader": name, "takeover_ms": result["takeover_ms"], "pause_same_leader_ms": result["pause_same_leader_ms"]}), flush=True)
            finally:
                rig.close(False)


TESTS = {"kill": kill, "cut": cut, "split": split, "stale": stale, "chaos": chaos, "halt": halt, "feed": feed}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join([*TESTS, "measure", "takeovers"]))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--build", type=Path, default=BUILD)
    parser.add_argument("--keep", action="store_true", help="keep each run's files")
    parser.add_argument("--rounds", type=int, default=5, help="for measure")
    parser.add_argument("--quiet-ms", type=int, nargs="*", default=[200, 100, 50], help="for takeovers")
    options = parser.parse_args()
    if options.tests in (["measure"], ["takeovers"]):
        measure(options.rounds) if options.tests == ["measure"] else takeovers([(q, q // 10) for q in options.quiet_ms])
        sys.exit()
    failed = False
    for name in options.tests or TESTS:
        rig = Rig(build=options.build)
        try:
            print(json.dumps({"test": name, "passed": True, **TESTS[name](rig, random.Random(options.seed))}), flush=True)
            rig.close(options.keep)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
            rig.close(True)
    sys.exit(failed)
