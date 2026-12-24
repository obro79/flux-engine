"""Live delay at several speeds, and the freeze catcher against planted freezes.

    python3 tests/speed.py delay | freezes | recorder

Delay runs from when the fake exchange meant to send a message to when the
answer was readable. Counting from the plan, not from the actual send, keeps a
stall from hiding the messages that were stuck behind it. Each speed runs twice:
sleeping when idle, then spinning, which costs a whole core per program.
"""

import json
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

import break_it


def delay(rate, spin, seconds=6):
    engine = ["--audit-every", "0"]
    rig = break_it.Rig(rate * seconds, rate, seed=3, engine=engine, checkpoints=False, spin=spin)
    try:
        rig.wait("the exchange to finish", rig.done, 60)
        time.sleep(0.5)
        rig.up["engine"].terminate()
        rig.up["engine"].wait(10)
        stats = json.loads((rig.dir / "stats").read_text())
        us = {k: round(v / 1000, 1) for k, v in stats["sent_ns"].items() if k != "count"}
        return {"rate": rate, "spin": spin, "sent_to_answer_us": us, "exchange_late_ms": rig.summary["late_ms"]}
    finally:
        rig.close(False)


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
            hit = [s for s in seen if s["log"] == "A" and s["record"] == 30000]
            caught.append({"planted_us": planted, "caught": hit, "other_freezes_over_100us": len(seen) - len(hit)})
        finally:
            watcher.kill()
            out.close()
            rig.close(False)
    return caught


def recorder(count=2_000_000, size=400):
    """The most one recorder can store: feed it as fast as it will take it, with nothing else running."""
    payload = b"x" * size
    batch = (struct.pack("<IHBBqQII", size, 0, 1, 1, 0, 0, zlib.crc32(payload), 0) + payload) * 1000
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


if __name__ == "__main__":
    if sys.argv[1] == "delay":
        for rate in (2_000, 10_000, 50_000, 100_000, 200_000):
            for spin in (False, True):
                print(json.dumps(delay(rate, spin)), flush=True)
    elif sys.argv[1] == "recorder":
        print(json.dumps(recorder()), flush=True)
    else:
        for row in freezes():
            print(json.dumps(row), flush=True)
