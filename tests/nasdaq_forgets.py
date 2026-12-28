"""The gateway beside an exchange that forgets the start of its log: the real programs.

    python3 tests/nasdaq_forgets.py              everything below, about five minutes
    python3 tests/nasdaq_forgets.py steps away   only these
    python3 tests/nasdaq_forgets.py --seed 7 --seconds 60 chaos

    steps     one exchange. nasdaq_gate is killed after each step of saving its state, again and again
    late      one exchange. A gateway that was away for a while goes on. One that was away for more of the
              log than --keep-mb says so and stays closed, and the disk does not fill meanwhile
    away      two machines. A gateway that was away for too long gets the day from the other one, and
              then its machine has to lead
    new_disk  the same with a machine whose disk is new. Once so early that the log still has its first file
    newer     the same, but the newest state of the other gateway is too old for the log of the new disk, and it
              has to make another one
    kept      a gateway was away for a moment. The exchange needs those files of the log no more, but they are still there
    damaged   a byte of the messages changes on the disk of one gateway, and a client wants just those
    no_sense  the newest state on the disk has a right checksum and makes no sense. The gateway goes on from
              the one before it, and does not die of the same one at every start
    chaos     four traders on two machines, while machines, programs and disks go, and gateways stay away

Whatever happened, at the end every client gets each message of the day once more, from the first,
from either machine, and it is what he was told before. The log has forgotten most of the day by then.
"""

import argparse
import contextlib
import shutil
import socket
import subprocess
import sys
import time
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import nasdaq_trade
from nasdaq_reference import decode, encode
from nasdaq_trade import Bot, Exchange, ask_all, compare, log_in, raw, settle

KEEP_MB = 6  # A save takes as long as two or three files of the log when the disk is busy. With less than that the test finds the limit, not a bug.
SMALL = ("--file-mb", 1, "--keep-mb", KEEP_MB, "--snapshot-ms", 100, "--keep-reports", 5000, "--keep-changes", 4096)
ONE = (*SMALL, "--delete-logs", "yes")
TWO = (*SMALL, "--max-mb", 16, "--behind-mb", 2)
OFTEN = ("--save-ms", 50)
TRADERS = tuple(nasdaq_trade.USERS)
nasdaq_trade.USERS["FLOOD"] = (14, "flood", "FRME")


class Flood(Bot):
    """Sends many orders that nobody trades with, so that the log gets long. A thousand of them are about 0.3 MB of it."""

    def send(self, count):
        s, last = self.session, self.session.last_ref.get(0, 0) + count
        end = time.monotonic() + 60
        while s.last_ref.get(0, 0) < last or s.pending:
            assert time.monotonic() < end, f"no answers to the flood: {self.exchange.log()}"
            try:
                while s.last_ref.get(0, 0) < last and len(s.pending) < 400:
                    s.enter("B", 1, "AAPL", 1, time_in_force="3")
                s.poll(0.05 if s.pending else 0)
            except ConnectionError:
                log_in(self.exchange, s)


    def until_forgotten(self):
        """The first file of the log is gone, on every machine."""
        end = time.monotonic() + 100
        while min(self.exchange.log_begins(i) for i in self.exchange.machines) == 1:
            assert time.monotonic() < end, "the log forgets nothing"
            self.send(3000)


