"""Attacks on the break-it page. Each test fails while the problem it names is still there.

python3 tests/demo_attack.py [test ...]
"""

import contextlib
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

from demo import ENGINE, Visitor, all_done, programs, stage

BUILD = ENGINE / "build"
# The real tool, except that "verify" hangs or fails while a file called "mode" says so.
TOOL = """#!/bin/sh
if [ "$1" = verify ]; then
  case "$(cat "{here}/mode" 2>/dev/null)" in
    hang) exec sleep 300 ;;
    fail) exit 1 ;;
  esac
fi
exec "{real}/tool" "$@"
"""


@contextlib.contextmanager
def with_checker():
    """A visitor whose checker can be told to hang or fail."""
    with tempfile.TemporaryDirectory() as temp:
        here = Path(temp)
        for name in ("exchange", "recorder", "engine"):
            (here / name).symlink_to(BUILD / name)
        (here / "tool").write_text(TOOL.format(here=here, real=BUILD))
        (here / "tool").chmod(0o755)
        v = Visitor(here)
        try:
            yield v, lambda mode: (here / "mode").write_text(mode)
        finally:
            (here / "mode").write_text("")
            v.close()


def lost_at_the_end(why):
    """Both recorders are dead for over a second, so messages are gone for good. Then the run is cut short."""
    v, free = Visitor(BUILD), stage.free
    try:
        v.press("kill", "A")
        v.press("kill", "B")
        v.until("both dead", lambda s: s["parts"]["A"] == s["parts"]["B"] == "dead")
        time.sleep(1.2)  # 2,000 messages a second go nowhere.
        if why == "disk":
            stage.free = lambda: 0
        else:
            v.stage.run.up["exchange"].kill()
        s = v.until("the run to end", lambda s: s["phase"] != "running" and all_done(s))
        lines = [(f["what"], f["to"], f["proof"]["lost_here"]) for f in s["faults"] if "proof" in f]
        assert s["total"]["lost"] > 0 or s["total"]["unread"] or not lines, (
            f"over 2,000 messages were lost, but the total says {s['total']['lost']} and the lines say {lines}"
        )
    finally:
        stage.free = free
        v.close()


def lost_at_the_end_disk():
    lost_at_the_end("disk")


def lost_at_the_end_exchange():
    lost_at_the_end("exchange")


def hung_checker():
    """A checker that hangs is as bad as one that fails. The zero must not stay green."""
    with with_checker() as (v, mode):
        mode("hang")
        time.sleep(3)
        v.press("drop", "both")
        time.sleep(20)
        s = v.state
        assert s["unread"] or s["total"]["lost"], (
            f"no check for {s['age_s']:.0f} s and 100 messages lost. unread {s['unread']}, total {s['total']}"
        )


def hung_checker_disk():
    """A run ends at once when disk runs low, whatever the checker is doing."""
    free = stage.free
    with with_checker() as (v, mode):
        try:
            mode("hang")
            v.until("the checker to hang", lambda s: s["age_s"] > 5)
            run, stage.free = v.stage.run, lambda: 0
            began = time.monotonic()
            while run.alive("A") and time.monotonic() < began + 20:
                time.sleep(0.05)
            took = time.monotonic() - began
            assert took < 3, f"recorders still writing {took:.0f} s after the disk ran low"
        finally:
            stage.free = free


def nobody_pressed():
    """A press lost 100 messages while the checker was failing. Later the page must not say nobody pressed a button."""
    with with_checker() as (v, mode):
        mode("fail")
        v.until("the page to say so", lambda s: s["unread"], 20)
        v.press("drop", "both")
        v.until("the end", all_done)
        mode("")
        s = v.until("the loss", lambda s: s["total"]["lost"], 20)
        time.sleep(1)
        kinds = [f["what"] for f in v.state["faults"]]
        lost = s["total"]["lost"]
        assert "lost" not in kinds, f"{lost} lost. History: {kinds}. 'lost' reads 'Nobody pressed a button'"


