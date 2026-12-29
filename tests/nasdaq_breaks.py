"""Attacks on the gateway beside an exchange that forgets, with the real programs. Each one says what it found,
and the exit code is 1 if one line begins with FOUND.

    python3 tests/nasdaq_breaks.py [--seed 7] dark slow_copy beside frozen flood

    dark       two machines lose their power at the same moment. The released log, which nobody syncs, has a hole near its
               end then, as pages reach a disk in any order. All else is on the disks. Then the day has to go on
    dark_kill  the same without the hole, for comparison
    dark_later as dark, but the gateways start when the exchanges have mended the released log. Then nothing that is
               older than the newest snapshot is left in it, and what the gateways saved is older
    busy_disk  the copy of a dead gateway that saves needs seven seconds more, and the next gateway starts meanwhile
    real_dark  as dark, with a real disk that loses its power while pages are written. Linux needs root for it
    full       the disk is full for a while. Needs a disk of its own too
    one_chaos  one exchange that forgets dies at each step of saving, and its gateway too
    slow_copy  a gateway with an empty disk gets the day over a slow line, and meanwhile the log moves on
    beside     only the exchange program of a machine is away, for longer than the other one remembers. Its gateway lives on
    frozen     a gateway is frozen (SIGSTOP) for longer than the log keeps, and wakes up
    flood      traders in the exchange's own format send as fast as they can, on one exchange
    flood_as_shipped  the same with the limits that the programs have if nobody says otherwise
"""

import argparse
import contextlib
import fcntl
import os
import random
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from collections import Counter
from pathlib import Path

import nasdaq_trade
import venue
from nasdaq_forgets import OFTEN, ONE, SMALL, TRADERS, TWO, Flood, World, first_record, same_story, trade  # noqa: F401
from nasdaq_trade import Bot, compare, raw, settle


CUT_POWER = 0x8004587D  # EXT4_IOC_SHUTDOWN.


def run(*command):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, check=True).stdout


def snapshots(world, i):
    return max((int(p.name[2:22]) for p in (world.dir / str(i)).glob("R-*.snapshot")), default=0)


def begun(world, a):
    bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
    flood.until_forgotten()
    trade(world, bots, 60)
    settle(world, bots)
    world.whole()
    return bots, flood


def fill(world, i, commands):
    """The log of machine i gets longer, and nobody trades: cancels of orders that never were, in the exchange's own format.
    9,000 of them are 1 MB of log, and go in 0.1 s. Ends early if the exchange goes."""
    with contextlib.suppress(AssertionError, OSError):
        s, hello, _ = venue.come_back(world.native[i], 20)
        with s:
            for n in range(hello.order, hello.order + commands, 1000):
                s.sendall(b"".join(venue.command(venue.CANCEL, n + k, 20) for k in range(1, 1001)))
                venue.answers(s, 1000)


def newest_file(world, i):
    """The newest file of R that something is in, its bytes, and how many whole pages of it are full."""
    path = [p for p in sorted((world.dir / str(i)).glob("R-????????.log")) if p.read_bytes()[:8] != bytes(8)][-1]
    data = bytearray(path.read_bytes())
    return path, data, len(data.rstrip(b"\0")) // 16384


def hole(world, i, rnd):
    """One page of the newest file of R never reached the disk, and later ones did. Everything after the last sync may go like that."""
    path, data, pages = newest_file(world, i)
    n = rnd.randrange(1, pages - 1)
    data[n * 16384 : (n + 1) * 16384] = bytes(16384)
    path.write_bytes(data)
    return path.name, n, pages


