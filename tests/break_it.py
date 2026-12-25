"""Breaks the running system on purpose, then checks what survived.

    python3 tests/break_it.py            every test
    python3 tests/break_it.py kill lie   the ones you name
    python3 tests/break_it.py --seed 7   the same faults again

The fake exchange writes down the true final books. Every test ends by
comparing them with the C++ engine and with the separate Python version.
"""

import argparse
import json
import random
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import reference

BUILD = Path(__file__).parent.parent / "build"


class Rig:
    def __init__(
        self, count, rate, seed, build=BUILD, engine=(), checkpoints=True, spin=False, tcp=False, file_mb=8, pad=0, cores={}
    ):
        self.dir = Path(tempfile.mkdtemp(prefix="flux-"))
        self.depth = 25  # How many levels of each final book must be right.
        self.history = self.dir  # Where all the logs are, from the first record on.
        self.build, self.engine, self.count, self.file_mb = build, list(engine), count, file_mb
        self.spin = ["--spin", "yes"] if spin else []
        self.cores = cores  # Which core each program is pinned to. Only Linux can.
        self.port = str(self.dir / "feed")  # A Unix socket, unless asked for TCP.
        if tcp:
            with socket.socket() as s:
                s.bind(("127.0.0.1", 0))
                self.port = str(s.getsockname()[1])
        self.errors = open(self.dir / "stderr", "w")
        self.up = {}
        self.exchange = subprocess.Popen(
            [build / "exchange", "--port", self.port, "--seed", str(seed), "--rate", str(rate)]
            + ["--count", str(count), "--truth", self.dir / "truth", "--pad", str(pad), *self.spin, *self.core("exchange")],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.errors, text=True,
        )  # fmt: skip
        for name in ("A", "B", "engine", *(["checkpoint"] if checkpoints else [])):
            self.start(name)
        self.wait("the engine to start", lambda: "seq" in self.view())

    def start(self, name):
        if name in "AB":
            command = [self.build / "recorder", "--name", name, "--port", self.port]
            command += ["--file-mb", str(self.file_mb), *self.spin]
        elif name == "engine":
            command = [self.build / "engine", "--audit-every", "200", "--stats", self.dir / "stats"]
            command += self.engine + self.spin
        else:
            command = [self.build / "tool", "checkpoint", "--every-ms", "200"]
        self.up[name] = subprocess.Popen([*command, "--dir", self.dir, *self.core(name)], stderr=self.errors)

    def core(self, name):
        return ["--cpu", str(self.cores[name])] if name in self.cores else []

    def kill(self, name):
        self.up[name].send_signal(signal.SIGKILL)
        assert self.up[name].wait() == -signal.SIGKILL, f"{name} died by itself: {self.log()}"

    def say(self, text):
        self.exchange.stdin.write(text + "\n")
        self.exchange.stdin.flush()

    def view(self):
        out = subprocess.run([self.build / "tool", "view", "--dir", self.dir], capture_output=True, text=True)
        return json.loads(out.stdout) if out.returncode == 0 else {"ready": 0}

    def log(self):
        self.errors.flush()
        return (self.dir / "stderr").read_text()[-2000:]

    def venues(self):
        """How many venues each answer is using right now."""
        return [q["venues"] for q in self.view().get("quotes", [])]

    def wait(self, what, test, seconds=60):
        end = time.monotonic() + seconds
        while not test():
            for name, p in self.up.items():
                assert p.poll() is None, f"{name} stopped: {self.log()}"
            assert time.monotonic() < end, f"timed out waiting for {what}: {self.log()}"
            time.sleep(0.005)

    def done(self):
        return (self.dir / "truth").exists() and self.exchange.poll() is None and self.finished()

    def finished(self):
        if not hasattr(self, "summary"):
            self.summary = json.loads(self.exchange.stdout.readline())
        return True

    def stop(self):
        """Lets both recorders and the engine catch up, then proves the run."""
        self.wait("the exchange to finish", self.done, 120)
        time.sleep(1.5)  # Time for a late snapshot request to be answered.
        seen = [0]

        def quiet():
            before, seen[0] = seen[0], self.view().get("published")
            time.sleep(0.3)
            return before == seen[0] and self.view()["ready"]

        self.wait("the engine to catch up", quiet)
        # A recorder that stops politely marks its books unusable. Crash it
        # instead, so the final books can be compared.
        self.kill("A")
        self.kill("B")
        for name in ("engine", "checkpoint"):
            if name in self.up:
                self.up[name].terminate()
                assert self.up[name].wait(10) == 0, f"{name} failed: {self.log()}"
        self.exchange.terminate()
        self.exchange.wait(10)
        self.errors.flush()
        with open(self.dir / "audit", "ab") as audit:
            audit.write(b"half an answer")  # As an engine killed while writing leaves it. Nobody may read it as one.
        out = subprocess.run([self.build / "tool", "verify", "--dir", self.dir], capture_output=True, text=True)
        assert out.stdout, out.stderr
        result = json.loads(out.stdout)
        result["exchange"] = self.summary
        result["stats"] = json.loads((self.dir / "stats").read_text())
        truth = {}
        for line in (self.dir / "truth").read_text().splitlines():
            stream, src, *n = map(int, line.split())
            pairs = [[n[i], n[i + 1]] for i in range(0, len(n), 2)]
            truth[stream] = {"src": src, "bids": pairs[:25], "asks": pairs[25:]}
        mine = {b.pop("stream"): b for b in result.pop("books")}
        shorten(mine, self.depth)
        shorten(truth, self.depth)
        assert mine == truth, "the engine's final books differ from the exchange's"
        assert result["answers_wrong"] == 0, "a replay gave a different answer"
        self.remember("audit", "board")
        slow = reference.check(self.history)
        shorten(slow["books"], self.depth)
        assert slow["books"] == truth, "the Python version's final books differ"
        assert slow["answers_wrong"] == 0, "the Python version disagrees with a published answer"
        assert slow["answers_false"] == 0, "an answer used prices the exchange never had"
        assert slow["board_late"] == 0, "the board still shows an answer the logs no longer support"
        result["python_agreed_on"] = slow["answers_checked"]
        assert slow["answers_checked"] > 20, "too few answers were checked to mean anything"
        return result

    def remember(self, *more):
        """Gives every log file a second name, so that Python can still read those that are pruned."""
        for file in [*self.dir.glob("[AB]-*.log"), *(self.dir / name for name in more)]:
            kept = self.history / file.name
            if kept.exists() and not kept.samefile(file):
                kept.unlink()  # It was an empty spare. A recorder that starts makes new ones.
            if not kept.exists():
                kept.hardlink_to(file)

    def close(self, keep):
        for p in [*self.up.values(), self.exchange]:
            if p.poll() is None:
                p.kill()
                p.wait()
        self.errors.close()
        if keep:
            print(f"  kept {self.dir}")
        else:
            shutil.rmtree(self.dir)


