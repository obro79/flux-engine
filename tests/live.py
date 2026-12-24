"""Presses both buttons of the live page and checks what it claims against the logs.

    python3 tests/live.py                 every test, about two minutes
    python3 tests/live.py loss            the ones you name
    python3 tests/live.py --build X       against another build

While a test runs, a thread writes down which programs are really alive. At its end
honest() compares that with every state the page was sent. page.js only puts these
states on the screen, so what is checked here is what a visitor reads.
"""

import argparse
import contextlib
import http.client
import json
import os
import resource
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from types import SimpleNamespace

ENGINE = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ENGINE / "live"), str(ENGINE / "tests")]
import show  # noqa: E402
import venue  # noqa: E402
from faults import catch_up  # noqa: E402
from programs import now_ns  # noqa: E402

KILL, STOP, CONT = signal.SIGKILL, signal.SIGSTOP, signal.SIGCONT
PARTS = {"Recorder A": "A", "Recorder B": "B", "Machine 1": "machine1", "Machine 2": "machine2"}


class Visitor:
    """Watches the page as a browser does, with the server in this process."""

    def __init__(self, build, **options):
        self.web = show.serve(0, build, options.get("recording"), 300)
        self.port, self.show, self.run = self.web.server_port, self.web.stage, self.web.stage.run
        self.state, self.states, self.dead, self.left = {"phase": "starting"}, [], {}, False
        for job in (self.follow, self.note_the_dead):
            threading.Thread(target=job, daemon=True).start()
        try:
            self.until("the page to be live", lambda s: s["phase"] == "running")
        except BaseException:
            self.close()
            raise

    def follow(self):
        c = http.client.HTTPConnection("127.0.0.1", self.port)
        c.request("GET", "/live")
        with contextlib.suppress(OSError, http.client.HTTPException):
            for line in c.getresponse():
                if line.startswith(b"data: "):
                    self.state = json.loads(line[6:])
                    self.states.append((time.monotonic(), self.state))

    def note_the_dead(self):
        while not self.left:
            for name in (*PARTS.values(), "engine"):
                self.dead.setdefault(name, []).append((time.monotonic(), not self.run.alive(name)))
            time.sleep(0.02)

    def was_dead(self, name, t, seconds):
        """All the time from so many seconds before t until a moment after it."""
        around = [dead for at, dead in self.dead[name] if t - seconds < at < t + 0.1]
        return len(around) > 2 and all(around)

    def until(self, what, test, seconds=60):
        end = time.monotonic() + seconds
        while not test(self.state):
            assert time.monotonic() < end, f"timed out waiting for {what}: {self.state}"
            assert self.state["phase"] != "ended", f"it ended while waiting for {what}: {self.state}"
            time.sleep(0.02)
        return self.state

    def press(self, what, to):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        c.request("POST", "/break", json.dumps({"what": what, "to": to}), {"Content-Type": "application/json"})
        r = c.getresponse()
        return r.status, r.read()

    def kill(self, side):
        code, body = self.press("kill", side)
        assert code == 200, body
        self.until("the press to show", lambda s: s["moments"][side]["busy"])

    def over(self, side):
        return self.until(f"the end of killing the {side}", lambda s: not s["moments"][side]["busy"], 150)["moments"][
            side
        ]

    def honest(self):
        """No state calls a part working that was dead, and none says that all is there before it was compared."""
        for t, s in self.states:
            if s["phase"] != "running":
                continue
            for part in (p for side in s["parts"].values() for p in side):
                if self.was_dead(PARTS[part["name"]], t, 0.7):
                    assert part["state"] == "Stopped" and part.get("share") is None, f"{part} was dead"
            if self.was_dead("engine", t, 1.5):
                assert s["engine"] == "Stopped" and s["market"] is None, "prices of a dead engine"
            for m in s["moments"].values():
                sure = "is missing" in m["text"]
                assert sure == (m["tone"] == "good"), m
                assert not sure or m["first_ms"] > 0, m
            assert not s["market"] or s["market"]["wrong"] == 0, s["market"]

    def close(self):
        self.left = True
        run = self.run
        self.show.close()
        self.web.shutdown()
        self.web.server_close()
        assert all(p.poll() is not None for p in run.up.values()), "a program was left running"
        assert not run.dir.exists(), "the logs were left behind"


