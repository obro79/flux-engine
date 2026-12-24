"""Presses every button on the break-it page's server and checks what it claims.

python3 tests/demo.py            against build/
python3 tests/demo.py --build X  against another build, such as one with a bug planted in it

After each test, every state the server sent goes through the page's own script
(demo/page_words.mjs), and honest_page checks what a visitor would have read.
"""

import argparse
import contextlib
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
from types import SimpleNamespace

ENGINE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ENGINE / "demo"))
import faults  # noqa: E402
import programs  # noqa: E402
import server  # noqa: E402
import stage  # noqa: E402


class Visitor:
    left = False

    def __init__(self, build):
        self.server = server.serve(0, build)
        self.port, self.stage = self.server.server_port, self.server.stage
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.state, self.states = {"phase": "starting"}, []
        threading.Thread(target=self.follow, daemon=True).start()
        self.until("a first check", lambda s: s["phase"] == "running")

    def follow(self):
        while not self.left:  # A browser connects again too.
            c = http.client.HTTPConnection("127.0.0.1", self.port)
            with contextlib.suppress(OSError, http.client.HTTPException):
                c.request("GET", "/live")
                for line in c.getresponse():
                    if line.startswith(b"data: "):
                        self.state = json.loads(line[6:])
                        self.states.append(self.state)
            time.sleep(0.1)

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

    def hit(self, what, to):
        """A press that must be accepted."""
        code, body = self.press(what, to)
        assert code == 200, (what, to, body)
        return json.loads(body)["id"]

    def fault(self, number):
        return next(f for f in self.state["faults"] if f["id"] == number)

    def break_it(self, what, to):
        number = self.hit(what, to)
        self.until(f"{what} {to}", lambda s: any(f["id"] == number and f["step"] == "done" for f in s["faults"]))
        f = self.fault(number)
        assert not f.get("failed"), f
        assert f["covered"] and f["proof"]["answers_wrong"] == 0, f"wrong answers shown: {f['proof']}"
        assert f["proof"]["answers_checked"] > 0, f
        return f

    def close(self):
        self.left = True
        children = list(self.stage.run.up.values()) if self.stage.run else []
        folder = self.stage.run.dir if self.stage.run else None
        self.stage.close()
        self.server.shutdown()
        self.server.server_close()
        assert all(p.poll() is not None for p in children), "a program was left running"
        assert not folder or not folder.exists(), "the logs were left behind"


def read_page(*states):
    """What the page says after each of these states from the server. The text "gone" is a lost connection."""
    lines = "\n".join(s if isinstance(s, str) else json.dumps(s) for s in states)
    out = subprocess.run(
        ["node", ENGINE / "demo/page_words.mjs"], input=lines, capture_output=True, text=True, check=True
    )
    return [json.loads(line) for line in out.stdout.splitlines()]


def honest_page(states):
    """The page never says all is well unless this very state proves it, and never prints half a sentence."""
    for s, page in zip([*states, None], read_page(*states, "gone"), strict=True):
        text, running = (
            json.dumps(page),
            s and s["phase"] == "running",
        )  # The very first state says nothing but its phase.
        parts = [page[p] for p in ("partA", "partB", "partEngine")]
        assert not any(word in text for word in ("undefined", "NaN", "Infinity", "null messages", "null ms")), text
        if not running:
            assert "Working" not in parts and page["cost"][0] == page["behind"] == page["rate"] == "–", (s, page)
        elif (s["behind_ms"] or 0) > stage.OLD_MS or s["parts"]["engine"] != "ok":
            assert page["cost"][1] == "old", (s, page)
        if page["lost"][1] == "good":
            assert running and s["age_s"] <= stage.FRESH and s["total"]["lost"] == 0, (s, page)
            assert all(f["step"] == "done" and f["covered"] for f in s["faults"]), (s, page)
        for f, line in zip(s.get("faults", ()) if s else (), page["lines"], strict=False):
            if "None were lost" in line or "No more were lost" in line:
                assert f["covered"] and f["proof"]["lost_here"] == 0, (f, line)
            if f["step"] == "done" and not f["covered"]:
                assert "cannot say" in line or "there may be more" in line, (f, line)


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


