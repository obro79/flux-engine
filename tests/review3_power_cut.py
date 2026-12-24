"""The power goes just after a prune, with messages as large as Bitstamp's. macOS only.

    python3 tests/review3_power_cut.py [--cuts 8]

Like power_cut.py, whose messages are so small that nearly every record lies on
one page. Prune saves the header of the record at which the logs then begin, and
not its payload. In the real recording 1 record in 40 goes on past the page of its
header, and more than 1 in 4 of Bitstamp's.
"""

import argparse
import json
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

import break_it
from power_cut import new_disk, run, tool

BITSTAMP, FRAME = 2, 1


def message(n):
    data = {"timestamp": "1", "microtimestamp": str(n), "bids": [["100", "5"]], "asks": [["101", "5"]]}
    text = json.dumps({"data": data, "event": "data"}, separators=(",", ":"))
    text = text.ljust(4730).encode()  # The mean size in the real recording.
    head = len(text).to_bytes(4, "little") + (BITSTAMP * 12).to_bytes(2, "little") + bytes([FRAME, BITSTAMP])
    head += bytes(8) + n.to_bytes(8, "little") + zlib.crc32(text).to_bytes(4, "little")
    return head + zlib.crc32(head).to_bytes(4, "little") + text


def feed(server, stop):
    """Sends the same messages, a thousand a second, to both recorders."""
    server.settimeout(0.01)
    links, n = [], 0
    while not stop.is_set():
        try:
            links.append(server.accept()[0])
        except TimeoutError:
            pass
        for _ in range(10):
            n += 1
            for link in list(links):
                try:
                    link.sendall(message(n))
                except OSError:
                    links.remove(link)  # That recorder hung up. It will be back.


def main(cuts, every):
    work = Path(tempfile.mkdtemp(prefix="flux-cut3-"))
    disk, image, build = work / "disk", work / "disk.dmg", break_it.BUILD
    disk.mkdir()
    new_disk(image, "300m")
    run("hdiutil", "attach", "-nobrowse", "-mountpoint", disk, image)
    mounted, up, stop = True, [], threading.Event()
    said = open(work / "said", "w")
    try:
        logs = disk / "logs"
        logs.mkdir()
        server = socket.socket(socket.AF_UNIX)
        server.bind(str(work / "feed"))
        server.listen()
        sender = threading.Thread(target=feed, args=(server, stop))
        sender.start()
        for name in "AB":
            command = [build / "recorder", "--name", name, "--port", work / "feed", "--file-mb", "4", "--dir", logs]
            up.append(subprocess.Popen(command, stderr=said))
        up.append(subprocess.Popen([build / "tool", "checkpoint", "--every-ms", every, "--dir", logs], stderr=said))
        time.sleep(4)
        for cut in range(cuts):
            time.sleep(2 + 0.13 * cut)
            pruned = tool(build, "prune", logs)
            run("cp", "-c", image, work / f"cut{cut}.dmg")
            print(json.dumps({"cut": cut, "pruned": pruned}), flush=True)
        stop.set()
        sender.join()
        for p in up:
            p.kill()
            p.wait()
        run("hdiutil", "detach", disk)
        mounted, bad = False, 0
        for cut in range(cuts):
            run("hdiutil", "attach", "-nobrowse", "-mountpoint", disk, work / f"cut{cut}.dmg")
            mounted = True
            with open(work / f"said{cut}", "w") as out:
                again = []
                for name in "AB":  # Recorders first, as the notes say.
                    command = [build / "recorder", "--name", name, "--port", work / "nobody", "--file-mb", "4"]
                    again.append(subprocess.Popen([*command, "--dir", logs], stderr=out))
                    time.sleep(0.5)
                again.append(subprocess.Popen([build / "engine", "--dir", logs], stderr=out))
                time.sleep(1)
                dead = [name for name, p in zip(("A", "B", "engine"), again, strict=True) if p.poll() is not None]
                for p in again:
                    p.kill()
                    p.wait()
            damaged = tool(build, "verify", logs)["damaged"]
            mend = subprocess.run(
                [build / "tool", "mend", "--name", "A", "--dir", logs], capture_output=True, text=True
            )
            wrong = bool(dead or damaged != [0, 0])
            bad += wrong
            print(
                json.dumps({"cut": cut, "passed": not wrong, "would_not_start": dead, "damaged": damaged}), flush=True
            )
            if wrong:
                print((work / f"said{cut}").read_text(), "mend:", mend.stderr or mend.stdout)
            run("hdiutil", "detach", disk)
            mounted = False
        print(json.dumps({"cuts": cuts, "failed": bad}))
        return bad > 0
    finally:
        stop.set()
        for p in up:
            if p.poll() is None:
                p.kill()
                p.wait()
        if mounted:
            subprocess.run(["hdiutil", "detach", "-force", disk], capture_output=True)
        shutil.rmtree(work)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cuts", type=int, default=8)
    parser.add_argument("--every-ms", default="200", help="as in break_it.py")
    options = parser.parse_args()
    sys.exit(main(options.cuts, options.every_ms))