def truth(run, name):
    """What the log of one machine says, replayed from nothing: (reply of the audit, the replay)."""
    folder = Path(tempfile.mkdtemp(dir=run.dir))
    (folder / "log").symlink_to(run.released[name].folder)
    rig = SimpleNamespace(build=run.build, dir=folder)
    return venue.Rig.audit(rig), rig


def buttons(build):
    """Both kills, one during the other. Then all is held still, and the page's numbers must be those of the logs."""
    v = Visitor(build)
    try:
        run, leader = v.run, v.run.leader()
        v.kill("recorder")
        assert v.press("kill", "recorder")[0] == 409, "a second kill was allowed"
        assert v.press("coin", "ETH")[0] == 409, "the coin changed while recorder A was dead"
        v.kill("leader")
        a, b = v.over("recorder"), v.over("leader")
        assert "Recorder A is back" in a["text"] and "both logs agree" in b["text"], (a, b)
        assert run.leader() not in (leader, None), "the same machine leads"
        shown = {p["state"] for side in v.state["parts"].values() for p in side}
        assert shown <= {"Working", "Leading", "Following"}, shown

        # The coin.
        assert v.press("coin", "ETH")[0] == 200
        s = v.until("ETH", lambda s: s["coin"] == "ETH" and s["market"])
        assert s["market"]["order"] == 10 and 13_000 < s["market"]["cost"] < 17_000, s["market"]
        end = time.monotonic() + 1
        while time.monotonic() < end:  # Asking the engine must not disturb what the page looks at.
            run.view()

        # The exchange stops, so the engine's last answer must be the end of both logs.
        run.signal("exchange", STOP)
        catch_up(run)
        for name in "AB":  # Or they would notice the silence, and take back every book.
            run.signal(name, STOP)
        time.sleep(0.4)
        shown, eth = v.state["market"], run.view()["quotes"][1]
        v.until("the prices to go", lambda s: s["market"] is None, 5)
        silent = lambda s: {p["state"] for p in s["parts"]["recorder"]} == {"Saving nothing"}  # noqa: E731
        v.until("the recorders to look silent", silent, 5)
        found = run.tool("verify", 60)
        assert found["missing"] == 0 and found["answers_wrong"] == 0 and found["answers_checked"] > 0, found
        books = {b["stream"]: b for b in found["books"]}
        for i, at in enumerate(shown["venues"]):
            best = books[i * 12 + 1]["bids"][0][0] / 1e8, books[i * 12 + 1]["asks"][0][0] / 1e8
            assert (at["bid"], at["ask"]) == best, f"the page showed {at}, the logs say {best}"
        assert abs(eth["buy_cost"] - shown["cost"]) < 1e-6, (eth, shown)

        # The traders stop, so the other side is still too.
        run.signal("traders", STOP)
        time.sleep(2)
        s = v.state
        for part in s["parts"]["leader"]:
            said, rig = truth(run, PARTS[part["name"]])
            assert part["entries"] == said["commands"], (part, said)
            told = sum(f.stat().st_size for f in run.dir.glob("told-*")) // venue.REPORT.size
            assert 0 <= sum(map(len, rig.reports.values())) - told < 100, "the traders miss more than the last fills"
            for i, side in enumerate(("bids", "asks")):
                levels = sorted(([p, q] for kind, p, q in rig.book if kind == i), reverse=not i)[:5]
                assert s["venue"][side] == levels, (side, s["venue"][side], levels)
            trades = [(c[1], *c[4:6]) for c in venue.CHANGE.iter_unpack(rig.changes) if c[0]][::-1][:10]
            assert [(t["side"], t["price"], t["quantity"]) for t in s["venue"]["trades"]] == trades
        assert s["venue"]["took_us"]["half"] is None, "how fast traders are answered, when there are none"
        v.honest()
        ms = {"recorder_ms": round(a["first_ms"], 1), "leader_ms": round(b["first_ms"])}
        return {**ms, "answers": found["answers_checked"]}
    finally:
        v.close()