def shorten(books, depth):
    for book in books.values():
        for side in ("bids", "asks"):
            book[side] = book[side][:depth]


def kill(rig, rnd):
    """Kill any one program, over and over, at random moments. Each engine has other fees than the one before."""
    kills = dict.fromkeys(rig.up, 0)
    while not (rig.dir / "truth").exists():
        name = rnd.choice(list(rig.up))
        time.sleep(rnd.uniform(0.02, 0.15))
        rig.kill(name)
        kills[name] += 1
        time.sleep(rnd.uniform(0, 0.1))
        if name == "engine":
            rig.engine = ["--fees-ppm", ",".join(str(rnd.randrange(10_000)) for _ in range(4))]
        rig.start(name)
        other = {"A": "B", "B": "A"}.get(name)
        if other:  # Only one recorder may be down at a time. Wait for it to be recording again.
            want = f"recorder {name}"
            index = "AB".index(name)
            before = rig.view()["seq"][index]
            rig.wait(want, lambda i=index, b=before: rig.view()["ready"] and rig.view()["seq"][i] > b + 60)
    result = rig.stop()
    assert result["missing"] == 0, f"{result['missing']} messages lost"
    assert min(kills.values()) > 0, kills
    assert " past a checkpoint" in (rig.dir / "stderr").read_text(), "no restart ever used a checkpoint"
    return {"kills": kills, **result}


def lie(rig, rnd):
    """Lose, damage and cut one feed at a time. No wrong price may pass as good."""
    rig.depth = 10  # Kraken's checksum proves ten levels, and only those are priced.
    faults = 0
    while not (rig.dir / "truth").exists():
        name = rnd.choice("AB")
        rig.say(rnd.choice([f"drop {name} {rnd.randint(1, 50)}", f"damage {name}", f"cut {name}"]))
        faults += 1
        time.sleep(0.35)  # Long enough for that copy to notice and refill.
    result = rig.stop()
    assert result["missing"] == 0, f"{result['missing']} messages lost"
    assert result["broken_a"] + result["broken_b"] > 0, "no lost message was ever noticed"
    return {"faults": faults, **result}


