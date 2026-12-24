"""Attacks on the break-it page. Each test states a promise the page makes, and fails while it is broken.

python3 tests/demo_attack.py [test ...]
"""

import json
import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from demo import Visitor, server

BUILD = Path(__file__).resolve().parent.parent / "build"
SERVER = Path(__file__).resolve().parent.parent / "demo" / "server.py"


def quiet(s):
    return bool(s["faults"]) and all(f["step"] == "done" for f in s["faults"])


def blame(v):
    """A loss is blamed on the press that caused it. Killing the engine loses nothing."""
    v.press("drop", "both")
    v.press("kill", "engine")
    s = v.until("both proofs", lambda s: len(s["faults"]) == 2 and quiet(s))
    lines = {f["what"]: f["proof"]["lost_here"] for f in s["faults"]}
    assert sum(lines.values()) == s["total"]["lost"], f"total lost {s['total']['lost']}, history says {lines}"


def run_ends(v):
    """A run ends soon after its message limit, even if a visitor keeps pressing. (Limit lowered to save disk.)"""
    server.RUN_MESSAGES = 20_000
    most, end = 0, time.monotonic() + 45
    while time.monotonic() < end:
        s = v.state
        if s.get("run", 1) > 1:
            break
        most = max(most, s.get("check", {}).get("messages", 0))
        if s["phase"] == "running" and "speed" not in s["busy"]:
            v.ask("POST", "/break", json.dumps({"what": "rate", "to": "10000"}))
        time.sleep(0.05)
    size = sum(f.stat().st_size for f in v.stage.run.dir.glob("*.log")) if v.stage.run else 0
    assert most < 10 * 20_000, f"limit 20000, but run 1 reached {most} messages and {size >> 20} MB of logs"


def never_back(v):
    """A recorder that never reconnects is reported as failed. (Plants that bug in a recorder of its own.)"""
    source = (BUILD.parent / "src" / "recorder.cpp").read_text()
    planted = source.replace("retry = now_ns() + wait;", "retry = now_ns() + 3'600'000'000'000;")
    assert planted != source
    with tempfile.TemporaryDirectory() as temp:
        bad = Path(temp)
        (bad / "recorder.cpp").write_text(planted)
        flags = ["-std=c++20", "-O2", "-march=native", "-pthread", f"-I{BUILD.parent / 'src'}"]
        subprocess.run(["c++", *flags, bad / "recorder.cpp", "-o", bad / "recorder"], check=True)
        for name in ("exchange", "engine", "tool"):
            (bad / name).symlink_to(BUILD / name)
        w = Visitor(bad)
        try:
            w.press("cut", "A")
            f = w.until("the end", quiet)["faults"][0]
            time.sleep(1)
            s = w.state
        finally:
            w.close()
    assert f.get("failed"), (
        f"A never reconnected. Page: recovered in {f.get('recovered_ms')} ms, lost {f['proof']['lost_here']}, "
        f"parts {s['parts']}, saving {s['saving']}"
    )


def hung_recorder(v):
    """A recorder that is up but saves nothing is not called working."""
    p = v.stage.run.up["B"]
    p.send_signal(signal.SIGSTOP)
    try:
        time.sleep(5)
        s = v.state
        assert s["parts"]["B"] != "ok", (
            f"B hung for 5 s. Page: parts {s['parts']}, saving {s['saving']}, faults {s['faults']}"
        )
    finally:
        p.send_signal(signal.SIGCONT)


def old_price(v):
    """With both recorders dead no message arrives, so the price is not called current."""
    v.press("kill", "A")
    v.press("kill", "B")
    v.until(
        "both dead for a second", lambda s: s["parts"]["A"] == s["parts"]["B"] == "dead" and s["behind_ms"] > 1200, 5
    )
    s = v.state
    v.until("recovery", quiet)
    # page.js calls the price old only when parts.engine is not ok.
    assert s["cost"] is None or s["parts"]["engine"] != "ok", (
        f"cost {s['cost']}, sources {s['sources']}, engine {s['parts']['engine']}, newest message {s['behind_ms']:.0f} ms old"
    )


def repaired(v):
    """'Found every price list good again' is only said once the last gap has been found and mended."""
    early = []
    for _ in range(6):
        run, watching, seen = v.stage.run, True, []

        def follow(run=run, seen=seen):
            while watching:
                if s := run.view():
                    seen.append((time.time(), s["broken"][0]))

        t = threading.Thread(target=follow)
        t.start()
        code, body = v.press("drop", "A")
        assert code == 200, body
        number = json.loads(body)["id"]
        v.until("a proof", lambda s, n=number: any(f["id"] == n and f["step"] == "done" for f in s["faults"]))
        watching = False
        t.join()
        f = v.fault(number)
        said = f["at"] + f["within_ms"] / 1000
        then = max(n for at, n in seen if at <= said)
        last = min(at for at, n in seen if n == seen[-1][1])
        early.append((round(f["within_ms"]), seen[-1][1] - then, round((last - f["at"]) * 1000)))
    assert not any(e[1] for e in early), (
        f"(said mended at ms, lists found broken after that, last one found at ms): {early}"
    )


