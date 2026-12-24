"""Presses every button on the break-it page's server and checks what it claims.

python3 tests/demo.py            against build/
python3 tests/demo.py --build X  against another build, such as one with a bug planted in it
"""

import argparse
import http.client
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ENGINE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ENGINE / "demo"))
import faults  # noqa: E402
import programs  # noqa: E402
import server  # noqa: E402
import stage  # noqa: E402


class Visitor:
    def __init__(self, build):
        self.server = server.serve(0, build)
        self.port, self.stage = self.server.server_port, self.server.stage
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.state = {"phase": "starting"}
        threading.Thread(target=self.follow, daemon=True).start()
        self.until("a first check", lambda s: s["phase"] == "running")

    def follow(self):
        c = http.client.HTTPConnection("127.0.0.1", self.port)
        c.request("GET", "/live")
        try:
            for line in c.getresponse():
                if line.startswith(b"data: "):
                    self.state = json.loads(line[6:])
        except (OSError, http.client.HTTPException):
            pass  # The server was stopped.

    def until(self, what, test, seconds=60):
        end = time.monotonic() + seconds
        while not test(self.state):
            assert time.monotonic() < end, f"timed out waiting for {what}: {self.state}"
            time.sleep(0.02)
        return self.state

    def ask(self, method, path, body=None, **headers):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        c.request(method, path, body, {"Content-Type": "application/json", **headers})
        r = c.getresponse()
        return r.status, r.read() if r.length is not None else b""  # /live has no end to read to.

    def press(self, what, to):
        time.sleep(stage.GAP + 0.02)
        return self.ask("POST", "/break", json.dumps({"what": what, "to": to}))

    def fault(self, number):
        return next(f for f in self.state["faults"] if f["id"] == number)

    def break_it(self, what, to):
        code, body = self.press(what, to)
        assert code == 200, body
        number = json.loads(body)["id"]
        self.until(f"{what} {to}", lambda s: any(f["id"] == number and f["step"] == "done" for f in s["faults"]))
        f = self.fault(number)
        assert not f.get("failed"), f
        assert f["proof"]["answers_wrong"] == 0, f"wrong answers shown: {f['proof']}"
        assert f["proof"]["answers_checked"] > 0, f
        return f

    def close(self):
        children = list(self.stage.run.up.values()) if self.stage.run else []
        folder = self.stage.run.dir if self.stage.run else None
        self.stage.close()
        self.server.shutdown()
        self.server.server_close()
        assert all(p.poll() is not None for p in children), "a program was left running"
        assert not folder or not folder.exists(), "the logs were left behind"


def bad_input(v):
    """Nothing outside the fixed lists is accepted, and no other website can press buttons."""
    before = v.stage.made
    good = json.dumps({"what": "kill", "to": "A"})
    for what, to in [
        ("kill", "exchange"), ("kill", "A; touch /tmp/x"), ("kill", "both"), ("rate", "999999999"), ("rate", "1e9"),
        ("rate", "2000\ncut A"), ("cut", "C"), ("cut", "A\ncut B"), ("drop", ""), ("freeze", "A"), ("crash", "A"),
        ("", ""), (["kill"], "A"), ("kill", {"A": 1}), (None, None),
    ]:  # fmt: skip
        assert v.press(what, to)[0] == 400, (what, to)
    for body in ("", "{", "[]", "3", '{"what":"kill"}', "[" * 199, "x" * 201):
        assert v.ask("POST", "/break", body)[0] == 400, body
    assert v.ask("POST", "/break", good, Host="evil.example")[0] == 403
    assert v.ask("POST", "/break", good, Origin="http://evil.example")[0] == 403
    assert v.ask("POST", "/break", good, **{"Content-Type": "text/plain"})[0] == 400
    assert v.ask("GET", "/", Host="evil.example")[0] == 403
    # A picture on another website can ask for a page without naming itself. The browser still says so.
    for site in ("cross-site", "same-site"):
        assert v.ask("GET", "/live", **{"Sec-Fetch-Site": site})[0] == 403
        assert v.ask("POST", "/break", good, **{"Sec-Fetch-Site": site})[0] == 403
    for path in ("/server.py", "/../server.py", "/fonts/../../README.md", "/%2e%2e/server.py", "/page.html"):
        assert v.ask("GET", path)[0] == 404, path
    for path in server.FILES:
        assert v.ask("GET", path)[0] == 200, path
    assert v.stage.made == before, "a refused request broke something"
    return {}


