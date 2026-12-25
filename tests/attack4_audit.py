"""venue --audit must accuse only a snapshot that is wrong.

    python3 tests/attack4_audit.py [live raise]

live    the exchange is at work while the audit reads its log
raise   --keep-reports was raised at the last start
"""

import subprocess
import sys
import threading
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import venue as v


def send(rig, first, count, who=1):
    s = v.call(rig.port)
    s.sendall(v.command(v.LOGIN, 0, who))
    if (hello := v.hear(s)).what == v.REFUSED:
        s = v.call(rig.port)
        s.sendall(v.command(v.LOGIN, hello.qty, who, target=hello.previous))
        hello = v.hear(s)
    assert hello.what == v.WELCOME and hello.order == first - 1, hello
    v.read(s, (hello.request - hello.qty) * v.REPORT.size)
    for at in range(first, first + count, 500):
        s.sendall(b"".join(v.command(v.LIMIT, at + i, who, price=1 + (at + i) % 9) for i in range(500)))
        v.answers(s, 500)
    s.close()


def audit(rig, *options):
    out = subprocess.run(
        [str(x) for x in (rig.build / "venue", "--dir", rig.dir / "log", "--audit", rig.dir / "truth", *options)],
        capture_output=True,
        text=True,
    )
    return out.returncode, (out.stdout + out.stderr).strip()


def keep(n):
    return "--snapshot-ms", 0, "--keep-reports", n


def main(name):
    rig = v.Rig(v.BUILD)
    try:
        rig.ready()
        rig.kill()
        if name == "live":
            rig.start("--snapshot-ms", 0)
            rig.ready()
            send(rig, 1, 60_000)
            stop = threading.Event()

            def work():
                who = 2
                while not stop.is_set():
                    send(rig, 1, 2000, who)
                    who += 1

            t = threading.Thread(target=work)
            t.start()
            results = [audit(rig)]
            stop.set()
            t.join()
            rig.venue.terminate()
            rig.venue.wait()
            after = audit(rig)
            assert after[0] == 0, after  # So nothing was wrong.
        else:
            for who, n in ((1, 1000), (2, 100_000)):
                rig.start(*keep(n))
                rig.ready()
                send(rig, 1, 40_000, who)
                rig.venue.terminate()
                rig.venue.wait()
                results = [audit(rig, "--keep-reports", n)]  # The option it ran with last.
                assert who == 2 or results[0][0] == 0, results
        for code, said in results:
            print(f"{name}: exit {code}: {said}")
        return results[0][0] != 0
    finally:
        rig.close(False)


if __name__ == "__main__":
    sys.exit(sum([main(name) for name in sys.argv[1:] or ("live", "raise")]) > 0)