def both(rig, rnd):
    """Lose the same messages on both feeds. The loss must be reported, not hidden."""
    rig.depth = 10
    time.sleep(0.5)
    rig.say("drop A 400\ndrop B 400")
    result = rig.stop()
    assert result["missing"] > 0, "messages were lost from both copies and nobody said so"
    assert result["broken_a"] > 0 and result["broken_b"] > 0
    return result


def freeze(rig, rnd):
    """Freeze the engine for two seconds. It must catch up without losing anything."""
    time.sleep(0.5)
    rig.up["engine"].send_signal(signal.SIGSTOP)
    time.sleep(2)
    assert rig.view()["engine_age_ms"] > 1500, "a viewer could not tell the engine was frozen"
    rig.up["engine"].send_signal(signal.SIGCONT)
    result = rig.stop()
    assert result["missing"] == 0 and result["broken_a"] + result["broken_b"] == 0
    return result


def hang(rig, rnd):
    """The feed goes silent but the link stays up. Prices must not stay on show."""
    rig.wait("the exchange to finish", rig.done)
    rig.wait("every venue", lambda: rig.venues() == [4] * 12)
    rig.exchange.send_signal(signal.SIGSTOP)
    rig.wait("old prices to go", lambda: rig.venues() == [0] * 12, 4)
    rig.exchange.send_signal(signal.SIGCONT)
    rig.wait("prices to come back", lambda: rig.venues() == [4] * 12, 20)
    return rig.stop()


def orphan(rig, rnd):
    """One recorder dies, then the other loses its feed. A dead copy must not stay on show."""
    rig.wait("the exchange to finish", rig.done)
    rig.wait("every venue", lambda: rig.venues() == [4] * 12)
    rig.kill("A")
    rig.up.pop("A")
    rig.exchange.kill()
    rig.wait("the dead recorder's prices to go", lambda: rig.venues() == [0] * 12, 5)
    return {}


def header(rig, rnd):
    """Damage the header of a message, not its contents. It must be as loud as any other damage."""
    rig.depth = 10
    rig.wait("both links", lambda: rig.view()["ready"] and min(rig.view()["seq"]) > 60)
    for where in range(28):
        rig.say(f"damage {'AB'[where % 2]} {where}")
        want = where // 2 + 1
        name = "AB"[where % 2]
        rig.wait(
            f"recorder {name} to notice header byte {where}",
            lambda n=name, w=want: (rig.dir / "stderr").read_text().count(f"recorder {n}: damaged") >= w, 5,
        )  # fmt: skip
        time.sleep(0.2)
    return rig.stop()


def last(rig, rnd):
    """Lose the very last messages on both feeds. Nothing later can reveal it, so the count must."""
    rig.depth = 10
    rig.say("last 30")
    rig.wait("the exchange to finish", rig.done)
    time.sleep(1)
    out = subprocess.run([rig.build / "tool", "verify", "--dir", rig.dir], capture_output=True, text=True)
    missing = json.loads(out.stdout)["missing"]
    assert missing == 30, f"30 messages were lost at the end, {missing} were reported"
    return {"missing": missing}


def prune(rig, rnd):
    """Delete old log files all the time, and kill things meanwhile. Nothing still needed may go."""
    rig.history = rig.dir / "all"
    rig.history.mkdir()
    deleted, kills = 0, 0
    while min(rig.view().get("seq", [0])) < rig.count * 0.7:  # Then leave some answers for the replay to check.
        time.sleep(rnd.uniform(0.05, 0.2))
        rig.remember()
        out = subprocess.run([rig.build / "tool", "prune", "--dir", rig.dir], capture_output=True, text=True)
        deleted += json.loads(out.stdout)["deleted"] if out.returncode == 0 else 0
        if rnd.random() < 0.3:
            name = rnd.choice(["engine", "checkpoint", "B"])
            rig.kill(name)
            kills += 1
            if name == "engine" and rnd.random() < 0.5:
                (rig.dir / "checkpoint").unlink(missing_ok=True)  # Then it must start from the base.
            rig.start(name)
    result = rig.stop()
    assert result["missing"] == 0, f"{result['missing']} messages lost"
    assert deleted > 10 and result["answers_too_old"] > 0, "too little was deleted to prove anything"
    assert result["answers_checked"] > 10, "no answer was replayed from the pruned logs"
    return {"deleted": deleted, "kills": kills, **result}