def one_part(v):
    """Break each part alone. It recovers, nothing is lost and nothing is wrong."""
    out = {}
    for what, to in [
        ("kill", "A"), ("kill", "B"), ("kill", "engine"), ("freeze", "engine"), ("cut", "A"), ("cut", "B"),
        ("damage", "A"), ("damage", "B"), ("drop", "A"), ("drop", "B"), ("rate", "10000"), ("rate", "50000"),
    ]:  # fmt: skip
        f = v.break_it(what, to)
        assert f["proof"]["lost_here"] == 0, f
        if what == "rate":
            assert f["fastest"] > 0.7 * int(to), f
        else:
            key = "noticed_ms" if what == "drop" else "recovered_ms"
            assert 0 < f[key] < 2000, f"{f}"
            out[f"{what} {to}"] = round(f[key], 1)
        if to in ("A", "B") and what != "rate":
            assert f["proof"]["only_b" if to == "A" else "only_a"] > 0, f"the fault did nothing: {f}"
    assert v.state["total"]["lost"] == 0
    return {"ms": out}


def real_loss(v):
    """Drop the same messages on both feeds. Exactly that many are reported lost, once."""
    f = v.break_it("drop", "both")
    assert f["proof"]["lost_here"] == faults.DROP, f
    f = v.break_it("cut", "A")
    assert f["proof"]["lost_here"] == 0, f
    assert v.state["total"]["lost"] == faults.DROP, v.state["total"]
    return {}


def all_done(s):
    return bool(s["faults"]) and all(f["step"] == "done" for f in s["faults"])


def truthful_now(v):
    """While something is broken the page says so, and an old price is called old."""
    v.press("kill", "engine")
    s = v.until("a dead engine", lambda s: s["parts"]["engine"] == "dead" and s["behind_ms"] > 1000, 4)
    assert s["price_old"] and min(s["saving"]) > 1000, s  # The recorders are timed by their own logs.
    assert v.press("freeze", "engine")[0] == 409
    v.until("recovery", all_done)
    v.press("freeze", "engine")
    v.until("a frozen engine", lambda s: s["parts"]["engine"] == "frozen" and s["price_old"], 2)
    s = v.until("recovery", all_done)
    assert not s["price_old"]
    v.press("kill", "A")
    v.press("kill", "B")
    # The engine is fine here, and says it is 50 ms behind at most if you ask only it.
    s = v.until("both dead", lambda s: s["parts"]["A"] == s["parts"]["B"] == "dead" and s["behind_ms"] > 700, 2)
    assert s["price_old"] and s["parts"]["engine"] == "ok", s
    s = v.until("recovery", all_done)
    assert s["total"]["lost"] > 0, "both recorders were dead and nothing was called lost"
    return {"lost_with_both_dead": s["total"]["lost"]}


def blame(v):
    """A loss is put on one line only, and that line names everything that overlapped."""
    v.press("drop", "both")
    v.press("kill", "engine")
    v.until("both proofs", lambda s: len(s["faults"]) == 2 and all_done(s))
    v.press("kill", "A")
    v.press("kill", "B")
    s = v.until("both proofs", lambda s: len(s["faults"]) == 4 and all_done(s))
    lines = [(f["what"], f["to"], f["proof"]["lost_here"]) for f in s["faults"]]
    assert sum(n for *_, n in lines) == s["total"]["lost"] > faults.DROP, (s["total"], lines)
    assert [f["with"] for f in s["faults"]] == [[3], [4], [1], [2]], s["faults"]
    f = v.break_it("cut", "A")
    assert f["proof"]["lost_here"] == 0 and f["with"] == [], f
    return {}


