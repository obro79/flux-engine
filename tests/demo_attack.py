"""Attacks on the break-it page from the third review. All fail on c6f4973 but the last five.

python3 tests/demo_attack.py [name ...]
"""

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

import demo
import stage


def second_drop_while_looking_again(v, change):
    """A drop on feed A alone, then another just as the second look starts, with recorder B stalled both times.

    The second look waits for B to reach where A was before it, not where A is when the checker reads.
    """
    change("verify", 'touch "$0.start.$$"; sleep 1')  # A slow check, as on a busy computer. It reads the real logs.
    starts = lambda: len(list(v.stage.build.glob("tool.start.*")))  # noqa: E731
    run = v.stage.run
    run.signal("B", signal.SIGSTOP)
    try:
        v.hit("drop", "A")
        n, end = starts(), time.monotonic() + 30
        while starts() < n + 2:  # Two more, so one of them began after the drop. It sees the hole and waits for B.
            if time.monotonic() > end - 25:
                break
            time.sleep(0.01)
        run.signal("B", signal.SIGCONT)
        n = starts()
        while starts() == n:  # The second look starts.
            assert time.monotonic() < end
            time.sleep(0.005)
        run.signal("B", signal.SIGSTOP)
        v.hit("drop", "A")
        time.sleep(1.5)
    finally:
        run.signal("B", signal.SIGCONT)
    v.until("the proofs", demo.all_done)
    change("verify")
    told = max(s["total"]["lost"] for s in v.states if "total" in s)
    lines = [f["proof"]["lost_here"] for f in v.state["faults"]]
    real = run.tool("verify", 60)["missing"]
    assert not real, f"the attack is wrong, {real} are really gone"
    assert not told and not any(lines), f"called {told} lost, the lines say {lines}, truly lost {real}"
    return {}


def burst_and_freeze(v):
    """The line of a faster rate says how far behind the engine was. Freeze the engine for 2 s meanwhile."""
    rate = v.hit("rate", "10000")
    time.sleep(1)
    v.hit("freeze", "engine")
    s = v.until("both to end", lambda s: len(s["faults"]) == 2 and demo.all_done(s))
    shown = max(s["behind_ms"] or 0 for s in v.states if "behind_ms" in s)
    line = next(x for x in demo.read_page(s)[0]["lines"] if "Sped up" in x)
    said = v.fault(rate)["worst_ms"]
    assert "furthest behind" not in line or said > shown / 2, f"the page showed {shown:.0f} ms, then said: {line}"
    return {}


def burst_never_alone(v):
    """Something else is broken all through the burst, so its delay was never measured. The page prints 0.0 ms."""
    v.hit("kill", "A")
    rate, turn = v.hit("rate", "10000"), 1
    while (v.stage.busy.get("speed") or {}).get("id") == rate:  # Take turns, so one of them is always down.
        turn += v.press("kill", "AB"[turn % 2])[0] == 200
    s = v.until("the end", demo.all_done)
    line = demo.read_page(s)[0]["lines"][[f["id"] for f in s["faults"]].index(rate)]
    assert "0.0" not in line, line
    return {}


def open_line_pushed_out(v, change):
    """A crash adds a line too. It must not push out a line that still waits for its proof."""
    change("verify", "exit 1")
    drop = v.hit("drop", "both")
    v.until("the drop to end", lambda s: s["faults"] and s["faults"][-1]["step"] == "checking")
    for i in range(stage.LINES - 1):
        while v.press("cut", "AB"[i % 2])[0] != 200:  # That part may still be busy.
            pass
    v.stage.run.up["B"].kill()
    v.until("the crash", lambda s: s["faults"][0]["what"] == "crash")
    v.until("it to be back", lambda s: s["faults"][0]["step"] == "checking", 30)
    change("verify")
    s = v.until("the proofs", demo.all_done)
    blamed = [(f["id"], f["what"], f["to"]) for f in s["faults"] if f["proof"]["lost_here"]]
    assert blamed in ([], [(drop, "drop", "both")]), f"the loss of press {drop} was put on {blamed}"
    return {}


def server_restarted():
    """The tab stays open and the server is started again. The old server's numbers are not the new one's."""
    total = {"sent": 5000, "lost": 100, "answers": 900, "wrong": 0, "unsure": 0}
    here = {
        "phase": "running", "run": 1, "rate": 2000, "parts": {"A": "ok", "B": "ok", "engine": "ok"}, "last_call": False,
        "behind_ms": 1.0, "saving": [2000, 2000], "cost": 46850.0, "sources": 4, "price_old": False, "unread": False,
        "sure": False, "busy": [], "faults": [], "age_s": 1.0, "book": None, "total": total,
    }  # fmt: skip
    empty = {
        "phase": "full", "total": dict.fromkeys(total, 0), "unread": False, "sure": False, "busy": [], "faults": [],
    }  # fmt: skip
    page = demo.read_page(here, "gone", empty)[-1]
    assert page["lost"][0] != "100" and "Everything up to" not in page["checked"], page
    return {}