def saved(rig, rnd):
    """A new file is on the disk before it has its name, a finished one at once, the one in use every second.

    The feed never leaves a quiet moment."""
    here = Path(__file__).parent
    recorder = rig.dir / "recorder"  # The real one, but each sync leaves a note beside the file.
    command = ["c++", "-std=c++20", "-O1", "-march=native", "-pthread", "-include", here / "slow_sync.h"]
    subprocess.run([*command, here.parent / "src/recorder.cpp", "-o", recorder], check=True)

    def used(n):
        file = rig.dir / f"A-{n:08}.log"
        return file.exists() and open(file, "rb").read(8) not in (b"", bytes(8))

    rig.wait("a second file", lambda: used(2))
    rig.kill("A")
    command = [recorder, "--name", "A", "--port", rig.port, "--file-mb", "1", "--dir", rig.dir, "--sync-ms", "200"]
    rig.up["A"] = subprocess.Popen(command, stderr=rig.errors)
    first = max(int(file.name[2:10]) for file in rig.dir.glob("A-*.log") if used(int(file.name[2:10])))
    # The killed one may not have saved the file before that. Its successor cannot know, so it does.
    rig.wait("the file before to be saved again", lambda: (rig.dir / f"A-{first - 1:08}.log.synced").exists(), 5)
    late = []
    for n in range(first, first + 6):
        rig.wait(f"file {n + 1}", lambda n=n: used(n + 1))
        start = time.monotonic()
        rig.wait(f"file {n} to be saved", lambda n=n: (rig.dir / f"A-{n:08}.log.synced").exists())
        late.append(round((time.monotonic() - start) * 1000))
        if n > first:  # The very first was there before this recorder.
            assert (rig.dir / f"A-{n + 1:08}.log.new.synced").exists(), (
                f"file {n + 1} had its name before it was on the disk"
            )
            assert (rig.dir / f"A-{n + 1:08}.log.named").exists(), f"the name of file {n + 1} was never saved"
    assert max(late) < 400, f"a finished file waited {max(late)} ms to be saved"
    parts = len(list(rig.dir.glob("A-*.part")))
    assert parts > 2, f"only {parts} files were saved while they were in use"
    return {"saved_after_ms": late, "saved_in_use": parts}


def flood(rig, rnd):
    """Send far more than it can answer one by one. Keep everything, answer with the newest."""
    rig.wait("the exchange to finish", rig.done)
    time.sleep(1)
    # Restart with no checkpoint. Until it has read everything it must not say it is ready.
    before = sum(rig.view()["seq"])
    rig.kill("engine")
    rig.kill("checkpoint")
    (rig.dir / "checkpoint").unlink()
    rig.start("engine")
    rig.start("checkpoint")
    behind = 0
    end = time.monotonic() + 30
    while time.monotonic() < end:
        view = rig.view()
        if sum(view.get("seq", [0])) >= before and view["ready"] and behind:
            break
        if sum(view.get("seq", [0])) < before:
            behind += 1
            assert not view["ready"], "the engine said it was ready while still catching up"
    assert behind, "never saw the engine catching up, so this proved nothing"
    result = rig.stop()
    assert result["missing"] == 0
    return result


TESTS = {
    "kill": (kill, dict(count=150_000, rate=30_000)),
    "lie": (lie, dict(count=150_000, rate=20_000)),
    "both": (both, dict(count=60_000, rate=30_000)),
    "freeze": (freeze, dict(count=100_000, rate=30_000)),
    "hang": (hang, dict(count=20_000, rate=30_000)),
    "orphan": (orphan, dict(count=20_000, rate=30_000)),
    "header": (header, dict(count=250_000, rate=20_000)),
    "last": (last, dict(count=20_000, rate=30_000)),
    "prune": (prune, dict(count=150_000, rate=25_000, file_mb=1)),
    "saved": (saved, dict(count=300_000, rate=5_000, file_mb=1)),
    "flood": (flood, dict(count=300_000, rate=5_000_000)),
}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--tcp", action="store_true", help="link over TCP, not a Unix socket")
    parser.add_argument("--build", type=Path, default=BUILD)
    parser.add_argument("--keep", action="store_true", help="keep each run's logs")
    options = parser.parse_args()
    failed = False
    for name in options.tests or TESTS:
        if name == "saved" and sys.platform != "darwin":
            print(json.dumps({"test": name, "skipped": "only macOS can watch the sync"}), flush=True)
            continue
        test, setup = TESTS[name]
        rig = Rig(seed=options.seed, build=options.build, tcp=options.tcp, **setup)
        try:
            print(json.dumps({"test": name, "passed": True, **test(rig, random.Random(options.seed))}), flush=True)
            rig.close(options.keep)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
            rig.close(True)
    sys.exit(failed)
