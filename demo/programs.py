"""One run of the real programs in a temporary folder, and what their own logs say.

Nothing here decides anything. It starts programs, stops them, and reads facts.
"""

import contextlib
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from collections import deque
from pathlib import Path

NORMAL = 2_000  # Messages a second.
MARKETS = 48
FILE_MB = 4  # "tool verify" searches the whole empty end of a file for lost pages, so small files keep it quick.

# The head of a record, from Rec in src/log.hpp.
HEAD = struct.Struct("<IIQqqQHBBI")
FRAME, SNAPSHOT, OPEN = 1, 2, 3
NOT_YET, NEXT_FILE = 0, 2**64 - 1  # What the first eight bytes can say instead of a record.
CHUNK = 1 << 16


def now_ns():
    """The same clock the recorder stamps its records with, so the two can be compared."""
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW if sys.platform == "darwin" else time.CLOCK_MONOTONIC)


AGES = ("engine_age_ms", "feed_age_ms")


def age(ms):
    """An age from "tool view", or None. A time never written is zero, which would make it as old as the clock."""
    return ms if isinstance(ms, (int, float)) and now_ns() - ms * 1e6 > 1e9 else None


class Ended(Exception):
    """The run is over, so nothing more can be started or waited for."""


class Log:
    """Follows one recorder's own log, reading only the head of each record.

    Every "it is back" on the page comes from here, with the recorder's own time
    on it. "tool verify" checks the contents. Here the numbers must simply follow
    each other, so a misread length is loud.
    """

    def __init__(self, folder, name):
        self.folder, self.name = folder, name
        self.file, self.index, self.at, self.seq = None, 1, 0, 0
        self.messages = 0  # Real ones. Notes, ticks and fresh lists do not count.
        self.skipped = 0  # Message numbers this copy never got.
        self.number = [0] * MARKETS  # The newest message number of each market.
        self.heard = [0] * MARKETS  # When each market last sent a real message.
        self.opened = 0  # When it last connected.
        self.spoke = 0  # When the first real message after that arrived. Zero if none has.
        self.gaps = {}  # Market -> when its next message showed that some were missing.
        self.mended = deque(maxlen=1000)  # (when a gap showed, when a fresh list for it arrived)

    def open(self, index):
        try:
            file = open(self.folder / f"{self.name}-{index:08}.log", "rb", buffering=0)  # noqa: SIM115
        except FileNotFoundError:
            return False
        if os.fstat(file.fileno()).st_size < 8:  # Made, but still empty.
            return False
        self.file, self.index, self.at = file, index, 0
        return True

    def read(self):
        """Reads up to the end of what is written so far.

        The recorder writes the first eight bytes of a record last, so if they
        are there the rest is too. One read could still copy the rest a moment
        before them. So read twice: the first says which records are finished,
        and the second says what is in them. (Python's mmap would do for this,
        but on a Mac it saves the whole file to disk and stops every thread.)
        """
        while self.file or self.open(1):
            start = self.at
            finished, data = (os.pread(self.file.fileno(), CHUNK, start) for _ in range(2))
            while (here := self.at - start) + HEAD.size <= CHUNK:
                word = finished[here : here + 8]
                word = int.from_bytes(word, "little") if len(word) == 8 else NEXT_FILE  # No room for another.
                if word == NOT_YET:
                    return
                if word == NEXT_FILE:
                    if not self.open(self.index + 1):
                        return
                    break
                length, _, seq, t, _, number, market, kind, _, _ = HEAD.unpack_from(data, here)
                if seq != self.seq + 1:
                    raise RuntimeError(f"log {self.name} jumps from record {self.seq} to {seq}")
                self.seq = seq
                self.at += HEAD.size + (length + 7 & ~7)
                self.note(kind, market, number, t)

    def note(self, kind, market, number, t):
        if kind == OPEN:
            self.opened, self.spoke = t, 0
            self.gaps.clear()  # Every list is sent again after this.
        elif kind in (FRAME, SNAPSHOT):
            missed = number - self.number[market] - (kind == FRAME)
            self.number[market] = number
            self.skipped += missed
            if kind == SNAPSHOT:
                if market in self.gaps:
                    self.mended.append((self.gaps.pop(market), t))
                return
            if missed:
                self.gaps.setdefault(market, t)
            self.messages += 1
            self.heard[market] = t
            self.spoke = self.spoke or t

    @property
    def last(self):
        """When the newest real message arrived."""
        return max(self.heard)


