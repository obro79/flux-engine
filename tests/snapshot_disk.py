"""The exchange on a small disk of its own that fills up, breaks and loses power. Linux only, and only for root.

    sudo python3 tests/snapshot_disk.py              every test
    sudo python3 tests/snapshot_disk.py full power   the ones you name

The disk is a file with an ext4 in it. So its room, its bad blocks and its power
cuts are real for everything above the drive itself.
"""

import argparse
import contextlib
import fcntl
import json
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from venue import BUILD, CANCEL, answers, come_back, command, free_ports

CUT_POWER = 0x8004587D  # EXT4_IOC_SHUTDOWN. With 2, nothing more reaches the disk, not even what was on its way.


def run(*line):
    return subprocess.run([str(x) for x in line], check=True, capture_output=True, text=True).stdout


class Disk:
    def __init__(self, megabytes, *options):
        self.work = Path(tempfile.mkdtemp(prefix="flux-disk-"))
        self.image, self.dir, self.options = self.work / "image", self.work / "disk", options
        self.dir.mkdir()
        self.errors = open(self.work / "stderr", "w")
        self.port, *others = free_ports(4)
        self.ports = ["--port", self.port, "--repair-port", others[0], "--feed-port-a", others[1], "--feed-port-b", others[2]]
        self.venue = None
        with open(self.image, "wb") as f:
            f.truncate(megabytes << 20)
        run("mkfs.ext4", "-q", "-b", 4096, "-m", 0, "-N", 256, self.image)
        self.mount()

    def mount(self):
        run("mount", "-o", "loop", self.image, self.dir)

    def start(self, *options):
        line = [BUILD / "venue", "--dir", self.dir, "--file-mb", 1, "--delete-logs", "yes", "--keep-mb", 0, *self.ports, *self.options, *options]
        self.venue = subprocess.Popen([str(x) for x in line], stderr=self.errors, stdout=subprocess.DEVNULL)

    def log_in(self):
        """Also waits for the exchange to be there."""
        for _ in range(1000):
            assert self.venue.poll() is None, f"the exchange stopped: {self.said()}"
            with contextlib.suppress(ConnectionRefusedError):
                s, hello, _ = come_back(self.port, 1)
                return s, hello.order
            time.sleep(0.01)
        raise AssertionError("nobody listens")

    def trade(self, commands, pause=0.0, told=None):
        """Every command is one record in the log and one report. Returns the last number."""
        s, number = self.log_in()
        for _ in range(0, commands, 1000):
            s.sendall(b"".join(command(CANCEL, number + i, 1) for i in range(1, 1001)))
            answers(s, 1000)
            number += 1000
            if told is not None:
                told.append((time.time(), number))
            time.sleep(pause)
        s.close()
        return number

    def kill(self):
        if self.venue and self.venue.poll() is None:
            self.venue.kill()
        if self.venue:
            self.venue.wait()

    def said(self):
        return (self.work / "stderr").read_text()

    def files(self, kind):
        return sorted(self.dir.glob(f"V-*[0-9].{kind}"))

    def free(self):
        return shutil.disk_usage(self.dir).free

    def leave_free(self, room):
        with open(self.dir / "filler", "wb") as f:
            os.posix_fallocate(f.fileno(), 0, self.free() - room)

    def fill(self):
        for block in (1 << 16, 1 << 12):
            with contextlib.suppress(OSError), open(self.dir / f"filler{block}", "wb", buffering=0) as f:
                while f.write(bytes(block)) == block:
                    pass

    def close(self):
        self.kill()
        run("umount", self.dir)
        self.errors.close()
        shutil.rmtree(self.work)