def two_at_once(v):
    """A recorder is timed by its own log, so a dead engine makes no difference."""
    v.press("kill", "A")
    time.sleep(1)
    v.press("kill", "engine")
    s = v.until("recovery", lambda s: len(s["faults"]) == 2 and all_done(s))
    a = next(f for f in s["faults"] if f["to"] == "A")
    assert 0 < a["recovered_ms"] < 900, a
    assert s["total"]["lost"] == 0, s["total"]
    return {"ms": round(a["recovered_ms"], 1)}


def noticed(v):
    """After a drop the page says when it was noticed, never sooner than the engine did, and claims no repair time."""
    out = []
    for _ in range(4):
        run, stop, seen = v.stage.run, threading.Event(), []

        def follow(run=run, stop=stop, seen=seen):
            while not stop.is_set():
                looked = time.time()
                if s := run.tool("view", 5):
                    seen.append((looked, s["broken"][0]))

        t = threading.Thread(target=follow)
        t.start()
        f = v.break_it("drop", "A")
        stop.set()
        t.join()
        assert "recovered_ms" not in f and "within_ms" not in f, f
        unaware = max(at for at, n in seen if n == seen[0][1])  # The last look that showed no broken list.
        assert f["at"] + f["noticed_ms"] / 1000 > unaware, (f, unaware)
        out.append(round(f["noticed_ms"], 1))
    return {"ms": out}


def by_itself(v):
    """A program that dies without a press is shown too, and the page never stops updating."""
    v.stage.run.up["B"].kill()
    s = v.until("the crash to show", all_done)
    assert s["faults"][0]["what"] == "crash" and s["faults"][0]["to"] == "B", s["faults"]
    assert s["faults"][0]["proof"]["lost_here"] == 0
    v.press("kill", "A")
    v.stage.run.up["exchange"].kill()
    longest, serial, last, end = 0, v.stage.serial, time.monotonic(), time.monotonic() + 60
    while v.state.get("run") != 2 or v.state["phase"] != "running":
        if v.stage.serial != serial:
            serial, last = v.stage.serial, time.monotonic()
        longest = max(longest, time.monotonic() - last)
        assert time.monotonic() < end, v.state
        time.sleep(0.01)
    assert longest < 2, f"no update for {longest:.1f} s"
    ended, killed, _ = v.state["faults"]
    assert ended["what"] == "ended" and ended["to"] == "exchange" and ended["proof"], ended
    assert killed["cut_short"] and killed["step"] == "done" and killed["proof"], killed
    return {}


def hung_recorder(v):
    """A recorder that is up but saves nothing is not called working, and neither is a silent exchange."""
    for name, broken in (("B", ["B"]), ("exchange", ["A", "B"])):
        v.stage.run.signal(name, signal.SIGSTOP)
        try:
            s = v.until(f"{name} to show", lambda s, b=broken: [n for n in "AB" if s["parts"][n] == "silent"] == b, 5)
            # The recorders' ticks go on without the exchange. They must not make the price look fresh.
            assert (s["behind_ms"] > stage.SILENT_MS) == s["price_old"] == (name == "exchange"), s
        finally:
            v.stage.run.signal(name, signal.SIGCONT)
        v.until("all well", lambda s: s["parts"]["A"] == s["parts"]["B"] == "ok", 10)
    return {}


