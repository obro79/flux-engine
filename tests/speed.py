"""Live delay at several speeds, the freeze catcher against planted freezes, and
how long a killed engine takes to come back.

    python3 tests/speed.py delay | pinned | freezes | recorder | recovery

Delay runs from when the fake exchange meant to send a message to when the
answer was readable. Counting from the plan, not from the actual send, keeps a
stall from hiding the messages that were stuck behind it. Each speed runs three
times: sleeping when idle over TCP, the same over a Unix socket, which is what
cuts the sleeping median, then spinning, which costs a whole core per program.
The slowest of a thousand is only given when at least 100 messages decide it. On
a laptop one pause of the system sets it, so expect it to swing from 0.03 to 8 ms.

Pinned is for Linux with at least four cores. Everything spins, with one worker, so that each of
the four threads can have a core to itself. It runs with and without pinning in turn, so that a
busy moment on the machine hits both, and gives every run.

Recovery runs from starting the new process to every worker saying it is ready.
The logs are in the machine's memory, as they are after a crash of the engine
but not after a reboot. It needs about 4 GB of free disk for a minute.
"""

import json
import random
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import zlib

import break_it


def delay(rate, spin, tcp=False, seconds=6, workers=2, cores={}):
    engine = ["--audit-every", "0", "--threads", str(workers)]
    rig = break_it.Rig(
        rate * seconds, rate, seed=3, engine=engine, checkpoints=False, spin=spin, tcp=tcp, cores=cores
    )
    try:
        rig.wait("the exchange to finish", rig.done, 60 + seconds)
        time.sleep(0.5)
        rig.up["engine"].terminate()
        rig.up["engine"].wait(10)
        stats = json.loads((rig.dir / "stats").read_text())
        us = {k: round(v / 1000, 1) for k, v in stats["sent_ns"].items() if k != "count"}
        if rate * seconds < 100_000:
            del us["p999"]
        how = {"rate": rate, "spin": spin, "tcp": tcp}
        return {**how, "sent_to_answer_us": us, "exchange_late_ms": rig.summary["late_ms"]}
    finally:
        rig.close(False)


def pinned(rounds=5):
    own = {"exchange": 0, "A": 1, "B": 2, "engine": 3}
    for rate in (2_000, 20_000, 100_000):
        runs = {False: [], True: []}
        for _ in range(rounds):
            for pin in runs:
                runs[pin].append(delay(rate, True, workers=1, cores=own if pin else {})["sent_to_answer_us"])
        for pin, all_runs in runs.items():
            yield {"rate": rate, "pinned": pin, **{k: sorted(run[k] for run in all_runs) for k in all_runs[0]}}


def freezes():
    caught = []
    for planted in (150, 300, 1000, 5000):
        rig = break_it.Rig(
            count=60_000, rate=20_000, seed=4, checkpoints=False,
            engine=["--stall-at", "30000", "--stall-us", str(planted)],
        )  # fmt: skip
        out = open(rig.dir / "freezes", "w+")
        watcher = subprocess.Popen(
            [rig.build / "tool", "watch", "--dir", rig.dir, "--over-us", "100"], stdout=out, stderr=rig.errors
        )
        try:
            rig.wait("the exchange to finish", rig.done, 60)
            time.sleep(0.3)
            watcher.terminate()
            watcher.wait(5)
            out.seek(0)
            seen = [json.loads(line) for line in out]
            blind = [s["watcher_paused_us"] for s in seen if "watcher_paused_us" in s]
            seen = [s for s in seen if "log" in s]
            hit = [s for s in seen if s["log"] == "A" and s["record"] == 30000]
            caught.append({
                "planted_us": planted, "caught": hit, "other_freezes_over_100us": len(seen) - len(hit),
                "watcher_itself_paused": len(blind), "longest_pause_us": max(blind, default=0),
            })  # fmt: skip
        finally:
            watcher.kill()
            out.close()
            rig.close(False)
    return caught