def late_copy(v):
    """A drop on one feed loses nothing, even if the other recorder is a second behind at that moment."""
    v.stage.run.signal("B", signal.SIGSTOP)
    try:
        number = v.hit("drop", "A")
        time.sleep(1.5)
    finally:
        v.stage.run.signal("B", signal.SIGCONT)
    v.until("the proof", all_done)
    assert v.fault(number)["proof"]["lost_here"] == 0, v.fault(number)
    assert not any(s["total"]["lost"] for s in v.states if "total" in s), "called lost when it was only late"
    return {}


def all_done(s):
    return bool(s["faults"]) and all(f["step"] == "done" for f in s["faults"])


def truthful_now(v):
    """While something is broken the page says so, and an old price is called old."""
    v.until("a steady rate", lambda s: s["saving"] and min(s["saving"]) > 1500)
    v.hit("kill", "engine")
    s = v.until("a dead engine", lambda s: s["parts"]["engine"] == "dead" and s["behind_ms"] > 1000, 4)
    assert s["price_old"] and min(s["saving"]) > 1000 and not s["sure"], s  # The recorders are timed by their own logs.
    assert v.press("freeze", "engine")[0] == 409
    v.until("recovery", all_done)
    v.hit("freeze", "engine")
    v.until("a frozen engine", lambda s: s["parts"]["engine"] == "frozen" and s["price_old"], 2)
    s = v.until("recovery", all_done)
    assert not s["price_old"]
    v.hit("kill", "A")
    v.hit("kill", "B")
    # The engine is fine here, and says it is 50 ms behind at most if you ask only it.
    s = v.until("both dead", lambda s: s["parts"]["A"] == s["parts"]["B"] == "dead" and s["behind_ms"] > 700, 4)
    assert s["price_old"] and s["parts"]["engine"] == "ok", s
    s = v.until("recovery", all_done)
    assert s["total"]["lost"] > 0, "both recorders were dead and nothing was called lost"
    return {"lost_with_both_dead": s["total"]["lost"]}


def blame(v):
    """A loss is put on one line only, and that line names everything that overlapped."""
    v.hit("drop", "both")
    v.hit("kill", "engine")
    v.until("both proofs", lambda s: len(s["faults"]) == 2 and all_done(s))
    v.hit("kill", "A")
    v.hit("kill", "B")
    s = v.until("both proofs", lambda s: len(s["faults"]) == 4 and all_done(s))
    lines = [(f["what"], f["to"], f["proof"]["lost_here"]) for f in s["faults"]]
    assert sum(n for *_, n in lines) == s["total"]["lost"] > faults.DROP, (s["total"], lines)
    assert [f["with"] for f in s["faults"]] == [[3], [4], [1], [2]], s["faults"]
    f = v.break_it("cut", "A")
    assert f["proof"]["lost_here"] == 0 and f["with"] == [], f
    return {}


def two_at_once(v):
    """A recorder is timed by its own log, so a dead engine makes no difference."""
    v.hit("kill", "A")
    time.sleep(1)
    v.hit("kill", "engine")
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
    """What happens without a press is shown too, and the page never stops updating."""
    v.stage.run.say("drop A 100\ndrop B 100")
    s = v.until("the loss", lambda s: s["total"]["lost"])
    assert [(f["what"], f["proof"]["lost_here"]) for f in s["faults"]] == [("lost", 100)], s["faults"]
    v.stage.run.up["B"].kill()
    s = v.until("the crash to show", lambda s: len(s["faults"]) == 2 and all_done(s))
    assert (s["faults"][0]["what"], s["faults"][0]["to"]) == ("crash", "B"), s["faults"]
    assert s["faults"][0]["proof"]["lost_here"] == 0
    v.stage.run.up["saver"].kill()
    longest, serial, last, end = 0, v.stage.serial, time.monotonic(), time.monotonic() + 60
    while v.state.get("run") != 2 or v.state["phase"] != "running":
        if v.stage.serial != serial:
            serial, last = v.stage.serial, time.monotonic()
        longest = max(longest, time.monotonic() - last)
        assert time.monotonic() < end, v.state
        time.sleep(0.01)
    assert longest < 2, f"no update for {longest:.1f} s"
    f = v.state["faults"][0]
    assert (f["what"], f["to"], f["covered"]) == ("ended", "saver", False), f
    return {}