def outside(build):
    """Parts die or freeze and nobody pressed a button. The page says so, and the buttons refuse."""
    v = Visitor(build)
    try:
        run = v.run

        def state(name):
            return next(p["state"] for side in v.state["parts"].values() for p in side if PARTS[p["name"]] == name)

        run.signal("B", STOP)
        v.until("the frozen recorder to show", lambda s: state("B") == "Saving nothing", 5)
        run.signal("B", CONT)
        v.until("it to work again", lambda s: state("B") == "Working", 5)
        run.signal("B", KILL)
        v.until("the dead recorder to show", lambda s: state("B") == "Stopped", 5)
        assert v.press("kill", "recorder")[0] == 409, "the last recorder could be killed"
        run.signal("engine", STOP)
        v.until("the frozen engine to show", lambda s: s["engine"] == "Not answering" and s["market"] is None, 5)
        run.signal("engine", KILL)
        v.until("the dead engine to show", lambda s: s["engine"] == "Stopped", 5)
        other = show.OTHER[run.leader()]
        run.signal(other, STOP)
        v.until("the frozen machine to show", lambda s: state(other) == "Catching up", 5)
        run.signal(other, KILL)
        v.until("the dead machine to show", lambda s: state(other) == "Stopped", 5)
        assert v.press("kill", "leader")[0] == 409, "the last machine could be killed"
        run.signal(run.leader(), STOP)
        v.until("the book to go", lambda s: s["venue"] is None, 5)
        assert "Leading" not in {p["state"] for p in v.state["parts"]["leader"]}, v.state["parts"]
        time.sleep(1)
        v.honest()
        return {}
    finally:
        v.close()


def loss(build):
    """Something really is lost. The page has to say how much, on either side."""
    v = Visitor(build)
    try:
        run = v.run
        v.kill("recorder")
        v.until("the first check", lambda s: s["moments"]["recorder"]["tone"] == "good")
        run.say("drop B 50")  # Recorder A is dead, so nobody has these.
        a = v.over("recorder")
        assert (a["tone"], a["text"].split()[0]) == ("bad", "50"), a

        v.kill("leader")
        v.until("the first check", lambda s: s["moments"]["leader"]["tone"] == "good")
        with open(run.dir / "told-2", "r+b") as f:  # As if a trader had been told something else once.
            f.seek(5 * venue.REPORT.size + 40)
            byte = f.read(1)[0]
            f.seek(-1, os.SEEK_CUR)
            f.write(bytes([byte ^ 1]))
        b = v.over("leader")
        assert (b["tone"], b["text"].split()[0]) == ("bad", "1"), b
        v.honest()
        return {"said": [a["text"], b["text"]]}
    finally:
        v.close()