def killed_during_check(v, change):
    """kill -9 on the server while a check hangs. The check is a program too, and must not outlive the server."""
    temp = tempfile.mkdtemp(prefix="demo-test-")
    p = subprocess.Popen(
        [sys.executable, demo.ENGINE / "demo/server.py", "--port", "0", "--build", v.stage.build],
        stdout=subprocess.PIPE, text=True, env={**os.environ, "TMPDIR": temp}, start_new_session=True,
    )  # fmt: skip
    w = demo.Visitor.__new__(demo.Visitor)
    w.port, w.state, w.states = int(p.stdout.readline().rsplit(":", 1)[1]), {"phase": "starting"}, []
    threading.Thread(target=w.follow, daemon=True).start()
    ours = set()
    try:
        w.until("a first check", lambda s: s["phase"] == "running")
        change("verify", "exec sleep 60")
        time.sleep(5)
        ours = demo.programs_of(p.pid, temp)
    finally:
        w.left = True
        p.kill()
        p.wait()
        time.sleep(3)
        left = [n for n in ours if demo.alive(n)]
        for n in left:
            os.kill(n, signal.SIGKILL)
        shutil.rmtree(temp, ignore_errors=True)
    assert not left, f"{len(left)} of {len(ours)} programs left"
    return {}


# Nothing is broken here today. These catch planted bugs that tests/demo.py lets through.


def three_runs(v):
    """The totals keep every earlier run, not just the last one."""
    for run in (1, 2):
        v.until("a run", lambda s, run=run: s.get("run") == run and s["phase"] == "running")
        v.break_it("drop", "both")
        v.stage.run.began = 0
    s = v.until("a third run", lambda s: s.get("run") == 3 and s["phase"] == "running")
    assert s["total"]["lost"] == 2 * demo.faults.DROP, s["total"]
    return {}


def disk_to_start(v):
    """With 4 GB free a run may go on, but a new one may not start."""
    old, stage.free = stage.free, lambda: 4 << 30
    try:
        time.sleep(1)
        assert v.state["phase"] == "running", v.state
        v.stage.run.began = 0
        v.until("a full disk", lambda s: s["phase"] == "full" or s.get("run") == 2, 20)
        assert v.state["phase"] == "full", v.state
    finally:
        stage.free = old
    return {}


def last_check_fails(v, change):
    """Nobody pressed anything and the checker stops working. That run ends in doubt, so the next zero is grey."""
    change("verify", "exit 1")
    v.stage.run.began -= stage.RUN_SECONDS
    v.until("the end", lambda s: s["total"]["unsure"] or s.get("run") == 2 or v.stage.runs == 2, 20)
    change("verify")
    s = v.until("a second run", lambda s: s.get("run") == 2 and s["phase"] == "running")
    assert s["total"]["unsure"] == 1 and not s["sure"], s["total"]
    return {}


def top_line(v):
    """The biggest sentence on the page is never calm while something is broken, and it tells a loss."""
    lost = v.break_it("drop", "both")["id"]
    v.hit("kill", "engine")
    v.hit("kill", "A")
    v.until("the end", demo.all_done)
    states = v.states[:]  # More keep coming.
    for s, page in zip(states, demo.read_page(*states), strict=True):
        if s["phase"] != "running":
            continue
        labels = [page["partA"], page["partB"], page["partEngine"]]
        assert [x == "Working" for x in labels] == [x == "ok" for x in s["parts"].values()], (s["parts"], labels)
        (now, tone), fine = page["now"], set(s["parts"].values()) == {"ok"} and not s["unread"]
        assert fine or tone != "good" and "Nothing is broken" not in now, (s["parts"], now)
        if fine and s["faults"] and s["faults"][0]["id"] == lost and s["faults"][0]["step"] == "done":
            assert now.startswith("100 messages were lost for good"), now
    return {}


def counted_elsewhere(v):
    """A line that overlapped with a loss says so, and does not say that nothing was lost."""
    v.hit("drop", "both")
    v.hit("kill", "engine")
    s = v.until("the end", demo.all_done)
    line = demo.read_page(s)[0]["lines"][0]
    assert "Killed the engine" in line and "counted under" in line and "were lost." not in line, line
    return {}


TESTS = [
    second_drop_while_looking_again, burst_and_freeze, burst_never_alone, open_line_pushed_out, server_restarted,
    killed_during_check, three_runs, disk_to_start, last_check_fails,
    top_line, counted_elsewhere,
]  # fmt: skip
TESTS = {f.__name__: f for f in TESTS}

if __name__ == "__main__":
    bad = 0
    for name in sys.argv[1:] or TESTS:
        try:
            print(
                json.dumps(
                    {"test": name, "passed": True, **demo.run_test(TESTS[name], (demo.ENGINE / "build").resolve())}
                ),
                flush=True,
            )
        except (Exception, subprocess.SubprocessError) as error:
            bad += 1
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
    sys.exit(bool(bad))