def full(disk):
    """Killed before it could delete, with no room for one more snapshot. The old files still have to go."""
    disk.start("--snapshot-ms", 0)
    disk.trade(200_000, 0.01)
    disk.kill()
    disk.start("--snapshot-ms", 0, "--die-at", "named", "--die-on", 1)
    with contextlib.suppress(AssertionError, OSError):
        disk.trade(30_000, 0.01)
    assert disk.venue.wait(10) == -signal.SIGKILL and len(disk.files("snapshot")) == 3
    # Whatever is still free is taken, but for half a snapshot.
    disk.leave_free(disk.files("snapshot")[0].stat().st_size // 2)
    disk.start("--snapshot-ms", 0)
    before = disk.files("snapshot")[-1]
    number = disk.trade(200_000, 0.01)
    assert disk.files("snapshot")[-1] > before
    return {"commands": number, "log_files": len(disk.files("log")), "snapshots": len(disk.files("snapshot"))}


def room(disk):
    """There is no room to make a log file ahead. What is left must not be held by the half of one."""
    disk.start("--file-mb", 16)
    disk.log_in()[0].close()
    while len(disk.files("log")) < 4:
        time.sleep(0.01)
    disk.kill()
    for f in disk.files("log")[2:]:
        f.unlink()
    disk.leave_free(10 << 20)  # And it wants 16.
    disk.start("--file-mb", 16)
    disk.log_in()[0].close()
    time.sleep(1.5)  # It has tried twice.
    assert "no room on the disk" in disk.said()
    free = disk.free() >> 20
    assert free >= 9, f"{free} MB are free"
    return {"free_mb": free}


def unreadable(disk):
    """The disk can not read the newest snapshot any more. The one before it is used."""
    disk.start("--snapshot-ms", 0)
    number = disk.trade(100_000, 0.01)
    disk.kill()
    # Blocks that can not be read: the disk is full, then it grows, so the newest snapshot moves to
    # the new end and nothing else does. Then that end is cut off.
    small = disk.image.stat().st_size
    newest, kept = disk.files("snapshot")[-1], disk.work / "kept"
    shutil.copy(newest, kept)
    newest.unlink()
    disk.fill()
    run("umount", disk.dir)
    os.truncate(disk.image, small + (16 << 20))
    run("e2fsck", "-fy", disk.image)
    run("resize2fs", disk.image)
    disk.mount()
    shutil.copy(kept, newest)
    os.sync()
    first = min(int(x) for x in re.findall(r"^ *\d+: +\d+\.\. +\d+: +(\d+)\.\.", run("filefrag", "-v", newest), re.M))
    assert first * 4096 >= small
    for f in disk.dir.glob("filler*"):
        f.unlink()
    run("umount", disk.dir)
    disk.mount()
    os.truncate(disk.image, (first + 1) * 4096)
    try:
        newest.read_bytes()
        raise AssertionError("the test could not make it unreadable")
    except OSError:
        pass
    disk.start()
    assert disk.log_in()[1] == number
    assert "is not used: read it" in disk.said()
    return {"commands": number}


def power(disk):
    """The power goes while it trades, fast and slowly, again and again. At most about the last second is gone."""
    worst, number = 0.0, 0
    for pause in (0.002, 0.1) * 3:
        disk.start("--snapshot-ms", 0)
        told = [(time.time(), disk.log_in()[1])]

        def trade(told=told, pause=pause):
            with contextlib.suppress(AssertionError, OSError):
                disk.trade(10_000_000, pause, told)

        trader = threading.Thread(target=trade)
        trader.start()
        time.sleep(random.uniform(1.5, 3))
        folder = os.open(disk.dir, os.O_RDONLY)
        cut = time.time()
        fcntl.ioctl(folder, CUT_POWER, (2).to_bytes(4, "little"))
        os.close(folder)
        disk.kill()
        trader.join()
        run("umount", disk.dir)
        disk.mount()
        disk.start()
        number = disk.log_in()[1]
        disk.kill()
        gone = [t for t, n in told if n > number and t < cut]
        worst = max(worst, cut - min(gone, default=cut))
    assert worst < 1.5, f"an answer {worst:.2f} s old is gone"
    return {"cuts": 6, "commands": number, "oldest_lost_answer_s": round(worst, 2)}


TESTS = {"full": (full, 40), "room": (room, 72), "unreadable": (unreadable, 40), "power": (power, 80)}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    names = parser.parse_args().tests or TESTS
    if sys.platform != "linux" or os.geteuid():
        print(json.dumps({"skipped": "only root on Linux can make a disk"}))
        sys.exit(0)
    failed = False
    for name in names:
        test, megabytes = TESTS[name]
        disk = Disk(megabytes, "--keep-reports", 20_000)
        try:
            print(json.dumps({"test": name, "passed": True, **test(disk)}), flush=True)
        except Exception as error:
            failed = True
            why = f"{type(error).__name__}: {error} {disk.said()[-600:]}"
            print(json.dumps({"test": name, "passed": False, "why": why}), flush=True)
        finally:
            disk.close()
    sys.exit(failed)