def never_back(v):
    """A recorder that never reconnects is reported as failed, then as not saving. Tried on each feed."""
    source = (ENGINE / "src/recorder.cpp").read_text()
    planted = source.replace("retry = now_ns() + wait;", "retry = now_ns() + 3'600'000'000'000;")
    assert planted != source
    with tempfile.TemporaryDirectory() as temp:
        bad = Path(temp)
        (bad / "recorder.cpp").write_text(planted)
        flags = ["-std=c++20", "-O2", "-march=native", "-pthread", f"-I{ENGINE / 'src'}"]
        subprocess.run(["c++", *flags, bad / "recorder.cpp", "-o", bad / "recorder"], check=True)
        for name in ("exchange", "engine", "tool"):
            (bad / name).symlink_to(v.stage.build / name)
        for side in "AB":
            w = Visitor(bad)
            try:
                w.press("cut", side)
                s = w.until("the end", all_done)
                assert s["faults"][0].get("failed") and "recovered_ms" not in s["faults"][0], s["faults"]
                assert s["parts"][side] == "silent", s["parts"]
            finally:
                w.close()
    return {}


def broken_proof(v):
    """If the checker cannot read a recording, the page says so at once, and again in the totals."""
    with open(v.stage.run.dir / "A-00000001.log", "r+b") as f:
        f.seek(2000)
        byte = f.read(1)
        f.seek(2000)
        f.write(bytes([byte[0] ^ 1]))
    v.until("the page to say so", lambda s: s["unread"], 10)
    v.press("cut", "B")
    s = v.until("the end", all_done)
    assert "proof" not in s["faults"][0], s["faults"]
    v.stage.run.began -= stage.RUN_SECONDS
    s = v.until("a second run", lambda s: s.get("run") == 2 and s["phase"] == "running")
    assert s["total"]["unread"] == 1 and not s["unread"], s
    return {}


def next_run(v):
    """Totals carry over when a run ends, and the old logs are deleted."""
    v.break_it("drop", "both")
    old, sent = v.stage.run.dir, v.state["total"]["sent"]
    v.stage.run.began = 0
    s = v.until("a second run", lambda s: s.get("run") == 2 and s["phase"] == "running")
    assert s["total"]["lost"] == faults.DROP and s["total"]["sent"] >= sent, s["total"]
    assert not old.exists()
    return {}


def run_ends(v):
    """A run ends soon after its limit even if a visitor keeps pressing, and at once if disk runs low."""
    old = stage.RUN_MESSAGES, stage.free
    try:
        stage.RUN_MESSAGES = 20_000  # Lowered to save disk.
        most, end = 0, time.monotonic() + 60
        while v.state.get("run", 1) == 1:
            assert time.monotonic() < end, f"still going after {most} messages"
            most = max(most, v.state["total"]["sent"])
            v.ask("POST", "/break", json.dumps({"what": "rate", "to": "10000"}))
            time.sleep(0.05)
        # One burst may start just before the limit: 10 s at 10,000 a second, then its proof.
        assert most < 20_000 + 10 * 10_000 + 40_000, most
        stage.RUN_MESSAGES = old[0]
        v.until("a second run", lambda s: s["phase"] == "running")
        v.press("kill", "A")
        stage.free = lambda: 0
        s = v.until("a full disk", lambda s: s["phase"] == "full", 10)
        assert s["faults"][0]["cut_short"], s["faults"]
        assert v.stage.run is None
    finally:
        stage.RUN_MESSAGES, stage.free = old
    return {"most": most}


def limits(v):
    """Presses are limited, and so is the number of viewers."""
    v.stage.presses.extend([time.monotonic()] * stage.PER_MINUTE)
    assert v.press("kill", "A")[0] == 409
    v.stage.viewers = server.VIEWERS
    assert v.ask("GET", "/live")[0] == 503
    v.stage.viewers = 1
    return {}


def programs_of(pid, folder):
    """The programs this server started, and any started later in its folder. The exchange is not told the folder."""
    out = subprocess.run(["ps", "-axo", "pid=,ppid=,command="], capture_output=True, text=True).stdout
    rows = [line.split(None, 2) for line in out.splitlines()]
    return {int(p) for p, parent, command in rows if int(parent) == pid or folder in command} - {pid}


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False