def wrong_press():
    """The same loss must not be put on a later press that lost nothing."""
    with with_checker() as (v, mode):
        mode("fail")
        v.until("the page to say so", lambda s: s["unread"], 20)
        v.press("drop", "both")
        v.until("the end", all_done)
        v.press("rate", "10000")
        mode("")
        s = v.until("the end", lambda s: len(s["faults"]) > 1 and all_done(s), 30)
        f = s["faults"][0]
        assert f["what"] != "rate" or not f.get("proof") or not f["proof"]["lost_here"] or f["with"], (
            f"a faster rate is blamed alone for {f['proof']['lost_here']} lost messages"
        )


def never_starts():
    """With a failing checker the page must say so, not 'Starting a fresh run' for ten minutes."""
    with with_checker() as (v, mode):
        mode("fail")
        v.stage.run.began -= stage.RUN_SECONDS
        v.until("a second run", lambda s: s.get("run") == 2, 60)
        time.sleep(20)
        s = v.state
        # page.js shows "Starting a fresh run." for every phase but "running" and "full".
        assert s["phase"] != "starting", f"20 s later: phase {s['phase']}, unread {s['unread']}, parts {s['parts']}"


def ctrl_z():
    """Ctrl-Z pauses the server but not its programs, so no limit is watched and the logs grow."""
    temp = tempfile.mkdtemp(prefix="demo-test-")
    p = subprocess.Popen(
        [sys.executable, ENGINE / "demo/server.py", "--port", "0", "--build", BUILD], stdout=subprocess.PIPE, text=True,
        env={**os.environ, "TMPDIR": temp}, process_group=0,
    )  # fmt: skip
    v = Visitor.__new__(Visitor)
    v.port, v.state = int(p.stdout.readline().rsplit(":", 1)[1]), {"phase": "starting"}
    threading.Thread(target=v.follow, daemon=True).start()
    try:
        v.until("a first check", lambda s: s["phase"] == "running")
        log = programs.Log(next(Path(temp).glob("flux-demo-*")), "A")
        p.send_signal(signal.SIGTSTP)
        time.sleep(1)
        state = subprocess.run(["ps", "-o", "state=", "-p", str(p.pid)], capture_output=True, text=True).stdout
        assert state.startswith("T"), f"this test did not manage to pause the server: {state}"
        log.read()
        before = log.messages
        time.sleep(5)
        log.read()
        grew = log.messages - before
        assert grew < 1000, f"{grew} more messages saved in 5 s while the server was paused"
    finally:
        p.send_signal(signal.SIGCONT)
        p.send_signal(signal.SIGTERM)
        p.wait(30)
        shutil.rmtree(temp, ignore_errors=True)


def lines_add_up():
    """notes: 'The history lines always add up to the total.' Only the newest 30 lines are kept."""
    v = Visitor(BUILD)
    try:
        v.break_it("drop", "both")
        for i in range(30):
            v.until("a free part", lambda s, i=i: "AB"[i % 2] not in s["busy"])
            code, body = v.press("cut", "AB"[i % 2])
            assert code == 200, body
        s = v.until("the end", all_done)
        shown = sum(f["proof"]["lost_here"] for f in s["faults"])
        assert shown == s["total"]["lost"], f"lines add up to {shown}, total {s['total']['lost']}"
    finally:
        v.close()


TESTS = {
    f.__name__: f
    for f in (
        lost_at_the_end_disk, lost_at_the_end_exchange, hung_checker, hung_checker_disk, nobody_pressed, wrong_press,
        never_starts, ctrl_z, lines_add_up,
    )
}  # fmt: skip

if __name__ == "__main__":
    failed = False
    for name in sys.argv[1:] or TESTS:
        try:
            TESTS[name]()
            print(json.dumps({"test": name, "passed": True}), flush=True)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
    sys.exit(failed)