def cut_short(v):
    """Both recorders are dead and then the run ends at once. The loss cannot show, so the page says that."""
    old = stage.free, stage.RUN_BYTES
    for i, why in enumerate(("disk", "size", "exchange"), 1):
        v.until("a run", lambda s, i=i: s.get("run") == i and s["phase"] == "running")
        v.hit("kill", "A")
        v.hit("kill", "B")
        v.until("both dead", lambda s: s["parts"]["A"] == s["parts"]["B"] == "dead", 2)
        time.sleep(1)
        try:
            if why == "disk":
                stage.free = lambda: 0
            elif why == "size":
                stage.RUN_BYTES = 1
            else:
                v.stage.run.up["exchange"].kill()
            s = v.until("the end", lambda s, i=i: s["phase"] != "running" and s["total"]["unsure"] == i, 10)
            if why == "disk":
                s = v.until("a full disk", lambda s: s["phase"] == "full", 5)
        finally:
            stage.free, stage.RUN_BYTES = old
        ours = [f for f in s["faults"] if f["what"] == "kill"][:2]
        assert not any(f["covered"] or f.get("proof") for f in ours) and s["total"]["lost"] == 0, s
    s = v.until("a run", lambda s: s.get("run") == 4 and s["phase"] == "running")
    assert not s["sure"], "the total cannot be sure again after an end that nobody could check"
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
                w.hit("cut", side)
                s = w.until("the end", all_done)
                assert s["faults"][0].get("failed") and "recovered_ms" not in s["faults"][0], s["faults"]
                assert s["parts"][side] == "silent", s["parts"]
            finally:
                w.close()
    return {}


def broken_proof(v):
    """If a recording cannot be read, nothing is claimed, the run still ends, and the totals say so for good."""
    with open(v.stage.run.dir / "A-00000001.log", "r+b") as f:
        f.seek(2000)
        byte = f.read(1)
        f.seek(2000)
        f.write(bytes([byte[0] ^ 1]))
    v.until("the page to say so", lambda s: s["unread"], stage.FRESH + 5)
    v.hit("cut", "B")
    v.until("the cut to end", lambda s: s["faults"] and s["faults"][0]["step"] == "checking")
    old, stage.LAST_CALL = stage.LAST_CALL, 2
    try:
        v.stage.run.began -= stage.RUN_SECONDS
        s = v.until("a second run", lambda s: s.get("run") == 2 and s["phase"] == "running", 30)
    finally:
        stage.LAST_CALL = old
    assert not s["faults"][0]["covered"] and "proof" not in s["faults"][0], s["faults"]
    assert s["total"]["unsure"] == 1 and not s["unread"] and not s["sure"], s
    return {}


def next_run(v):
    """Totals carry over when a run ends, the old logs are deleted, and the next run counts its own losses."""
    v.break_it("drop", "both")
    old, sent = v.stage.run.dir, v.state["total"]["sent"]
    v.stage.run.began = 0
    s = v.until("a second run", lambda s: s.get("run") == 2 and s["phase"] == "running" and s["sure"])
    assert s["total"]["lost"] == faults.DROP and s["total"]["sent"] >= sent and not s["total"]["unsure"], s["total"]
    assert not old.exists()
    assert v.break_it("drop", "both")["proof"]["lost_here"] == faults.DROP
    assert v.state["total"]["lost"] == 2 * faults.DROP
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
        v.hit("kill", "A")
        stage.free = lambda: 0
        s = v.until("a full disk", lambda s: s["phase"] == "full", 10)
        assert s["faults"][0]["cut_short"], s["faults"]
        assert v.stage.run is None
    finally:
        stage.RUN_MESSAGES, stage.free = old
    return {"most": most}


def nobody_watching(v):
    """With no viewer everything stops."""
    old, stage.IDLE = stage.IDLE, 1
    try:
        v.stage.viewers, v.stage.last_viewer = 0, time.monotonic()
        end = time.monotonic() + 15
        while v.stage.run:
            assert time.monotonic() < end, "still running with nobody watching"
            time.sleep(0.05)
    finally:
        v.stage.viewers, stage.IDLE = 1, old  # The follower was there all along.
    return {}


def slow_engine(v):
    """The engine is not called back while it has only just been started again."""
    run = v.stage.run
    slow = run.dir / "slow-engine"
    slow.write_text(f'#!/bin/sh\nsleep 1\nexec "{v.stage.build}/engine" --dir "{run.dir}" --audit-every 20\n')
    slow.chmod(0o755)
    run.commands["engine"] = [slow]
    f = v.break_it("kill", "engine")
    assert f["recovered_ms"] > 1000, f"called back after {f['recovered_ms']:.0f} ms, after a sleep of 1000 ms"
    return {}


