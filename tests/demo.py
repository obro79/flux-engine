"""Presses every button on the break-it page's server and checks what it claims.

python3 tests/demo.py            against build/
python3 tests/demo.py --build X  against another build, such as one with a bug planted in it
"""

import argparse
import http.client
import json
import subprocess
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "demo"))
import server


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
        for line in c.getresponse():
            if line.startswith(b"data: "):
                self.state = json.loads(line[6:])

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
        return r.status, r.read()

    def press(self, what, to):
        time.sleep(server.GAP + 0.02)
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
            took = f.get("recovered_ms") or f.get("within_ms")
            assert took, f"no recovery time: {f}"
            out[f"{what} {to}"] = round(took)
        if to in ("A", "B") and what != "rate":
            assert f["proof"]["only_b" if to == "A" else "only_a"] > 0, f"the fault did nothing: {f}"
    assert v.state["total"]["lost"] == 0
    return {"recovery_ms": out}


def real_loss(v):
    """Drop the same messages on both feeds. Exactly that many are reported lost, once."""
    f = v.break_it("drop", "both")
    assert f["proof"]["lost_here"] == server.DROP, f
    f = v.break_it("cut", "A")
    assert f["proof"]["lost_here"] == 0, f
    assert v.state["total"]["lost"] == server.DROP, v.state["total"]
    return {}


def truthful_now(v):
    """While something is broken the page says so, and a second press on it is refused."""
    v.press("kill", "engine")
    s = v.until("a dead engine", lambda s: s["parts"]["engine"] == "dead", 2)
    s = v.until("the delay to grow", lambda s: s["behind_ms"] > 1000, 3)
    assert s["saving"] is None, "a stale count was shown as the recorders' speed"
    assert v.press("cut", "A")[0] == 409 and v.press("freeze", "engine")[0] == 409
    v.until("recovery", lambda s: all(f["step"] == "done" for f in s["faults"]))
    v.press("freeze", "engine")
    v.until("a frozen engine", lambda s: s["parts"]["engine"] == "frozen", 2)
    v.until("recovery", lambda s: all(f["step"] == "done" for f in s["faults"]))
    v.press("kill", "A")
    v.press("kill", "B")
    v.until("both dead", lambda s: s["parts"]["A"] == s["parts"]["B"] == "dead", 2)
    s = v.until("recovery", lambda s: all(f["step"] == "done" for f in s["faults"]))
    assert s["total"]["lost"] > 0, "both recorders were dead and nothing was called lost"
    return {"lost_with_both_dead": s["total"]["lost"]}


def two_at_once(v):
    """Kill the engine while a recorder is dead. The recorder's time may then only be given as a limit."""
    v.press("kill", "A")
    time.sleep(1)
    v.press("kill", "engine")
    s = v.until("recovery", lambda s: len(s["faults"]) == 2 and all(f["step"] == "done" for f in s["faults"]))
    a = next(f for f in s["faults"] if f["to"] == "A")
    assert "recovered_ms" not in a and a["within_ms"] > 500, f"timed with an engine that was down: {a}"
    assert s["total"]["lost"] == 0, s["total"]
    return {}


def by_itself(v):
    """A program that dies without a press is shown too."""
    v.stage.run.up["B"].kill()
    s = v.until("the crash to show", lambda s: s["faults"] and s["faults"][0]["step"] == "done")
    assert s["faults"][0]["what"] == "crash" and s["faults"][0]["to"] == "B", s["faults"]
    assert s["faults"][0]["proof"]["lost_here"] == 0
    return {}


def next_run(v):
    """Totals carry over when a run ends, and the old logs are deleted."""
    v.break_it("drop", "both")
    old, sent = v.stage.run.dir, v.state["total"]["sent"]
    v.stage.run.began = 0
    s = v.until("a second run", lambda s: s.get("run") == 2 and s["phase"] == "running")
    assert s["total"]["lost"] == server.DROP and s["total"]["sent"] >= sent, s["total"]
    assert not old.exists()
    return {}


def limits(v):
    """Presses are limited, and so is the number of viewers."""
    v.stage.presses.extend([time.monotonic()] * server.PER_MINUTE)
    assert v.press("kill", "A")[0] == 409
    v.stage.viewers = server.VIEWERS
    assert v.ask("GET", "/live")[0] == 503
    v.stage.viewers = 1
    return {}


TESTS = {
    f.__name__: f for f in (bad_input, one_part, real_loss, truthful_now, two_at_once, by_itself, next_run, limits)
}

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