def dark(a, holes=True, later=False):
    world, fine, rnd = World(True, a.seed, options=(*SMALL[:-4], "--snapshot-ms", 1000, "--keep-reports", 5000, "--keep-changes", 4096, "--max-mb", 16, "--behind-mb", 2), gate_options=("--save-ms", 4000)), False, random.Random(a.seed)
    try:
        bots, flood = begun(world, a)
        before = {user: raw(world, user) for user in TRADERS}
        # The newest snapshot of each machine is newer than what its gateway saved last. Both are made when a file of the log is full,
        # each by its own clock. The gateways save only every 4 s here, or it could take minutes until both are behind at once.
        end, looks, newer = time.monotonic() + 120, 0, 0
        while True:
            flood.send(700)
            looks += 1
            ahead = all(snapshots(world, i) > world.newest_state(i) for i in (0, 1))
            newer += ahead
            if ahead and all(newest_file(world, i)[2] >= 4 for i in (0, 1)):  # Or there is no place for a hole.
                break
            assert time.monotonic() < end, "it never came to that"
        for table in (world.gate, world.up):
            for p in table.values():
                p.kill()
        for table in (world.gate, world.up):
            for p in table.values():
                p.wait()
        was = {i: (snapshots(world, i), world.newest_state(i), first_record(world, i)) for i in (0, 1)}
        done = [hole(world, i, rnd) for i in (0, 1)] if holes else []
        for i in range(3):
            world.start(i)
        if later:
            world.wait("an exchange that leads", lambda: world.leader() is not None, 60)
            time.sleep(1)  # Both have looked at R before that, and have written it again.
        for i in (0, 1):
            world.start_gate(i)
        world.whole()
        print(f"  newest snapshot, newest state of the gateway, first record of R, for each machine: {was}, after {looks} looks. Holes: {done}")
        time.sleep(3)
        print("  first record of R now:", [first_record(world, i) for i in (0, 1)], " an exchange leads:", world.leader())
        end = time.monotonic() + 30
        while not any(world.has_the_day(i) for i in (0, 1)):
            if time.monotonic() > end:
                print("  machine 0 said:", world.said(0)[-700:])
                return "FOUND: no gateway has the day 33 s after the power came back"
            time.sleep(0.2)
        world.wait("both gateways", lambda: all(world.has_the_day(k) for k in (0, 1)), 60)
        settle(world, bots)
        for i in (world.led(),):
            same_story(world, before, i)
        compare(world, bots)
        fine = True
        return "the day went on"
    finally:
        world.close(keep=False)


def dark_kill(a):
    return dark(a, False)


def dark_later(a):
    """The gateways start after the exchanges have written R again. In dark they may be quicker, open the old files of R
    before those go, and have the day by luck."""
    return dark(a, True, True)


class SmallDisk:
    """A disk of its own for all folders of a world. It can lose its power, and it can be full. On Linux it needs root, and
    ext4 can be told to let nothing more through, not even what was on its way. On macOS its image is copied in one instant."""

    def __init__(self, megabytes):
        self.linux = sys.platform == "linux"
        self.work = Path(tempfile.mkdtemp(prefix="flux-disk-"))
        self.dir, self.image = self.work / "disk", self.work / ("image" if self.linux else "disk.dmg")
        self.dir.mkdir()
        if self.linux:
            with open(self.image, "wb") as f:
                f.truncate(megabytes << 20)
            run("mkfs.ext4", "-q", "-b", 4096, "-m", 0, self.image)
        else:
            from power_cut import new_disk

            new_disk(self.image, f"{megabytes}m")
        self.mount()

    def __enter__(self):
        self.was, tempfile.tempdir = tempfile.tempdir, str(self.dir)
        return self

    def __exit__(self, *_):
        tempfile.tempdir = self.was
        self.unmount()
        shutil.rmtree(self.work)

    def mount(self):
        run(*(("mount", "-o", "loop", self.image, self.dir) if self.linux else ("hdiutil", "attach", "-nobrowse", "-mountpoint", self.dir, self.image)))

    def unmount(self):
        """A copy of a gateway that was saving lives a moment longer than the gateway."""
        end = time.monotonic() + 20
        while subprocess.run([str(x) for x in (("umount", self.dir) if self.linux else ("hdiutil", "detach", "-force", self.dir))], capture_output=True).returncode:
            assert time.monotonic() < end, f"{self.dir} is still in use"
            time.sleep(0.05)

    def cut_power(self):
        if not self.linux:
            return run("cp", "-c", self.image, self.work / "cut.dmg")
        folder = os.open(self.dir, os.O_RDONLY)
        fcntl.ioctl(folder, CUT_POWER, (2).to_bytes(4, "little"))
        os.close(folder)

    def power_is_back(self):
        """Every program is dead by now, and no file is open."""
        self.unmount()
        if not self.linux:
            (self.work / "cut.dmg").rename(self.image)
        self.mount()