# These use a stand-in for the tool. set("verify", "exit 1") makes every "tool verify" fail until set("verify").


@contextlib.contextmanager
def stand_in(build):
    with tempfile.TemporaryDirectory() as temp:
        here = Path(temp)
        for name in ("exchange", "recorder", "engine"):
            (here / name).symlink_to(build / name)
        tool = here / "tool"
        tool.write_text(
            f'#!/bin/sh\nreal="{build}/tool"\n[ -f "{here}/$1.sh" ] && . "{here}/$1.sh"\nexec "$real" "$@"\n'
        )
        tool.chmod(0o755)

        def change(what, script=None):
            new = here / "new"
            new.write_text(script or "")
            new.rename(here / f"{what}.sh")

        yield here, change


def hung_checker(v, change):
    """A checker that hangs proves nothing, so no zero is green. The run still ends at once, frozen engine or not."""
    change("verify", "exec sleep 300")
    time.sleep(1)
    v.hit("drop", "both")
    s = v.until("the page to say so", lambda s: s["unread"], stage.FRESH + 5)
    assert not s["sure"] and s["faults"][0]["step"] == "checking", s
    change("verify")  # The one that hangs goes on hanging.
    v.hit("freeze", "engine")
    run, free, began = v.stage.run, stage.free, time.monotonic()
    try:
        stage.free = lambda: 0
        while any(run.alive(name) for name in ("exchange", "A", "B", "engine", "saver")):
            assert time.monotonic() < began + 3, "still running 3 s after the disk ran low"
            time.sleep(0.02)
        s = v.until("a full disk", lambda s: s["phase"] == "full", 10)
    finally:
        stage.free = free
    # The last check worked, and came long after the drop was over.
    lost = {f["what"]: (f["covered"], f.get("proof", {}).get("lost_here")) for f in s["faults"]}
    assert lost == {"drop": (True, 100), "freeze": (False, None)} and s["total"]["lost"] == 100, s
    return {}


def late_proof(v, change):
    """While the checker fails nothing is claimed. When it works again, the loss goes to the press that caused it."""
    change("verify", "exit 1")
    drop = v.hit("drop", "both")
    v.until("the page to say so", lambda s: s["unread"] and s["faults"][0]["step"] == "checking", stage.FRESH + 5)
    time.sleep(1)
    assert "proof" not in v.fault(drop) and not v.state["sure"], v.state
    for i in range(stage.LINES - 1):
        v.until("a free part", lambda s, i=i: "AB"[i % 2] not in s["busy"])
        v.hit("cut", "AB"[i % 2])
    assert v.press("cut", "A")[0] == 409, "a line still waiting for its proof would have been dropped"
    change("verify")
    s = v.until("the proofs", lambda s: len(s["faults"]) == stage.LINES and all_done(s))
    assert [f["proof"]["lost_here"] for f in s["faults"]] == [0] * (stage.LINES - 1) + [100], s["faults"]
    return {}


def stale_proof(v, change):
    """A check that read the logs before a drop proves nothing about it, however late its answer comes."""
    change("verify", 'touch "$0.read.$$"; out=$("$real" "$@"); sleep 2; echo "$out"; exit')
    before = set(v.stage.build.glob("tool.read.*"))
    v.until("a check to start", lambda s: set(v.stage.build.glob("tool.read.*")) - before)
    time.sleep(0.5)
    assert v.break_it("drop", "both")["proof"]["lost_here"] == faults.DROP
    return {}


def never_starts(v, change):
    """If no check of a new run ever works, the page says so instead of "Starting a fresh run"."""
    change("verify", "exit 1")
    v.stage.run.began -= stage.RUN_SECONDS
    s = v.until("the page to say so", lambda s: s.get("run") == 2 and s["unread"], 40)
    page = read_page(s)[0]
    assert s["phase"] == "starting" and "cannot say" in page["now"][0], page
    change("verify")
    v.until("the start", lambda s: s["phase"] == "running", 20)
    return {}