def stop_while(build, press, wait, signals):
    """Runs the real server, presses something, stops it, and returns what is left."""
    temp = tempfile.mkdtemp(prefix="demo-test-")
    p = subprocess.Popen(
        [sys.executable, ENGINE / "demo/server.py", "--port", "0", "--build", build], stdout=subprocess.PIPE, text=True,
        env={**os.environ, "TMPDIR": temp}, start_new_session=True,
    )  # fmt: skip
    v = Visitor.__new__(Visitor)
    v.port, v.state = int(p.stdout.readline().rsplit(":", 1)[1]), {"phase": "starting"}
    threading.Thread(target=v.follow, daemon=True).start()
    ours = set()
    try:
        v.until("a first check", lambda s: s["phase"] == "running")
        ours = programs_of(p.pid, temp)
        assert len(ours) >= 6, ours  # Five programs and the helper.
        if press:
            assert v.press(*press)[0] == 200
        time.sleep(wait)
    finally:
        for s in signals:
            p.send_signal(s)
            time.sleep(0.005)
        p.wait(30)
        # A normal stop is clean by the time it is over. Only after kill -9 is there a helper to wait for.
        end = time.monotonic() + (3 if signal.SIGKILL in signals else 0)
        while True:
            left = {n for n in ours | programs_of(p.pid, temp) if alive(n)}, list(Path(temp).rglob("*"))
            if left == (set(), []) or time.monotonic() > end:
                break
            time.sleep(0.1)
        for n in left[0]:
            os.kill(n, signal.SIGKILL)
        shutil.rmtree(temp, ignore_errors=True)
    return len(left[0]), len(left[1])


def leaves_nothing(v):
    """However the server stops, no program and no file is left."""
    ways = {
        "stopped": (signal.SIGTERM,), "ctrl-c": (signal.SIGINT,), "stopped twice": (signal.SIGTERM, signal.SIGTERM),
        "window closed": (signal.SIGHUP,), "quit": (signal.SIGQUIT,), "kill -9": (signal.SIGKILL,),
    }  # fmt: skip
    for name, signals in ways.items():
        left = stop_while(v.stage.build, None, 0, signals)
        assert left == (0, 0), f"{name}: {left[0]} programs and {left[1]} files left"
    run = v.stage.run
    v.stage.close()
    for start in (lambda: run.start("A"), lambda: run.tool("view", 5)):
        try:
            start()
            raise AssertionError("a program was started after the end")
        except programs.Ended:
            pass
    # A killed recorder is started again 2 seconds after the press. Stop right around then.
    for i in range(10):
        left = stop_while(v.stage.build, ("kill", "A"), 1.98 + i * 0.004, (signal.SIGTERM,))
        assert left == (0, 0), f"stopped mid kill: {left[0]} programs and {left[1]} files left"
    return {}


TESTS = {
    f.__name__: f
    for f in (
        bad_input, one_part, real_loss, truthful_now, blame, two_at_once, noticed, by_itself, hung_recorder,
        never_back, broken_proof, next_run, run_ends, limits, leaves_nothing,
    )
}  # fmt: skip

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--build", type=Path, default=Path(__file__).resolve().parent.parent / "build")
    options = parser.parse_args()
    if missing := [t for t in options.tests if t not in TESTS]:
        parser.error(f"no test called {', '.join(missing)}")
    failed = False
    for name in options.tests or TESTS:
        visitor = None
        try:
            visitor = Visitor(options.build.resolve())
            result = TESTS[name](visitor)
            print(json.dumps({"test": name, "passed": True, **result}), flush=True)
        except (Exception, subprocess.SubprocessError) as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
        finally:
            if visitor:
                visitor.close()
    sys.exit(failed)
