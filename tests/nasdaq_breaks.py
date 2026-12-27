"""Attacks on the gateway beside an exchange that forgets, with the real programs. Each one says what it found.

    python3 tests/nasdaq_breaks.py [--seed 7] dark slow_copy beside frozen flood

    dark       two machines lose their power at the same moment. The released log, which nobody syncs, has a hole near its
               end then, as pages reach a disk in any order. All else is on the disks. Then the day has to go on
    dark_kill  the same without the hole, for comparison
    slow_copy  a gateway with an empty disk gets the day over a slow line, and meanwhile the log moves on
    beside     only the exchange program of a machine is away, for longer than the other one remembers. Its gateway lives on
    frozen     a gateway is frozen (SIGSTOP) for longer than the log keeps, and wakes up
    flood      traders in the exchange's own format send as fast as they can, on one exchange
"""

import argparse
import random
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path

import nasdaq_trade
from nasdaq_forgets import OFTEN, ONE, SMALL, TRADERS, TWO, Flood, World, first_record, same_story, trade  # noqa: F401
from nasdaq_trade import Bot, compare, raw, settle


def snapshots(world, i):
    return max((int(p.name[2:22]) for p in (world.dir / str(i)).glob("R-*.snapshot")), default=0)


def begun(world, a):
    bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
    flood.until_forgotten()
    trade(world, bots, 60)
    settle(world, bots)
    world.whole()
    return bots, flood


def hole(world, i, rnd):
    """One page of the newest file of R never reached the disk, and later ones did. Everything after the last sync may go like that."""
    used = [p for p in sorted((world.dir / str(i)).glob("R-????????.log")) if p.read_bytes()[:8] != bytes(8)]
    data = bytearray(used[-1].read_bytes())
    end = len(data.rstrip(b"\0"))
    pages = end // 16384
    if pages < 3:
        return None
    n = rnd.randrange(1, pages - 1)
    data[n * 16384 : (n + 1) * 16384] = bytes(16384)
    used[-1].write_bytes(data)
    return used[-1].name, n, pages


def dark(a, holes=True):
    world, fine, rnd = World(True, a.seed, options=(*SMALL[:-4], "--snapshot-ms", 1000, "--keep-reports", 5000, "--keep-changes", 4096, "--max-mb", 16, "--behind-mb", 2)), False, random.Random(a.seed)
    try:
        bots, flood = begun(world, a)
        before = {user: raw(world, user) for user in TRADERS}
        # The newest snapshot of each machine is newer than what its gateway saved last. Both are made when a file of the log is full, each by its own clock.
        end, looks, newer = time.monotonic() + 120, 0, 0
        while True:
            flood.send(700)
            looks += 1
            ahead = all(snapshots(world, i) > world.newest_state(i) for i in (0, 1))
            newer += ahead
            if ahead and all(p.stat().st_size for p in (world.dir / "0").glob("R-*.log")):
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


def real_dark(a, cuts=6):
    """The same with a real disk: an image of it is copied in one instant while everybody trades. The copy has what had been
    handed to the disk, and nothing that was still in memory. Then everything goes on from the copy. macOS only."""
    from power_cut import new_disk, run

    work = Path(tempfile.mkdtemp(prefix="flux-dark-"))
    disk, image, rnd = work / "disk", work / "disk.dmg", random.Random(a.seed)
    disk.mkdir()
    new_disk(image, "900m")
    run("hdiutil", "attach", "-nobrowse", "-mountpoint", disk, image)
    was, tempfile.tempdir = tempfile.tempdir, str(disk)
    world, said, lost = None, [], 0
    try:
        for cut in range(cuts):
            world = World(True, a.seed + cut, options=(*SMALL[:-4], "--snapshot-ms", 1000, "--keep-reports", 5000, "--keep-changes", 4096, "--max-mb", 16, "--behind-mb", 2))
            bots, flood = begun(world, a)
            before = {user: raw(world, user) for user in TRADERS}
            end = time.monotonic() + rnd.uniform(1, 6)
            while time.monotonic() < end:
                flood.send(700)
            run("cp", "-c", image, work / "cut.dmg")
            for table in (world.gate, world.up):
                for p in table.values():
                    p.kill()
                for p in table.values():
                    p.wait()
            for e in world.errors:
                e.close()
            run("hdiutil", "detach", "-force", disk)
            (work / "cut.dmg").rename(image)
            run("hdiutil", "attach", "-nobrowse", "-mountpoint", disk, image)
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
                same_story(world, before, world.led())
                said.append(f"goes on, {len(wrong)} logs were mended")
            else:
                lost += 1
                said.append(f"NO GATEWAY HAS THE DAY after 30 s, snapshot and state {newest}, {wrong}")
            print(f"  cut {cut + 1}: {said[-1]}", flush=True)
            world.close()
            world = None
        return f"{'FOUND: ' if lost else ''}{lost} of {cuts} power cuts took the day away"
    finally:
        if world:
            world.close()
        tempfile.tempdir = was
        subprocess.run(["hdiutil", "detach", "-force", disk], capture_output=True)
        shutil.rmtree(work)


class Slow(threading.Thread):
    """A line that carries so many bytes a second from the other gateway."""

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
            threading.Thread(target=self.carry, args=(a, b, 0), daemon=True).start()
            threading.Thread(target=self.carry, args=(b, a, self.rate), daemon=True).start()

    def carry(self, a, b, rate):
        try:
            while data := a.recv(max(1, rate // 50) if rate else 65536):
                b.sendall(data)
                if rate:
                    self.carried += len(data)
                    time.sleep(len(data) / rate)
        except OSError:
            pass
        for s in (a, b):
            s.close()


def slow_copy(a):
    world = World(True, a.seed, options=TWO, gate_options=OFTEN)
    try:
        bots, flood = begun(world, a)
        i = 1 - world.led()
        world.new_disk(i)
        world.whole()
        size = (world.streams(1 - i) / "messages").stat().st_size
        slow = Slow(world.gives[1 - i], size // 25)  # About 25 seconds.
        real, world.gives[1 - i] = world.gives[1 - i], slow.port
        # start_gate() gives the other's port from the same table, so only this one gets the slow line.
        world.start_gate(i)
        world.gives[1 - i] = real
        end = time.monotonic() + 90
        while world.gate[i].poll() is None and not world.has_the_day(i) and time.monotonic() < end:
            flood.send(2000)
        code = world.gate[i].poll()
        print(f"  {size} bytes of messages, {slow.carried} came over the slow line. The gateway says: {world.said(i)[-500:]}")
        return f"FOUND: the gateway ended by itself with code {code}" if code is not None else f"it has the day: {world.has_the_day(i)}"
    finally:
        world.close()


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
        end = time.monotonic() + 60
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
                flood.send(3000)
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


TESTS = {t.__name__: t for t in (dark, dark_kill, real_dark, slow_copy, beside, frozen)}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("which", nargs="*", default=list(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    a = parser.parse_args()
    for which in a.which:
        print(f"{which}: {TESTS[which](a)}", flush=True)
