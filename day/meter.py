"""How much each program of a run uses, four times a second: processor, memory and disk.

A run that falls behind says that something was full, but not what. Each program here has one
thread that does nearly all of its work, so the first one that is busy all the time is the
narrow place. That is why the threads are counted one by one: a program with three of them
can be at 100% of one core and still look like a third of what it could use.

On macOS the numbers come from the system's own library, on Linux from /proc. Elsewhere
there are none, and the runner says so. It only looks. It never touches what it measures.
"""

import ctypes
import os
import struct
import sys
import threading
import time
from pathlib import Path

SECOND = 10**9
EVERY = 0.25  # Seconds. A burst at the open is over soon.


class Mac:
    """The layouts are those of <libproc.h>, <sys/proc_info.h> and <sys/resource.h>."""

    THREADS, THREAD = 28, 15  # PROC_PIDLISTTHREADIDS and PROC_PIDTHREADID64INFO.
    USAGE = 4  # RUSAGE_INFO_V4. Eight bytes for each number, after 16 that name the program.
    FOOTPRINT, WRITTEN, MOST = 9, 19, 30  # Memory of its own now, bytes to the disk, and the most memory ever.

    def __init__(self):
        self.lib = ctypes.CDLL("/usr/lib/libproc.dylib")

    def threads(self, pid):
        """Nanoseconds of work for each thread so far."""
        ids = (ctypes.c_uint64 * 64)()
        size = self.lib.proc_pidinfo(pid, self.THREADS, ctypes.c_uint64(0), ids, ctypes.sizeof(ids))
        found, about = {}, ctypes.create_string_buffer(112)
        for i in ids[: max(size, 0) // 8]:
            if self.lib.proc_pidinfo(pid, self.THREAD, ctypes.c_uint64(i), about, 112) > 0:
                found[i] = sum(struct.unpack_from("<QQ", about.raw))
        return found

    def memory(self, pid):
        """Bytes of its own, not counting files that it has mapped, and bytes written to the disk."""
        all_of_it = (ctypes.c_uint64 * 64)()
        if self.lib.proc_pid_rusage(pid, self.USAGE, all_of_it):
            return 0, 0
        return all_of_it[self.MOST], all_of_it[self.WRITTEN]


class Linux:
    TICK = SECOND // os.sysconf("SC_CLK_TCK") if hasattr(os, "sysconf") else 1

    def threads(self, pid):
        found = {}
        for task in Path(f"/proc/{pid}/task").glob("*/stat"):
            fields = task.read_text().rsplit(")", 1)[1].split()
            found[int(task.parent.name)] = (int(fields[11]) + int(fields[12])) * self.TICK
        return found

    def memory(self, pid):
        said = dict(line.split(":", 1) for line in Path(f"/proc/{pid}/status").read_text().splitlines() if ":" in line)
        io = dict(line.split(": ") for line in Path(f"/proc/{pid}/io").read_text().splitlines())
        return int(said["RssAnon"].split()[0]) * 1024, int(io["write_bytes"])


def on_the_disk(folder):
    total = 0
    for where, _, files in os.walk(folder):
        for name in files:
            try:
                total += os.lstat(os.path.join(where, name)).st_blocks * 512
            except OSError:  # Deleted while we looked.
                pass
    return total


class Meter(threading.Thread):
    """`who` gives {name: pid} of what runs now. A program that was killed and is back keeps its name."""

    def __init__(self, who, folder, clock):
        super().__init__(daemon=True)
        self.who, self.folder, self.clock = who, folder, clock
        self.system = Mac() if sys.platform == "darwin" else Linux() if sys.platform == "linux" else None
        self.before = {}  # (name, pid) -> threads
        self.last = {}  # (name, pid) -> (memory, written)
        self.rows = []  # (when, {name: busiest thread, as a part of one core}, {name: all threads}, disk, load, how long that was)
        self.over = threading.Event()
        self.start()

    def run(self):
        at = self.clock()
        while self.system and not self.over.wait(EVERY):
            before, at = at, self.clock()
            self.rows.append((at, *self.work(at - before), on_the_disk(self.folder), os.getloadavg()[0], (at - before) / SECOND))

    def work(self, passed):
        busiest, together, seen = {}, {}, {}
        for name, pid in self.who().items():
            try:
                now, self.last[name, pid] = self.system.threads(pid), self.system.memory(pid)
            except (OSError, KeyError, IndexError):  # It has just ended.
                continue
            seen[name, pid] = now
            was = self.before.get((name, pid))
            if was is None:
                continue
            each = [(t - was.get(i, 0)) / passed for i, t in now.items()] or [0]
            busiest[name], together[name] = max(each), sum(each)
        self.before = seen
        return busiest, together

    def stop(self):
        self.over.set()
        self.join()

    def result(self, begin=0, end=2**63):
        """What the programs used between two moments of the clock, or in all."""
        rows = [r for r in self.rows if begin <= r[0] <= end]
        names = dict.fromkeys(name for name, _ in self.last)
        out = {}
        for name in names:
            busy = sorted(r[1][name] for r in rows if name in r[1])
            every = [r[2][name] for r in rows if name in r[2]]
            out[name] = {
                "busy_half": round(busy[len(busy) // 2], 3) if busy else None,
                "busy_most": round(busy[-1], 3) if busy else None,
                "full_seconds": round(sum(r[5] for r in rows if r[1].get(name, 0) > 0.9), 1),  # Nothing more would have gone through it then.
                "cores": round(sum(every) / len(every), 3) if every else None,
                "memory_mb": round(max(m for (n, _), (m, _) in self.last.items() if n == name) / 1e6),
                "written_mb": round(sum(w for (n, _), (_, w) in self.last.items() if n == name) / 1e6),
            }
        load = [r[4] for r in rows]
        return {
            "programs": out,
            "seconds": round(sum(r[5] for r in rows), 1),
            "disk_mb": round(max((r[3] for r in rows), default=0) / 1e6),
            "load": [round(min(load), 1), round(max(load), 1)] if load else None,
        }
