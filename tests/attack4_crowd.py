"""Many traders with a long history come back at the same moment, and read as fast as they can.

    python3 tests/attack4_crowd.py [BUILD FOLDER]

Nobody may be cut off in the middle of the history. Also shows how long a trader who is
at work meanwhile had to wait, which depends on what else the machine does.
"""

import multiprocessing
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import venue as v

HISTORY, TRADERS, PROCESSES = 100_000, 40, 4


def at_work(port, stop, out):
    s, number, worst = v.call(port, 200), 0, 0
    while not stop.is_set():
        number += 1
        t = time.perf_counter()
        s.sendall(v.command(v.CANCEL, number, 200))
        v.answers(s, 1)
        worst = max(worst, time.perf_counter() - t)
    out.put(worst * 1000)


def come_back(port, traders, go, out):
    def one(s, who, got):
        s.sendall(v.command(v.LOGIN, 0, who))
        want = (HISTORY + 1) * v.REPORT.size  # With the welcome.
        try:
            while got[who] < want and (more := s.recv(1 << 20)):
                got[who] += len(more)
        except OSError:
            pass

    got = dict.fromkeys(traders, 0)
    socks = [v.call(port) for _ in traders]
    go.wait()
    threads = [threading.Thread(target=one, args=(s, who, got)) for s, who in zip(socks, traders, strict=True)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    out.put([n // v.REPORT.size - 1 for n in got.values()])


def main():
    rig = v.Rig(Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else v.BUILD)
    try:
        rig.ready()
        for who in range(1, TRADERS + 1):
            s = v.call(rig.port, who)
            for at in range(0, HISTORY, 1000):
                s.sendall(b"".join(v.command(v.CANCEL, at + i + 1, who) for i in range(1000)))
                v.answers(s, 1000)
            s.close()
        stop, go = multiprocessing.Event(), multiprocessing.Event()
        waits, back = multiprocessing.Queue(), multiprocessing.Queue()
        jobs = [multiprocessing.Process(target=at_work, args=(rig.port, stop, waits), daemon=True)]
        for k in range(PROCESSES):
            whom = range(1 + k, TRADERS + 1, PROCESSES)
            jobs.append(multiprocessing.Process(target=come_back, args=(rig.port, whom, go, back), daemon=True))
        for j in jobs:
            j.start()
        time.sleep(1)
        go.set()
        got = [n for _ in range(PROCESSES) for n in back.get(timeout=60)]
        stop.set()
        worst = waits.get(timeout=20)
        cut = sum(n < HISTORY for n in got)
        print(f"{cut} of {TRADERS} were cut off in the middle of their history, one at work waited {worst:.1f} ms")
        return cut > 0
    finally:
        rig.close(False)


if __name__ == "__main__":
    sys.exit(main())