def second_look(v, change):
    """A loss seen once and gone in a second look was only a late message."""
    change("verify", 'mv "$0.once" "$0.used" && { "$real" "$@" | sed \'s/"missing":0/"missing":7/\'; exit; }')
    once = v.stage.build / "tool.once"
    once.touch()
    v.until("the bad look", lambda s: not once.exists(), 10)
    checked = v.state["total"]["sent"]
    s = v.until("the next checks", lambda s: s["total"]["sent"] > checked + 8000)
    assert not any(s["total"]["lost"] for s in v.states if "total" in s) and not s["faults"], s
    return {}


def wrong_answers(v, change):
    """Wrong answers reach the page as the number the checker gave."""
    change("verify", '"$real" "$@" | sed \'s/"answers_wrong":0/"answers_wrong":3/\'; exit')
    s = v.until("the number", lambda s: s["total"]["wrong"], 10)
    assert s["total"]["wrong"] == 3 and read_page(s)[0]["wrong"] == ["3", "bad"], s
    return {}


def unreadable_status(v, change):
    """An engine paused while it writes its status cannot be read. The page goes on from its last answer."""
    age = programs.now_ns() / 1e6 + 1e6  # Older than the clock, which is how a time never written reads.
    edits = [
        f's/_age_ms":[0-9.]*/_age_ms":{age:.3f}/g; s/"ready":1/"ready":0/',  # Nothing could be read.
        's/"published"/"unreadable_workers":1,"published"/; s/"ready":1/"ready":0/',  # One worker of two.
        's/{"asset":"BTC"[^}]*}/{"asset":"BTC","unreadable":true,"venues":0}/',  # Only the bitcoin price.
    ]
    edits = [f""""$real" "$@" | sed '{e}'; exit""" for e in edits]
    for script in ("exit 1", """echo '{"unreadable":true}'; exit 1""", *edits):
        v.until("all well", lambda s: s["parts"]["engine"] == "ok")
        change("view", script)
        s = v.until("the engine to show", lambda s: s["parts"]["engine"] == "frozen", 5)
        s = v.until("the price to grow old", lambda s: s["behind_ms"] > 1000, 5)
        assert s["behind_ms"] < 10_000 and s["price_old"] and s["cost"], s
        change("view")
    return {}


# These need nothing running.


def record(seq, t, number, market, kind, length=5):
    head = programs.HEAD.pack(length, 0, seq, t, 0, number, market, kind, 0, 0)
    return head + bytes(length + 7 & ~7)


def reads_log():
    """The log follower counts holes, times the list that mends one, and is loud about a jump."""
    frame, fresh, connect = programs.FRAME, programs.SNAPSHOT, programs.OPEN
    rows = [
        (1, 0xFFFF, connect), (0, 3, fresh), (1, 3, frame), (1, 4, frame), (5, 3, frame), (6, 3, frame),
        (1, 4, fresh), (6, 3, fresh), (9, 3, frame),
    ]  # fmt: skip
    with tempfile.TemporaryDirectory() as temp:
        text = b"".join(record(i, i * 10, n, m, k) for i, (n, m, k) in enumerate(rows, 1))
        path = Path(temp) / "A-00000001.log"
        path.write_bytes(text + bytes(200))
        log = programs.Log(Path(temp), "A")
        log.read()
        assert (log.seq, log.messages, log.skipped, log.opened, log.spoke) == (9, 5, 5, 10, 30), vars(log)
        assert list(log.mended) == [(50, 80)] and log.gaps == {3: 90}, (log.mended, log.gaps)
        path.write_bytes(text + record(11, 110, 10, 3, frame) + bytes(200))
        try:
            programs.Log(Path(temp), "A").read()
            raise AssertionError("a jump in the record numbers passed unseen")
        except RuntimeError:
            pass
        # Longer than one chunk, and then a second file.
        many = b"".join(record(i, i, i, 0, frame) for i in range(1, 3001))
        path.write_bytes(many + b"\xff" * 8 + bytes(200))
        (Path(temp) / "A-00000002.log").write_bytes(record(3001, 9, 3001, 0, frame) + bytes(200))
        log = programs.Log(Path(temp), "A")
        log.read()
        assert (log.seq, log.skipped) == (3001, 0), vars(log)
        # The second record is finished between the two reads. Only the first may be used for now.
        path.write_bytes(record(1, 1, 1, 0, frame) + bytes(200))
        real = os.pread

        def pread(*args):
            before = real(*args)
            path.write_bytes(record(1, 1, 1, 0, frame) + record(2, 2, 2, 0, frame) + bytes(200))
            return before

        log, programs.os.pread = programs.Log(Path(temp), "A"), pread
        try:
            log.read()
            assert log.seq == 1, log.seq
            log.read()
            assert log.seq == 2, log.seq
        finally:
            programs.os.pread = real
    return {}