class World(Exchange):
    def __init__(self, *args, **more):
        self.deaths, self.away = 0, {}  # A gateway that is away is not started again before this time.
        super().__init__(*args, **more)

    def tend(self):
        for i in self.machines:
            if self.gate[i].poll() is not None and time.monotonic() > self.away.get(i, 0) and self.up[i].poll() is None:
                self.was_killed(self.gate, i)
                self.start_gate(i)
                self.deaths += 1

    def said(self, i):
        return (self.dir / f"stderr{i}").read_text()

    def streams(self, i):
        return self.dir / str(i) / "streams"

    def log_begins(self, i):
        """The number of the oldest file of the log that machine i still has."""
        return min(int(p.name[2:10]) for p in (self.dir / str(i)).glob("[RV]-????????.log"))

    def newest_file(self, i):
        return max(int(p.name[2:10]) for p in (self.dir / str(i)).glob("[RV]-????????.log"))

    def log_mb(self, i):
        size = 0
        for p in (self.dir / str(i)).glob("[RV]-????????.log"):
            with contextlib.suppress(FileNotFoundError):  # Deleted just now.
                size += p.stat().st_size
        return size >> 20

    def native_flood(self, count):
        """Trader 20 trades with trader 21 in the exchange's own format, in stock 1. The clients can meet their orders."""
        port, repair = (",".join(map(str, p[: len(self.machines)])) for p in (self.native, self.repair))  # Of whichever machine leads.
        ports = ["--port", port, "--repair-port", repair, "--feed-port-a", self.old_lines[0], "--feed-port-b", self.old_lines[1]]
        for trader in (20, 21):
            command = [nasdaq_trade.BUILD / "venue_client", "--role", "load", "--trader", trader, "--seed", self.floods, "--count", count // 2, "--lost-reports", "go-on", *ports]
            subprocess.run([str(x) for x in command], check=True, stdout=subprocess.DEVNULL, timeout=60)
            self.floods += 1

    floods = 1

    def file_of_state(self, i):
        """In which file of the log the newest state goes on."""
        return self.file_in(max(self.streams(i).glob("state-*")))

    @staticmethod
    def file_in(state):
        """A snapshot of the exchange begins like a state of the gateway."""
        with state.open("rb") as f:
            return int.from_bytes(f.read(20)[12:], "little")

    def snapshots(self, i):
        return sorted((self.dir / str(i)).glob("R-*.snapshot"))

    def newest_state(self, i):
        return max((int(p.name[6:]) for p in self.streams(i).glob("state-*")), default=0)

    def has_the_day(self, i, number=1):
        """Whether the gateway of machine i answers questions about the first message, or about this one."""
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(("127.0.0.1", 0))
            s.settimeout(0.2)
            ask = dict(session=self.listener.session, sequence_number=number, requested_message_count=1)
            s.sendto(encode("mold", "Request Packet", ask), ("127.0.0.1", self.asks[i]))
            try:
                return decode("mold", s.recv(65536), "Downstream Packet")[1]["sequence_number"] == number
            except TimeoutError:
                return False

    def small(self):
        """What a machine keeps is bounded. Two snapshots of its own, two states, and so much of the log.

        That is --keep-mb before the older snapshot, and all after it. How far that is behind depends on the disk: while a
        slow one stores a snapshot, more files are filled. When nobody trades it stays like that, because a snapshot is only
        taken at the end of a file. So a little is traded until the snapshots have caught up. Ten files have to be enough
        for that. If nothing were deleted, there would only be more."""
        end, files = time.monotonic() + 60, max(self.newest_file(i) for i in self.machines) + 10
        for i in self.machines:
            while (log := self.log_mb(i)) > KEEP_MB + 14:
                assert time.monotonic() < end and self.newest_file(i) < files, f"{log} MB of log on machine {i}"
                self.native_flood(3000)
                time.sleep(0.5)
            states = len(list(self.streams(i).glob("state-*")))
            assert states <= 2, f"{states} states on machine {i}"

    def new_disk(self, i):
        for table in (self.up, self.gate):
            if table[i].poll() is None:
                self.kill(table, i)
        shutil.rmtree(self.dir / str(i))
        self.start(i, "--rejoin", "yes")


def trade(world, bots, rounds):
    for _ in range(rounds):
        for b in bots:
            b.step()
        world.listener.poll()


def same_story(world, before, i):
    """Machine i tells everybody what they were told before, bit by bit. There can be more by now: who
    is not logged in for --linger-ms loses his orders. A connection can end before all is told, because
    the gateway starts again. But what was told until then has to be right."""
    for user, was in before.items():
        end, now = time.monotonic() + 40, []
        while len(now) < len(was):
            assert time.monotonic() < end, f"machine {i} tells {user} only {len(now)} messages, not {len(was)}: {world.log()}"
            now = raw(world, user, i)
            assert now[: len(was)] == was[: len(now)], f"machine {i} tells {user} another story"


def steps(a):
    """Killed after each step of saving. It comes back each time, and the day goes on."""
    points, kills = ["messages-saved", "written", "saved", "named", "dropped"], 0
    world, fine = World(False, a.seed, options=ONE, gate_options=OFTEN), False
    try:
        bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
        for n in range(3 * len(points)):
            world.kill(world.gate, 0)
            world.start_gate(0, "--die-at", points[n % len(points)], "--die-on", 1 + n // len(points))
            before, end = world.deaths, time.monotonic() + 60
            while world.deaths == before:
                assert time.monotonic() < end, f"it never came to {points[n % len(points)]}: {world.log()}"
                flood.send(1000)
                world.tend()
            kills += 1
            trade(world, bots, 40)
        flood.send(1)
        settle(world, bots)
        compare(world, bots)
        world.small()
        assert world.log_begins(0) > 1, "nothing was forgotten"
        fine = True
        return f"{kills} kills, the log begins with file {world.log_begins(0)}, message 1 is still there"
    finally:
        world.close(keep=not fine)


def late(a):
    world, fine = World(False, a.seed, options=ONE, gate_options=OFTEN), False
    try:
        bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
        flood.until_forgotten()
        trade(world, bots, 100)
        settle(world, bots)
        compare(world, bots)
        before = {user: raw(world, user) for user in TRADERS}
        # Somebody trades in the exchange's own format while the gateway is away. First a little, then too much.
        world.kill(world.gate, 0)
        world.native_flood(3000)
        world.start_gate(0)
        settle(world, bots)
        same_story(world, before, 0)
        world.kill(world.gate, 0)
        while world.log_begins(0) <= world.file_of_state(0):
            world.native_flood(20_000)
        world.small()
        world.start_gate(0)
        world.wait("the gateway to say so", lambda: "It stays closed" in world.said(0))
        try:
            bots[0].session.login()
            raise AssertionError("a gateway without the day let somebody in")
        except ConnectionError:
            pass
        fine = True
        return f"the log begins with file {world.log_begins(0)}. The gateway says why it stays closed"
    finally:
        world.close(keep=not fine)


def too_far_behind(world, flood, i):
    """The gateway of machine i is gone until the log has lost the record that its newest state goes on from."""
    world.away[i] = float("inf")
    if world.gate[i].poll() is None:
        world.kill(world.gate, i)
    newest = world.newest_state(i)
    end = time.monotonic() + 60
    while first_record(world, i) <= newest:
        assert time.monotonic() < end, "the log forgets nothing"
        flood.send(3000)
    world.away.clear()


def first_record(world, i):
    while True:
        try:
            with min((world.dir / str(i)).glob("R-????????.log")).open("rb") as f:
                return int.from_bytes(f.read(16)[8:], "little")
        except FileNotFoundError:  # It was deleted while we looked, so another one is the first now.
            pass


def two_ways(a, name):
    """One machine loses what its gateway had. It gets that from the other one, and then it has to lead."""
    world, fine = World(True, a.seed, options=TWO, gate_options=OFTEN), False
    try:
        bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
        if name == "new_disk":  # The first snapshot there is. The log that comes with it has file 1, but not its first record.
            i = 1 - world.led()
            while not list((world.dir / str(1 - i)).glob("R-*.snapshot")):
                flood.send(500)
            settle(world, bots)
            world.new_disk(i)
            world.start_gate(i)
            world.wait("the gateway to have the day with the first snapshot", lambda: world.has_the_day(i), 60)
            world.whole()
        flood.until_forgotten()
        got = 0
        for turn in range(4):
            trade(world, bots, 60)
            settle(world, bots)
            world.whole()
            before = {user: raw(world, user) for user in TRADERS}
            leads = world.led()
            i = 1 - leads if turn % 2 == 0 else leads  # The one that follows, or the one that leads.
            copies = world.said(i).count("blocks of messages from the other gateway")
            if name == "new_disk":
                world.new_disk(i)
                world.start_gate(i)
            else:
                if i == leads:  # Without its gateway nobody could trade. So the other one leads first.
                    world.kill(world.up, i)
                    world.wait("the other one to lead", lambda: world.leader() == 1 - i)
                    world.start(i)
                    world.whole()
                too_far_behind(world, flood, i)
                world.start_gate(i)
            world.wait("the gateway to have the day", lambda: world.has_the_day(i), 60)
            world.whole()
            got += world.said(i).count("blocks of messages from the other gateway") - copies
            settle(world, bots)
            # Now that machine alone.
            if world.led() != i:
                world.kill(world.up, 1 - i)
            world.kill(world.gate, 1 - i)
            same_story(world, before, i)
            trade(world, bots, 60)
            settle(world, bots)
            for table, start in (world.up, world.start), (world.gate, world.start_gate):
                if table[1 - i].poll() is not None:
                    world.was_killed(table, 1 - i)
                    start(1 - i)
            world.whole()
            world.wait("both gateways", lambda: all(world.has_the_day(k) for k in (0, 1)), 60)
        settle(world, bots)
        compare(world, bots)
        world.small()
        assert got == 4, f"it copied {got} times, not 4"
        states = [{p.name: p.read_bytes() for p in world.streams(i).glob("state-*")} for i in (0, 1)]
        for seq in states[0].keys() & states[1].keys():
            assert states[0][seq] == states[1][seq], f"{seq} is not the same on both machines"
        fine = True
        return f"4 times all of the day came from the other gateway, {min(world.log_begins(0), world.log_begins(1)) - 1} files of the log are forgotten"
    finally:
        world.close(keep=not fine)


def away(a):
    return two_ways(a, "away")


def new_disk(a):
    return two_ways(a, "new_disk")


def newer(a):
    """A machine gets a new disk, and its log then begins after the newest state of the other gateway. Nobody trades,
    so that one saves another state only because it is asked."""
    world, fine = World(True, a.seed, options=TWO, gate_options=OFTEN), False
    try:
        bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
        trade(world, bots, 60)
        settle(world, bots)
        gives = world.led()
        i = 1 - gives
        world.kill(world.gate, gives)
        world.start_gate(gives, "--save-ms", 5000)  # It rests for so long after each save.
        end = time.monotonic() + 60
        while True:
            flood.send(500)
            state = world.newest_state(gives)
            snapshot = max((int(p.name[2:22]) for p in (world.dir / str(gives)).glob("R-*.snapshot")), default=0)
            if 0 < state < snapshot:
                break
            assert time.monotonic() < end, f"the newest state is never older than the newest snapshot: {state}, {snapshot}"
        settle(world, bots)
        before = {user: raw(world, user) for user in TRADERS}
        world.new_disk(i)
        assert world.newest_state(gives) == state, "it saved another one meanwhile, so nothing is shown"
        world.start_gate(i)
        world.wait("the gateway to have the day", lambda: world.has_the_day(i), 60)
        assert world.newest_state(gives) > snapshot > state
        world.whole()
        world.kill(world.up, gives), world.kill(world.gate, gives)  # Now that machine alone.
        same_story(world, before, i)
        fine = True
        return "a gateway saves its state when the other one has no use for an older one"
    finally:
        world.close(keep=not fine)


def kept(a):
    world, fine = World(True, a.seed, options=TWO, gate_options=OFTEN), False
    try:
        bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
        flood.until_forgotten()
        trade(world, bots, 60)
        settle(world, bots)
        world.whole()

        def copies(i):
            return world.said(i).count("blocks of messages from the other gateway")

        def a_bit_more():  # Little enough that the log need not forget it, and the snapshots keep up.
            flood.send(300)
            time.sleep(0.1)

        def oldest_snapshot(i):
            while True:
                try:
                    return world.file_in(world.snapshots(i)[0])
                except (FileNotFoundError, IndexError):
                    pass  # Deleted just now.

        # The exchange needs none of the files any more that the gateway has to go on with.
        i = 1 - world.led()
        world.kill(world.gate, i)
        newest, file, had = world.newest_state(i), world.file_of_state(i), copies(i)
        end = time.monotonic() + 60
        while oldest_snapshot(i) <= file + 1:  # It was saved at the end of a file, so it goes on in the next one.
            assert time.monotonic() < end, "no new snapshots"
            a_bit_more()
        for _ in range(3):
            a_bit_more()
        assert first_record(world, i) <= newest + 1, "the log has forgotten what the gateway needs"
        world.start_gate(i)
        world.wait("the gateway to have the day", lambda: world.has_the_day(i), 20)
        assert copies(i) == had, "it had to ask the other gateway"
        settle(world, bots)
        compare(world, bots)
        fine = True
        return "a gateway that was away for a moment went on by itself"
    finally:
        world.close(keep=not fine)


def damaged(a):
    world, fine = World(True, a.seed, options=TWO, gate_options=OFTEN), False
    try:
        bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
        flood.until_forgotten()
        trade(world, bots, 600)
        settle(world, bots)
        world.whole()
        i = world.led()
        before = {user: raw(world, user) for user in (*TRADERS, "FLOOD")}
        public = ask_all(world, i, world.listener.session, world.listener.next - 1)
        file = world.streams(i) / "messages"
        with file.open("r+b") as f:
            size = file.stat().st_size
            for at in range(1000, size, max(1, size // 40)):
                f.seek(at)
                byte = f.read(1)
                f.seek(at)
                f.write(bytes([byte[0] ^ 1]))
        same_story(world, before, i)
        assert ask_all(world, i, world.listener.session, world.listener.next - 1) == public
        assert "messages on the disk are damaged" in world.said(i) and "blocks of messages from the other gateway" in world.said(i)
        settle(world, bots)
        compare(world, bots)
        fine = True
        return "40 bad places, and nobody was told one"
    finally:
        world.close(keep=not fine)


def no_sense(a):
    world, fine = World(False, a.seed, options=ONE, gate_options=OFTEN), False
    try:
        bots, flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
        flood.until_forgotten()
        trade(world, bots, 100)
        settle(world, bots)
        before = {user: raw(world, user) for user in TRADERS}
        world.kill(world.gate, 0)
        newest = max(world.streams(0).glob("state-*"))
        rest = newest.read_bytes()[4:] + b"x"
        newest.write_bytes(zlib.crc32(rest).to_bytes(4, "little") + rest)
        world.start_gate(0)
        same_story(world, before, 0)
        assert "makes no sense" in world.said(0) and world.gate[0].poll() is None
        trade(world, bots, 40)
        settle(world, bots)
        compare(world, bots)
        fine = True
        return "it went on from the state before"
    finally:
        world.close(keep=not fine)


def chaos(a):
    count = dict(kill=0, away=0, disk=0)
    flood = []

    def trouble(world, rnd):
        if not flood:
            flood.append(Flood(world, "FLOOD", a.seed))
        if rnd.random() < 0.7:
            flood[0].send(rnd.randrange(3000))
        for i in world.machines:
            if world.up[i].poll() is not None:
                world.was_killed(world.up, i)
                world.start(i)
        world.tend()
        # Two losses in a row could take the day away for good. The next one waits until all is well again.
        if world.alone() or any(p.poll() is not None for p in world.gate.values()) or not all(world.has_the_day(i) for i in world.machines):
            return 0
        i = world.led() if rnd.random() < 0.6 else rnd.randrange(2)
        roll = rnd.random()
        if roll < 0.25:
            count["disk"] += 1
            world.new_disk(i)
            world.start_gate(i)
        elif roll < 0.5:
            i = 1 - world.led()  # Without the other one's gateway nobody could trade.
            count["away"] += 1
            world.away[i] = time.monotonic() + rnd.uniform(1, 8)
            world.kill(world.gate, i)
        else:
            count["kill"] += 1
            which = rnd.choice(["machine", "exchange", "gate"])
            if which != "gate":
                world.kill(world.up, i)
            if which != "exchange":
                world.kill(world.gate, i)
        return 1

    nasdaq_trade.Exchange, was = World, nasdaq_trade.Exchange
    try:
        nasdaq_trade.run("two machines that forget and lose their disks", True, a.seed, a.seconds, trouble, cut=20_000, loss=0.05, users=TRADERS, options=TWO, gate_options=OFTEN)
    finally:
        nasdaq_trade.Exchange = was
    return f"{count['kill']} kills, {count['away']} gateways away for some seconds, {count['disk']} new disks"


TESTS = {t.__name__: t for t in (steps, late, away, new_disk, newer, kept, damaged, no_sense, chaos)}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("which", nargs="*", default=list(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--seconds", type=float, default=40)
    a = parser.parse_args()
    for which in a.which:
        print(f"ok   {which}: {TESTS[which](a)}", flush=True)


if __name__ == "__main__":
    main()