class Run:
    """The exchange, two recorders, the engine and its checkpoint saver."""

    # If this server dies without cleaning up, even by kill -9, the pipe to this
    # helper closes. It then stops the whole group with one signal and deletes the folder.
    HELPER = 'cat; kill -s KILL -- "-$1"; sleep 0.3; rm -rf -- "$2"'

    def __init__(self, build, seed):
        self.build, self.began = build, time.monotonic()
        self.dir = Path(tempfile.mkdtemp(prefix="flux-demo-"))
        self.errors = open(self.dir / "stderr", "w")  # noqa: SIM115
        self.up, self.helper = {}, None
        self.group = 0  # The exchange leads a process group and all others join it, for the helper.
        self.ended = threading.Event()  # No program may be started any more. The logs are still there.
        self.deleted = False  # Now they are gone too.
        self.seen = None  # The last answer from the engine's status, and when we got it.
        self.starting, self.typing, self.reading = threading.Lock(), threading.Lock(), threading.Lock()
        self.logs = {name: Log(self.dir, name) for name in "AB"}
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            port = str(s.getsockname()[1])
        recorder = ["recorder", "--dir", self.dir, "--port", port, "--file-mb", str(FILE_MB), "--name"]
        self.commands = {
            "exchange": ["exchange", "--port", port, "--seed", str(seed), "--rate", str(NORMAL)],
            "A": [*recorder, "A"],
            "B": [*recorder, "B"],
            "engine": ["engine", "--dir", self.dir, "--audit-every", "20"],
            "saver": ["tool", "checkpoint", "--dir", self.dir],
        }
        try:
            self.start("exchange", stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, text=True)
            self.group = self.up["exchange"].pid
            self.helper = subprocess.Popen(
                ["/bin/sh", "-c", self.HELPER, "helper", str(self.group), self.dir],
                stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True,
            )  # fmt: skip
            for name in ("A", "B", "engine", "saver"):
                self.start(name)
        except BaseException:
            self.close()
            raise

    def start(self, name, **pipes):
        with self.starting:  # Never after end() or close(), so nothing can slip past them.
            if self.ended.is_set():
                raise Ended
            self.up[name] = self.spawn(self.commands[name], **({"stdin": subprocess.DEVNULL} | pipes))

    def spawn(self, command, **pipes):
        program = self.build / command[0]
        group = 0 if self.ended.is_set() else self.group  # Once the run has ended its group is gone.
        return subprocess.Popen([program, *command[1:]], stderr=self.errors, process_group=group, **pipes)

    def alive(self, name):
        return self.up[name].poll() is None

    def signal(self, name, what):
        self.up[name].send_signal(what)

    def say(self, text):
        """Types a command to the exchange."""
        with self.typing, contextlib.suppress(BrokenPipeError):
            self.up["exchange"].stdin.write(text + "\n")
            self.up["exchange"].stdin.flush()

    def read(self):
        with self.reading:
            for log in self.logs.values():
                log.read()
        return self.logs

    def spoken_since(self):
        """The latest moment after which every market has sent another message. Zero if one never spoke.

        A lost message shows as a hole only when its market speaks again, so a
        check can vouch for everything up to this moment and nothing after it.
        """
        a, b = self.read().values()
        oldest = now_ns()
        for market in range(MARKETS):
            oldest = min(oldest, max(a.heard[market], b.heard[market]))
        return oldest

    def tool(self, what, seconds):
        """What the tool printed, or None if it failed."""
        with self.starting:
            if self.deleted:
                raise Ended
            command = ["tool", what, "--dir", self.dir]
            p = self.up[what] = self.spawn(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
        try:
            out, _ = p.communicate(timeout=seconds)
            return json.loads(out)  # "verify" also exits with 1 when it finds a loss, so read what it said.
        except (ValueError, subprocess.TimeoutExpired):
            return None
        finally:
            p.kill()
            p.wait()

    def view(self):
        """What the engine says about itself, or None if it has said nothing yet.

        It cannot be read while the engine is paused half way through writing it.
        Then this is the last answer, grown older. An age is None if unknown.
        """
        new = self.tool("view", 5) or {}
        new |= {k: age(new.get(k)) for k in AGES}
        coin = new.get("quotes", [{"unreadable": True}])[0]  # Bitcoin, the only one we show.
        if new["engine_age_ms"] is not None and not new.get("unreadable_workers") and not coin.get("unreadable"):
            self.seen = now_ns(), new
            return new
        if not self.seen:
            return None
        at, last = self.seen
        since = (now_ns() - at) / 1e6
        return last | {k: last[k] + since for k in AGES if last[k] is not None}

    def size(self):
        with contextlib.suppress(FileNotFoundError):  # One can be renamed as we look.
            return sum(f.stat().st_size for f in self.dir.iterdir())
        return 0

    def end(self):
        """Stops every program, but keeps the logs for one last check, which waits for this."""
        with self.starting:
            self.ended.set()
            for name, p in self.up.items():
                p.send_signal(signal.SIGCONT)  # A frozen one could not hear us.
                p.terminate() if name == "engine" else p.kill()  # It still has answers to save for the check.
            for p in self.up.values():
                with contextlib.suppress(subprocess.TimeoutExpired):
                    p.wait(5)

    def close(self):
        """Stops everything at once and deletes the logs. Safe to call twice."""
        self.ended.set()
        with self.starting:
            self.deleted = True
            for p in self.up.values():
                p.kill()
                p.wait()
        if self.helper:
            self.helper.kill()
            self.helper.wait()
            self.helper.stdin.close()
        self.errors.close()
        shutil.rmtree(self.dir, ignore_errors=True)