def slow(build):
    """The engine stands still for 0.4 s, again and again. The slowest answers have to be in the 99% of the page.
    look.cpp also reports the answers that it does not measure, with both times. They say how slow it really was."""
    v = Visitor(build)
    try:
        run, everything, seen = v.run, [], now_ns()
        run.delays = []
        for _ in range(10):
            for sign in (STOP, CONT):
                run.signal("engine", sign)
                time.sleep(0.4)
            new = [a for a in run.answers if a[1] > seen]
            seen = max(a[1] for a in new)
            everything += [(a[1] - a[0]) / 1000 for a in new]
        everything, measured = sorted(everything), sorted(run.delays)
        ms = [round(all_[len(all_) * 99 // 100] / 1000) for all_ in (everything, measured)]
        late = [round(100 * sum(d > 100_000 for d in all_) / len(all_)) for all_ in (everything, measured)]
        assert ms[1] > ms[0] * 0.7 and late[1] > late[0] / 2 > 5, f"all against measured: 99% {ms} ms, slow {late}%"
        shown = v.until("the figures", lambda s: s["market"])["market"]["delay_us"]["most"]
        assert shown > ms[0] * 700, f"the page says {shown} us, it was {ms[0]} ms"
        return {"99%_ms": ms, "over_100ms_%": late}
    finally:
        v.close()


def unproven(build):
    """While no check covers the kill, the page does not say that nothing is missing, however long that takes."""
    v = Visitor(build)
    try:
        run, before, go = v.run, now_ns(), threading.Event()
        real_time, real_check = run.spoken_since, run.check_told
        run.spoken_since = lambda: before  # The checker works, but vouches only for what came before the kill.
        run.check_told = lambda machines: go.wait(30) and real_check(machines)  # This one hangs.
        v.kill("recorder")
        v.kill("leader")
        v.until("both new answers", lambda s: all(m["first_ms"] for m in s["moments"].values()))
        end = time.monotonic() + 3
        while time.monotonic() < end:
            assert {m["tone"] for m in v.state["moments"].values()} == {"mend"}, v.state["moments"]
            time.sleep(0.05)
        run.spoken_since = real_time
        go.set()
        assert v.over("recorder")["tone"] == v.over("leader")["tone"] == "good", v.state["moments"]
        v.honest()
        return {}
    finally:
        v.close()


def recording(build):
    """A recording is played in the place of the fake exchange. The one used here is of the fake exchange itself."""
    with tempfile.TemporaryDirectory(prefix="flux-live-") as folder:
        v = Visitor(build)
        try:
            time.sleep(8)
            for path in sorted(v.run.dir.glob("A-*.log")):
                shutil.copy(path, folder)
        finally:
            v.close()
        v = Visitor(build, recording=Path(folder))
        try:
            assert v.state["recorded"], "the page calls recorded prices made up"
            v.kill("recorder")
            a = v.over("recorder")
            assert a["tone"] == "good" and "stays off" in a["text"], a
            with contextlib.suppress(AssertionError):
                v.until("the end", lambda s: s["phase"] == "ended")
            assert v.state["why"] == "The recording is over.", v.state
            v.honest()
            return {"first_ms": round(a["first_ms"], 1)}
        finally:
            v.close()


def stops(build):
    """Ctrl-C, nobody watching, and kill -9 of the page's own server. Nothing is left, in memory or on the disk."""
    seen = {}
    for how in ("ctrl-c", "nobody", "kill -9"):
        with tempfile.TemporaryDirectory(prefix="flux-live-") as folder:
            idle = "1" if how == "nobody" else "300"
            program = subprocess.Popen(
                [sys.executable, ENGINE / "live/show.py", "--build", build, "--port", "0", "--idle", idle],
                stdout=subprocess.PIPE, text=True, env=os.environ | {"TMPDIR": folder}, start_new_session=True,
            )  # fmt: skip
            try:
                assert program.stdout.readline().startswith("open http://127.0.0.1:")
                group = {line.split()[1] for line in processes() if folder in line} - {str(program.pid)}
                assert group, "none of the programs was found"
                began = time.monotonic()
                if how != "nobody":
                    program.send_signal(signal.SIGINT if how == "ctrl-c" else KILL)
                assert program.wait(20) == (-KILL if how == "kill -9" else 0)
                while left := [p for p in processes() if p.split()[1] in group or folder in p] + os.listdir(folder):
                    assert time.monotonic() - began < 20, f"left after {how}: {left}"
                    time.sleep(0.1)
                seen[how] = round(time.monotonic() - began, 1)
            finally:
                program.kill()
                program.wait()
    return {"seconds": seen}


def processes():
    """Each as "pid group command"."""
    out = subprocess.run(["ps", "-A", "-ww", "-o", "pid=,pgid=,command="], capture_output=True, text=True, check=True)
    return out.stdout.splitlines()


TESTS = {test.__name__: test for test in (buttons, outside, loss, slow, unproven, recording, stops)}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--build", type=Path, default=ENGINE / "build")
    options = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))
    failed = False
    for name in options.tests or TESTS:
        began = time.monotonic()
        try:
            result = {"passed": True, **TESTS[name](options.build.resolve())}
        except Exception as error:
            failed, result = True, {"passed": False, "why": f"{type(error).__name__}: {error}"}
        print(json.dumps({"test": name, "seconds": round(time.monotonic() - began), **result}), flush=True)
    sys.exit(failed)