def real_dark(a, cuts=5):
    """The same with a real disk: its power goes while everybody trades and pages are written."""
    rnd, lost = random.Random(a.seed), 0
    with SmallDisk(900) as disk:
        for cut in range(cuts):
            world = World(True, a.seed + cut, options=(*SMALL[:-4], "--snapshot-ms", 1000, "--keep-reports", 5000, "--keep-changes", 4096, "--max-mb", 16, "--behind-mb", 2))
            try:
                # Somebody wrote the setup long before, so it is on the disk. Without this the power takes it, and no gateway can start.
                for path in (world.dir / "setup", world.dir, world.dir.parent):
                    f = os.open(path, os.O_RDONLY)
                    os.fsync(f)
                    os.close(f)
                bots, flood = begun(world, a)
                before = {user: raw(world, user) for user in TRADERS}
                end = time.monotonic() + rnd.uniform(1, 6)
                while time.monotonic() < end:
                    flood.send(700)
                # What a system does by itself now and then: it writes changed pages to the disk. The cut comes in the middle of that.
                files = [str(p) for i in (0, 1) for p in sorted((world.dir / str(i)).glob("R-????????.log"))]
                writes = subprocess.Popen([sys.executable, "-c", "import os, sys, time\nend = time.monotonic() + 3\nfiles = [os.open(p, os.O_RDONLY) for p in sys.argv[1:]]\nwhile time.monotonic() < end:\n for f in files:\n  os.fsync(f)", *files], stderr=subprocess.DEVNULL)
                time.sleep(rnd.uniform(0.1, 0.3))
                flood.send(1500)
                disk.cut_power()
                for p in (writes, *world.gate.values(), *world.up.values()):
                    p.kill()
                    p.wait()
                for e in world.errors:
                    with contextlib.suppress(OSError):
                        e.close()
                disk.power_is_back()
                world.errors = [open(world.dir / f"stderr{i}", "a") for i in range(3)]
                newest = {i: (snapshots(world, i), world.newest_state(i)) for i in (0, 1)}
                for i in range(3):
                    world.start(i)
                for i in (0, 1):
                    world.start_gate(i)
                world.whole()
                end = time.monotonic() + 30
                while not any(world.has_the_day(i) for i in (0, 1)) and time.monotonic() < end:
                    time.sleep(0.1)
                wrong = [w[:160] for i in (0, 1) for w in world.said(i).splitlines() if "released log R was wrong" in w]
                if any(world.has_the_day(i) for i in (0, 1)):
                    world.wait("both gateways", lambda w=world: all(w.has_the_day(i) for i in (0, 1)), 60)
                    settle(world, bots)
                    for i in (world.led(),):
                        same_story(world, before, i)
                    trade(world, bots, 40)
                    settle(world, bots)
                    compare(world, bots)
                    print(f"  cut {cut + 1}: goes on, {len(wrong)} logs were mended", flush=True)
                else:
                    lost += 1
                    print(f"  cut {cut + 1}: NO GATEWAY HAS THE DAY after 30 s, snapshot and state {newest}, {wrong}", flush=True)
                    for i in (0, 1):
                        print(f"  machine {i}: its gateway ended with {world.gate[i].poll()}, first record of R {first_record(world, i)}. It said: {world.said(i)[-900:]}", flush=True)
            finally:
                for e in world.errors:
                    with contextlib.suppress(OSError):
                        e.close()  # Or the disk is in use.
                world.close()
    return f"{'FOUND: ' if lost else ''}{lost} of {cuts} power cuts took the day away"