def dead_exchange(v):
    """A program that dies without a press is shown."""
    v.stage.run.up["exchange"].kill()
    s = v.until("a new run", lambda s: s.get("run") == 2 and s["phase"] == "running")
    assert any(f["what"] == "crash" for f in s["faults"]), f"the exchange died and the history is {s['faults']}"


def dead_exchange_mid_fault(v):
    """The page keeps updating while something is broken."""
    v.press("kill", "A")
    v.stage.run.up["exchange"].kill()
    time.sleep(1)
    first, longest, last, end = v.stage.serial, 0, time.monotonic(), time.monotonic() + 25
    while time.monotonic() < end:
        if v.stage.serial != first:
            first, last = v.stage.serial, time.monotonic()
        longest = max(longest, time.monotonic() - last)
        time.sleep(0.02)
    assert longest < 3, f"no update for {longest:.1f} s, while the page still showed {v.state.get('parts')}"


def broken_proof(v):
    """If the checker cannot read a log, the page says so instead of a green zero."""
    log = next(v.stage.run.dir.glob("A-00000001.log"))
    with open(log, "r+b") as f:
        f.seek(2000)
        byte = f.read(1)
        f.seek(2000)
        f.write(bytes([byte[0] ^ 1]))
    time.sleep(8)
    s = v.state
    assert s["check"]["age_s"] < 5, (  # Nothing else in the state says the checker is failing.
        f"checker failing for {s['check']['age_s']:.0f} s. Page: lost {s['total']['lost']}, parts {s['parts']}, busy {s['busy']}"
    )


def ours(group):
    """Everything still running that this server started. It was given a process group of its own."""
    out = subprocess.run(["ps", "-axo", "pid=,pgid=,command="], capture_output=True, text=True).stdout
    rows = [line.split(None, 2) for line in out.splitlines()]
    return [(int(pid), what) for pid, g, what in rows if int(g) == group and int(pid) != group]


def stop_while(how, wait, signals=(signal.SIGTERM,), between=0.02):
    """Runs the real server, presses something, stops it, and returns what is left."""
    temp = tempfile.mkdtemp(prefix="attack-")
    p = subprocess.Popen(
        [sys.executable, SERVER, "--port", "0", "--build", BUILD], stdout=subprocess.PIPE, text=True,
        env={**os.environ, "TMPDIR": temp}, start_new_session=True,
    )  # fmt: skip
    port = int(p.stdout.readline().rsplit(":", 1)[1])
    v = Visitor.__new__(Visitor)
    v.port, v.state = port, {"phase": "starting"}

    def follow():
        try:
            v.follow()
        except Exception:
            pass

    threading.Thread(target=follow, daemon=True).start()
    v.until("a first check", lambda s: s["phase"] == "running")
    if how:
        assert v.press(*how)[0] == 200
    time.sleep(wait)
    began = time.monotonic()
    for s in signals:
        p.send_signal(s)
        time.sleep(between)
    p.wait(30)
    took = time.monotonic() - began
    time.sleep(0.3)
    if ours(p.pid):
        time.sleep(5)  # Something on its way out is not a leak.
    left, files = ours(p.pid), [str(f.relative_to(temp)) for f in Path(temp).rglob("*")]
    for pid, _ in left:
        os.kill(pid, signal.SIGKILL)
    subprocess.run(["rm", "-rf", temp])
    return took, left, files


def stop_mid_kill(_):
    """A normal stop leaves no program running, whenever it comes."""
    bad = []
    for i in range(24):
        wait = 1.96 + i * 0.003
        _, left, files = stop_while(("kill", "A"), wait)
        if left or files:
            bad.append((round(wait, 3), [Path(x.split(" --")[0]).name for _, x in left], len(files)))
    assert not bad, f"{len(bad)} of 24 stops left something: {bad}"


def stop_twice(_):
    """Asking twice still cleans up."""
    took, left, files = stop_while(None, 0, (signal.SIGTERM, signal.SIGTERM), 0.005)
    assert not left and not files, f"{len(left)} programs and {len(files)} files left"


def hang_up(_):
    """Closing the terminal window also cleans up."""
    took, left, files = stop_while(None, 0, (signal.SIGHUP,))
    assert not left and not files, f"{len(left)} programs and {len(files)} files left"


ALONE = (stop_mid_kill, stop_twice, hang_up)
TESTS = {
    f.__name__: f
    for f in (
        never_back,
        blame,
        run_ends,
        hung_recorder,
        old_price,
        repaired,
        dead_exchange,
        dead_exchange_mid_fault,
        broken_proof,
        *ALONE,
    )
}

if __name__ == "__main__":
    failed = False
    for name in sys.argv[1:] or TESTS:
        visitor = None
        try:
            visitor = None if TESTS[name] in ALONE else Visitor(BUILD)
            TESTS[name](visitor)
            print(json.dumps({"test": name, "passed": True}), flush=True)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
        finally:
            if visitor:
                visitor.close()
    sys.exit(failed)