def pretend_run(**has):
    return SimpleNamespace(ended=threading.Event(), **has)


def facts():
    """Each fact a recovery rests on is needed. The engine's four are taken away one at a time."""
    now = programs.now_ns()
    log = SimpleNamespace(last=now + 3_600_000_000_000)
    good = {"ready": 1, "engine_age_ms": 1, "feed_age_ms": 1}
    looks = [None, good | {"ready": 0}, good | {"engine_age_ms": 200}, good | {"feed_age_ms": 200}]
    looks += [good | {"feed_age_ms": None}, "quiet", good]
    left = list(looks)

    def view():
        look = left.pop(0)
        log.last = programs.now_ns() - (200_000_000 if look == "quiet" else 0)  # The recorders' own logs count too.
        return good if look == "quiet" else look

    faults.wait_engine(pretend_run(view=view, read=lambda: {"A": log}), {}, now)
    assert not left, f"called back with {len(left)} of {len(looks)} looks still to come"

    log = SimpleNamespace(skipped=0, mended=[(now - 5, now - 1)])  # One from an earlier drop.

    def say(_):
        log.skipped, t = 100, programs.now_ns()
        log.mended.append((t + 10_000_000, t + 50_000_000))

    fault = {"what": "drop", "to": "A", "parts": ("A",)}
    faults.drop(pretend_run(say=say, read=lambda: {"A": log}), fault)
    assert 50 <= fault["noticed_ms"] < 60, fault  # The fresh list, not the hole and not the earlier drop.

    a, b = SimpleNamespace(heard=[50] * programs.MARKETS), SimpleNamespace(heard=[40] * programs.MARKETS)
    a.heard[7], b.heard[7], b.heard[9] = 10, 30, 90
    assert programs.Run.spoken_since(pretend_run(read=lambda: {"A": a, "B": b})) == 30
    return {}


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
    v.port, v.state, v.states = int(p.stdout.readline().rsplit(":", 1)[1]), {"phase": "starting"}, []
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
        with contextlib.suppress(subprocess.TimeoutExpired):
            p.wait(30)
        stuck, v.left = p.poll() is None, True
        p.kill()  # The helper then stops the rest.
        p.wait()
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
    assert not stuck, f"still there 30 s after {signals}"
    return len(left[0]), len(left[1])


def leaves_nothing(v):
    """However the server stops, no program and no file is left."""
    ways = {
        "stopped": (signal.SIGTERM,), "ctrl-c": (signal.SIGINT,), "stopped twice": (signal.SIGTERM, signal.SIGTERM),
        "window closed": (signal.SIGHUP,), "quit": (signal.SIGQUIT,), "ctrl-z": (signal.SIGTSTP,),
        "kill -9": (signal.SIGKILL,),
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
        reads_log, facts, bad_input, one_part, real_loss, late_copy, truthful_now, blame, two_at_once, noticed,
        by_itself, cut_short, hung_recorder, never_back, broken_proof, next_run, run_ends, nobody_watching, slow_engine,
        hung_checker, late_proof, stale_proof, never_starts, second_look, wrong_answers, unreadable_status, limits,
        leaves_nothing,
    )
}  # fmt: skip


def run_test(test, build):
    needs = test.__code__.co_argcount  # Nothing, a visitor, or a visitor and a way to change the stand-in.
    if not needs:
        return test()
    with stand_in(build) if needs == 2 else contextlib.nullcontext((build, None)) as (folder, change):
        v = Visitor(folder)
        try:
            result = test(v, change) if change else test(v)
        finally:
            v.close()
        honest_page(v.states)
        return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--build", type=Path, default=Path(__file__).resolve().parent.parent / "build")
    options = parser.parse_args()
    if missing := [t for t in options.tests if t not in TESTS]:
        parser.error(f"no test called {', '.join(missing)}")
    failed = False
    for name in options.tests or TESTS:
        try:
            print(
                json.dumps({"test": name, "passed": True, **run_test(TESTS[name], options.build.resolve())}), flush=True
            )
        except (Exception, subprocess.SubprocessError) as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
    sys.exit(failed)