def busy_disk(a, seconds=7):
    """A gateway dies while its copy still saves, and the disk is so busy that this takes some seconds more. The copy has the
    lock of the folder until then. The next gateway has to wait for it, and may not say that there is another gateway."""
    world = World(False, a.seed, options=ONE, gate_options=OFTEN)
    try:
        bots = [Bot(world, user, a.seed) for user in TRADERS]
        trade(world, bots, 40)
        settle(world, bots)
        before = {user: raw(world, user) for user in TRADERS}
        world.kill(world.gate, 0)
        with open(world.streams(0) / "nasdaq_gate.lock", "r+b") as copy:
            fcntl.flock(copy, fcntl.LOCK_EX)
            world.start_gate(0)
            time.sleep(seconds)
        time.sleep(1)
        if world.gate[0].poll() is not None:
            return f"FOUND: the gateway did not wait and ended with code {world.gate[0].poll()}: {world.said(0).splitlines()[-1]}"
        world.wait("the gateway", lambda: world.has_the_day(0), 30)
        same_story(world, before, 0)
        trade(world, bots, 40)
        settle(world, bots)
        compare(world, bots)
        return "it waited"
    finally:
        world.close(keep=False)


class Slow(threading.Thread):
    """A line that carries so many bytes a second from the other gateway. `rate` can change while it does."""

    def __init__(self, to, rate):
        super().__init__(daemon=True)
        self.door = socket.create_server(("127.0.0.1", 0))
        self.port, self.to, self.rate, self.carried, self.over = self.door.getsockname()[1], to, rate, 0, False
        self.start()

    def run(self):
        while not self.over:
            a = self.door.accept()[0]
            try:
                b = socket.create_connection(("127.0.0.1", self.to), 2)
            except OSError:
                a.close()
                continue
            threading.Thread(target=self.carry, args=(a, b, False), daemon=True).start()
            threading.Thread(target=self.carry, args=(b, a, True), daemon=True).start()

    def carry(self, a, b, slow):
        try:
            while data := a.recv(max(1, self.rate // 50) if slow else 65536):
                b.sendall(data)
                if slow:
                    self.carried += len(data)
                    time.sleep(len(data) / self.rate)
        except OSError:
            pass
        for s in (a, b):
            s.close()


def slow_copy(a):
    """While it copies, the log forgets the record that the state is about. So it has to begin again, with a newer one. What it has
    of the messages counts, or it would never come to an end. And when it is quieter it has the day."""
    world = World(True, a.seed, options=TWO, gate_options=OFTEN)
    try:
        bots, flood = begun(world, a)
        before = {user: raw(world, user) for user in TRADERS}
        i = 1 - world.led()
        world.new_disk(i)
        world.whole()
        size = (world.streams(1 - i) / "messages").stat().st_size
        slow = Slow(world.gives[1 - i], size // 12)  # About 12 seconds.
        real, world.gives[1 - i] = world.gives[1 - i], slow.port
        # start_gate() gives the other's port from the same table, so only this one gets the slow line.
        said = len(world.said(i))
        world.start_gate(i)
        world.gives[1 - i] = real
        world.wait("a third of it to be copied", lambda: slow.carried > size / 3, 60)
        # How fast the log grows depends on the computer. So the line crawls until the log has forgotten the state that is
        # being copied, and any other that was there by now.
        fast, slow.rate, state, end = slow.rate, 2000, world.file_of_state(1 - i), time.monotonic() + 120
        while world.gate[i].poll() is None and "It starts again" not in world.said(i)[said:]:
            assert time.monotonic() < end, f"the log begins with file {world.log_begins(i)}, the state was about file {state}, and the gateway does not start again: {world.said(i)[-500:]}"
            if world.log_begins(i) > state:
                slow.rate = fast
            # The log of both machines grows, and the messages do not. A busy computer can make the other one lead meanwhile.
            fill(world, world.led(), 5000)
            time.sleep(0.2)
        assert world.gate[i].poll() is None, f"the gateway ended by itself with code {world.gate[i].poll()}: {world.said(i)[-500:]}"
        slow.rate = fast
        carried = slow.carried
        world.wait("the gateway to have the day when the log has stopped", lambda: world.has_the_day(i), 40)
        more = slow.carried - carried
        assert more < size / 2, f"it had all {size} bytes of messages, and copied {more} once more"
        world.whole()
        settle(world, bots)
        world.kill(world.up, 1 - i)
        world.kill(world.gate, 1 - i)
        same_story(world, before, i)
        return f"the log forgot faster than it could copy. It began again, needed {more} bytes more after {carried}, and has the day"
    finally:
        world.close()


def newest_written(folder):
    """The number of the file of the log that is written now. Those made ahead are all zeros, and an old one can go while we look."""
    newest = 0
    for p in folder.glob("V-????????.log"):
        with contextlib.suppress(FileNotFoundError), p.open("rb") as f:
            if f.read(8) not in (b"", bytes(8)):
                newest = max(newest, int(p.name[2:10]))
    return newest


def beside(a):
    world = World(True, a.seed, options=TWO, gate_options=OFTEN)
    try:
        bots, flood = begun(world, a)
        before = {user: raw(world, user) for user in TRADERS}
        i = 1 - world.led()
        world.kill(world.up, i)
        newest = max(int.from_bytes(p.read_bytes()[8:16], "little") for p in (world.dir / str(i)).glob("R-????????.log"))
        while first_record(world, 1 - i) <= newest + 20_000:
            flood.send(3000)
        world.start(i)
        world.whole()
        # It lived on, so it has the day from the old log at first. Then it sees that the log is another one, and begins again.
        # The other machine may only go when that is over, or the day is lost and nobody is to blame.
        end, since = time.monotonic() + 60, time.monotonic()
        while time.monotonic() < min(end, since + 4) and world.gate[i].poll() is None:
            if time.monotonic() < since + 4:
                since = time.monotonic()
            time.sleep(0.1)
        if world.gate[i].poll() is not None:
            return f"FOUND: the gateway ended by itself with code {world.gate[i].poll()}: {world.said(i)[-600:]}"
        if not world.has_the_day(i):
            return f"FOUND: the machine came back, and 60 s later its gateway is still closed: {world.said(i)[-300:]}"
        settle(world, bots)
        world.kill(world.up, 1 - i)
        world.kill(world.gate, 1 - i)
        same_story(world, before, i)
        trade(world, bots, 40)
        settle(world, bots)
        world.start(1 - i)
        world.start_gate(1 - i)
        world.whole()
        world.wait("both gateways", lambda: all(world.has_the_day(k) for k in (0, 1)), 60)
        compare(world, bots)
        return "fine"
    finally:
        world.close()


def frozen(a):
    world = World(True, a.seed, options=TWO, gate_options=OFTEN)
    try:
        bots, flood = begun(world, a)
        before = {user: raw(world, user) for user in TRADERS}
        for turn in range(4):
            i = 1 - world.led()
            world.gate[i].send_signal(signal.SIGSTOP)
            newest = world.newest_state(i)
            while first_record(world, i) <= newest + 12_000:
                try:
                    flood.send(3000)
                except AssertionError as e:
                    return f"nobody can trade: the gateway of machine {i} is frozen, and machine {world.leader()} leads. {str(e)[:60]}"
            world.gate[i].send_signal(signal.SIGCONT)
            end = time.monotonic() + 60
            time.sleep(0.5)
            while not world.has_the_day(i) and time.monotonic() < end and world.gate[i].poll() is None:
                time.sleep(0.1)
            if world.gate[i].poll() is not None:
                return f"FOUND: the gateway ended by itself with code {world.gate[i].poll()}: {world.said(i)[-600:]}"
            settle(world, bots)
            world.kill(world.up, 1 - i)
            world.kill(world.gate, 1 - i)
            same_story(world, before, i)
            trade(world, bots, 40)
            settle(world, bots)
            world.start(1 - i)
            world.start_gate(1 - i)
            world.whole()
            world.wait("both gateways", lambda: all(world.has_the_day(k) for k in (0, 1)), 60)
        compare(world, bots)
        return "fine"
    finally:
        world.close()


def flood(a, clients=4, count=30_000_000, keep=64):
    """Four programs send orders in the exchange's own format as fast as they are answered. Does the gateway keep up?"""
    world = World(False, a.seed, options=("--file-mb", 16, "--keep-mb", keep, "--delete-logs", "yes", "--keep-reports", 5000, "--keep-changes", 4096))
    try:
        bots = [Bot(world, user, a.seed) for user in TRADERS]
        trade(world, bots, 40)
        settle(world, bots)
        ports = ["--port", world.native[0], "--repair-port", world.repair[0], "--feed-port-a", world.old_lines[0], "--feed-port-b", world.old_lines[1]]
        load = [subprocess.Popen([str(x) for x in [nasdaq_trade.BUILD / "venue_client", "--role", "load", "--trader", 20 + k, "--seed", k + 1, "--count", count, "--stock", 5000, "--window", 1000, "--lost-reports", "go-on", *ports]],
                                 stdout=subprocess.DEVNULL, ) for k in range(clients)]
        began, worst = time.monotonic(), 0
        try:
            while any(p.poll() is None for p in load) and time.monotonic() - began < 150:
                last = newest_written(world.dir / "0")
                open_ = subprocess.run(["lsof", "-p", str(world.gate[0].pid), "-Fn"], capture_output=True, text=True).stdout
                reads = [int(x.rsplit("V-", 1)[1][:8]) for x in open_.splitlines() if "/V-" in x and x.endswith(".log")]
                behind = last - min(reads, default=last)
                worst = max(worst, behind)
                print(f"  {time.monotonic() - began:5.1f} s: the exchange writes file {last}, the gateway reads {min(reads, default=0)}, the log begins with {world.log_begins(0)}", flush=True)
                if shutil.disk_usage(world.dir).free < 4 << 30:
                    return f"stopped: the disk is nearly full. At most {worst} files behind"
                if "It stays closed" in world.said(0):
                    return f"FOUND: the gateway was never away, and has lost the day after {time.monotonic() - began:.0f} s: {world.said(0)[-400:]}"
                time.sleep(3)
        finally:
            for p in load:
                p.kill()
                p.wait()
        return f"it kept up, at most {worst} files behind"
    finally:
        world.close()


def flood_as_shipped(a):
    """The same with the limits that the programs have if nobody says otherwise."""
    return flood(a, keep=1024)


def one_chaos(a, seconds=60):
    """One exchange that forgets. It and its gateway are killed at any moment, and at each step of saving a snapshot, of deleting
    old files and of saving the gateway's state."""
    floods, count, least, forgotten = [], Counter(), [99], []
    steps = ["log-saved", "written", "saved", "named", "snapshot-deleted", "log-deleted"], ["messages-saved", "written", "saved", "named", "dropped"]

    def room(world):
        """So many files of the log are older than the one with the record of the newest state. A gateway that dies before
        its state has a name, again and again, is away as far as --keep-mb goes. When it is that far behind, the day is lost
        by design, and this would find the limit and not a bug. `late` is about the limit."""
        states = list(world.streams(0).glob("state-*"))
        return world.file_of_state(0) - world.log_begins(0) if states else 0

    def trouble(world, rnd):
        for table, start in (world.up, world.start), (world.gate, world.start_gate):
            if table[0].poll() is not None:
                world.was_killed(table, 0)
                start(0)
        if not floods:  # First it has to forget something, or this would be about an exchange that keeps all.
            end = time.monotonic() + 60
            while world.log_begins(0) < 3:
                assert time.monotonic() < end, "the log forgets nothing"
                fill(world, 0, 5000)
                time.sleep(0.1)
            floods.append(Flood(world, "FLOOD", a.seed))
        least[0] = min(least[0], room(world))
        if room(world) >= 4:
            fill(world, 0, rnd.randrange(15_000))
        if rnd.random() < 0.8:
            try:
                floods[0].send(rnd.randrange(800))
            except AssertionError:
                if world.up[0].poll() is None and world.gate[0].poll() is None:
                    raise
        roll = rnd.random()
        for table, less in (world.up, 0.35), (world.gate, 0.65):
            if roll < less if table is world.up else roll > 0.3:
                table[0].kill()  # It can have died by itself just now. was_killed() looks at how.
                table[0].wait()
        return 1

    # The flood waits for somebody who starts the exchange again too.
    luck = random.Random(a.seed)

    class Both(World):
        def dies(self, points):
            if not floods or luck.random() < 0.3 or points is steps[1] and room(self) < 4:
                return ()
            die = luck.choice(points)
            count[die] += 1
            return "--die-at", die, "--die-on", luck.randrange(1, 4)

        def whole(self):
            """The end is near: from here on nothing dies by itself."""
            floods.clear()
            for table, start in (self.up, self.start), (self.gate, self.start_gate):
                table[0].kill()
                table[0].wait()
                self.was_killed(table, 0)
                start(0)

        def start(self, i, *options):
            super().start(i, *options, *(() if options else self.dies(steps[0])))

        def start_gate(self, i, *options):
            super().start_gate(i, *options, *(() if options else self.dies(steps[1])))

        def tend(self):
            super().tend()
            if self.up[0].poll() is not None:
                self.was_killed(self.up, 0)
                self.start(0)

        def close(self, keep=False):
            forgotten.append(self.log_begins(0) - 1)
            super().close(keep)

    nasdaq_trade.Exchange, was = Both, nasdaq_trade.Exchange
    try:
        nasdaq_trade.run("one exchange that forgets", False, a.seed, seconds, trouble, cut=20_000, loss=0.05, users=TRADERS, options=ONE, gate_options=OFTEN)
    finally:
        nasdaq_trade.Exchange = was
    assert forgotten[0] >= 5, f"only {forgotten[0]} files of the log were forgotten"
    return f"steps to die at: {dict(count)}. {forgotten[0]} files of the log are forgotten, and the newest state was at least {least[0]} files away from that"


def full(a):
    """The disk of the one exchange is full for some seconds, then there is room again."""
    with SmallDisk(300) as disk:
        world = World(False, a.seed, options=ONE, gate_options=OFTEN)
        try:
            bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
            flood.until_forgotten()
            trade(world, bots, 100)
            settle(world, bots)
            before = {user: raw(world, user) for user in TRADERS}
            with contextlib.suppress(OSError), open(disk.dir / "filler", "wb", buffering=0) as f:
                while f.write(bytes(4096)):
                    pass
            end = time.monotonic() + 20
            codes = []
            while time.monotonic() < end:
                try:
                    flood.session.poll()
                    for _ in range(200):
                        flood.session.enter("B", 1, "AAPL", 1, time_in_force="3")
                    flood.session.poll(0.02)
                except (ConnectionError, OSError):
                    try:
                        flood.session.login()
                    except (ConnectionError, OSError):
                        time.sleep(0.05)
                for table, start in (world.gate, world.start_gate), (world.up, world.start):
                    if table[0].poll() is not None:
                        codes.append(("gateway" if table is world.gate else "exchange", table[0].poll()))
                        time.sleep(0.2)
                        with contextlib.suppress(OSError):  # We write down what it says on the same disk. Then it is started the next time.
                            start(0)
            left = {p.name: p.stat().st_size for p in world.streams(0).iterdir()}
            print(f"  while it was full, these ended: {Counter(codes)}. The gateway's folder: {left}")
            print("  said:", Counter(line[:140] for line in world.said(0).splitlines() if "rror" in line or "space" in line or "could not" in line))
            (disk.dir / "filler").unlink()
            time.sleep(1)
            if world.up[0].poll() is not None:
                world.start(0)
            # The gateway writes on a thread, and looks at how that went when it writes the next time. So one from when there was
            # no room can still end, with the first order that comes. Whoever runs it starts it again, and here that is done now.
            world.gate[0].kill()
            world.gate[0].wait()
            world.start_gate(0)
            settle(world, bots)
            same_story(world, before, 0)
            flood.send(3000)
            trade(world, bots, 60)
            settle(world, bots)
            compare(world, bots)
            return "it went on when there was room again, and every message is the same"
        finally:
            for e in world.errors:
                e.close()  # Or the disk is in use.
            world.close()


TESTS = {t.__name__: t for t in (dark, dark_kill, dark_later, real_dark, slow_copy, beside, frozen, one_chaos, full, busy_disk, flood, flood_as_shipped)}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("which", nargs="*", default=list(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    a = parser.parse_args()
    found = 0
    for which in a.which:
        what = TESTS[which](a)
        found += what.startswith("FOUND")
        print(f"{which}: {what}", flush=True)
    sys.exit(found > 0)