def recorder(count=2_000_000, size=400):
    """The most one recorder can store: feed it as fast as it will take it, with nothing else running."""
    payload = b"x" * size
    head = struct.pack("<IHBBqQI", size, 0, 1, 1, 0, 0, zlib.crc32(payload))
    batch = (head + struct.pack("<I", zlib.crc32(head)) + payload) * 1000
    with tempfile.TemporaryDirectory(prefix="flux-") as home, socket.socket(socket.AF_UNIX) as door:
        door.bind(f"{home}/feed")
        door.listen()
        command = ["--dir", home, "--name", "A", "--port", f"{home}/feed", "--spin", "yes"]
        program = subprocess.Popen([break_it.BUILD / "recorder", *command], stderr=subprocess.DEVNULL)
        try:
            feed, _ = door.accept()
            feed.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
            time.sleep(1)  # Let it finish preparing files.
            start = time.perf_counter()
            for _ in range(count // 1000):
                feed.sendall(batch)
            feed.shutdown(socket.SHUT_WR)
            while feed.recv(64):  # It hangs up only after storing everything.
                pass
            seconds = time.perf_counter() - start
        finally:
            program.kill()
            program.wait()
        check = subprocess.run([break_it.BUILD / "tool", "bench", "--dir", home], capture_output=True, text=True)
        stored = json.loads(check.stdout.splitlines()[0])["records"]
    assert stored >= count, f"only {stored} of {count} were stored"
    megabytes = round(count * (size + 48) / seconds / 1e6)
    return {"payload_bytes": size, "stored_per_second": round(count / seconds), "megabytes_per_second": megabytes}


def restart(rig, *options):
    """Kills the engine, starts another, and times it until it is ready."""
    rig.kill("engine")
    started = time.monotonic()
    engine = subprocess.Popen(
        [rig.build / "engine", "--dir", rig.dir, "--audit-every", "0", *map(str, options)],
        stderr=subprocess.PIPE, text=True,
    )  # fmt: skip
    rig.up["engine"] = engine
    line = engine.stderr.readline()
    ms = (time.monotonic() - started) * 1000
    assert "caught up in" in line, line
    rig.wait("the engine to say it is ready", lambda: rig.view()["ready"], 1)
    return ms, int(line.split(" records")[0].split()[-1]), "checkpoint" in line


def summary(runs):
    ms = [run[0] for run in runs]
    return {
        "ready_ms": round(statistics.median(ms), 1), "fastest": round(min(ms), 1), "slowest": round(max(ms), 1),
        "runs": len(ms), "records_read": round(statistics.median(run[1] for run in runs)),
    }  # fmt: skip


def recovery(messages=5_000_000):
    rnd = random.Random(5)
    rig = break_it.Rig(count=20_000 * 60, rate=20_000, seed=5, engine=["--audit-every", "0"])
    try:
        time.sleep(1)
        runs = []
        for _ in range(15):
            time.sleep(rnd.uniform(0.2, 0.5))
            runs.append(restart(rig))
        assert all(from_checkpoint for *_, from_checkpoint in runs)
        yield {"from": "checkpoint", "rate": 20_000, **summary(runs)}
    finally:
        rig.close(False)
    rig = break_it.Rig(
        count=messages, rate=5_000_000, seed=6, engine=["--audit-every", "0"], checkpoints=False, file_mb=256
    )
    try:
        rig.wait("the exchange to finish", rig.done, 120)
        assert rig.summary["kicked"] == 0
        rig.wait("both logs to fill", lambda: min(rig.view()["seq"]) > messages)
        choices = (1, 2, 4)
        runs = {n: [] for n in choices}
        for _ in range(5):  # In turn, so a busy moment on the machine hits them all.
            for n in choices:
                runs[n].append(restart(rig, "--checkpoint", "no", "--rebuild-threads", n))
        for n in choices:
            yield {"from": "whole log", "threads": 2 * n, **summary(runs[n])}
    finally:
        rig.close(False)


if __name__ == "__main__":
    if sys.argv[1] == "delay":
        for rate in (2_000, 10_000, 50_000, 100_000, 200_000):
            for spin, tcp in ((False, True), (False, False), (True, False)):
                print(json.dumps(delay(rate, spin, tcp)), flush=True)
    elif sys.argv[1] == "pinned":
        for row in pinned():
            print(json.dumps(row), flush=True)
    elif sys.argv[1] == "recorder":
        print(json.dumps(recorder()), flush=True)
    elif sys.argv[1] == "recovery":
        for row in recovery():
            print(json.dumps(row), flush=True)
    else:
        for row in freezes():
            print(json.dumps(row), flush=True)
