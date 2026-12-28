"""Attacks on gateways that were away for too long, and on machines that come back with nothing: the real programs.

    python3 tests/nasdaq_away.py                 everything below
    python3 tests/nasdaq_away.py quiet limit     only these
    python3 tests/nasdaq_away.py --seed 7 quiet  the same choices again

    limit     a gateway comes back when the log still has the record it needs, and when that has just gone, while the log moves
              on. Each time its machine has to lead then
    quiet     a gateway without a state of use is back some seconds before its exchange, and nobody trades. What it got
              from the other gateway is too new for its log at first, and later it is just right
    giver     the other gateway has only an old state, or none, or no exchange, or dies at a step of making a newer one
    dies      the other gateway, or all of its machine, dies in the middle of giving the day, and comes back
    expired   the same, and the log forgets meanwhile where the state that is on its way goes on from
    empty     one machine after the other loses its disk, each as soon as the one before has the day
    many      more than twenty snapshots on both machines while orders come in both formats. All is the same on both
    gates     both gateways die, and one machine with them, with its disk or without. They come back in any order
    lost      both gateways are away for too long, or the disk goes that had the day. They say so, nobody is let in, and
              the exchange goes on
    file      the messages of one gateway are gone from its disk, or half of them, and its states are not
    unnoticed the same, and nobody asks for them until the other machine has died
    damaged   both gateways have damaged messages, but never the same ones, and people ask both for all of them

All logs have forgotten their first file by then. At the end every client gets each message of the day once more.
"""

import argparse
import contextlib
import random
import re
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import traceback
from pathlib import Path

import nasdaq_trade
import venue
from nasdaq_breaks import Slow
from nasdaq_forgets import OFTEN, TRADERS, TWO, Flood, World, same_story, trade
from nasdaq_reference import encode
from nasdaq_trade import Bot, ask_all, compare, raw, settle

NATIVE = 1  # The stock of those who use the exchange's own format. No setup here has it, so none of ours meets them.
nasdaq_trade.STOCKS = {9: "AAPL", 2: "MSFT", 7: "BRK.A", 300: "ZVZZT"}
NO_WAY = "no way to begin on this machine"
ENOUGH = 300  # Seconds. What takes longer is stuck.
PIECES = 25_000  # Orders of a day whose messages are more than one piece of 1 MB for the other gateway.


class Machines(World):
    """A disk that is busy for 0.2 s makes the other machine lead, and here that happens all the time. So they wait longer."""

    def tend(self):
        """If a machine leads whose gateway is to stay away, nobody can trade. Then the other one has to lead."""
        super().tend()
        i = self.leader()
        if i in self.away and self.up[1 - i].poll() is None and self.gate[1 - i].poll() is None and not self.alone():
            self.other_leads(i)

    def other_leads(self, i):
        self.kill(self.up, i)
        self.wait("the other one to lead", lambda: self.leader() == 1 - i)
        self.start(i)
        self.whole()

    def files(self, i):
        return sorted(p for p in (self.dir / str(i)).glob("R-????????.log"))

    def megabytes(self, i):
        """Of the log. An old file can be deleted while we look, and then it counts no more."""
        size = 0
        for p in self.files(i):
            with contextlib.suppress(FileNotFoundError):
                size += p.stat().st_size
        return size >> 20

    def newest_file(self, i):
        """The number of the one that is written now. Three more are made ahead, and are all zeros."""
        for p in reversed(self.files(i)):
            try:
                with p.open("rb") as f:
                    if f.read(8) != bytes(8):
                        return int(p.name[2:10])
            except FileNotFoundError:
                pass
        return 0

    def place(self, i):
        """In which file of the log the newest state goes on. 0 if there is none. It can be deleted while we look."""
        while True:
            try:
                return self.file_of_state(i) if self.newest_state(i) else 0
            except FileNotFoundError:
                pass

    def reads(self, i):
        """In which file of the log the gateway of machine i is now. It holds the next one open too. 0: it has not begun."""
        pid = self.gate[i].pid
        maps = Path(f"/proc/{pid}/maps")
        text = maps.read_text() if maps.exists() else subprocess.run(["lsof", "-p", str(pid)], capture_output=True, text=True).stdout
        return min((int(n) for n in re.findall(r"/R-(\d{8})\.log", text)), default=0)

    def sender(self, count, most=12_000):
        """Somebody who sends orders in the exchange's own format, to whichever machine leads. It goes on by itself."""
        ports = ["--port", f"{self.native[0]},{self.native[1]}", "--repair-port", f"{self.repair[0]},{self.repair[1]}", "--feed-port-a", self.old_lines[0], "--feed-port-b", self.old_lines[1]]
        self.floods += 1
        command = [nasdaq_trade.BUILD / "venue_client", "--role", "load", "--trader", 21 + self.floods % 2, "--seed", self.floods, "--count", count, "--most", most, "--lost-reports", "go-on", *ports]
        return subprocess.Popen([str(x) for x in command], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def fill(self, count, a_second=20_000):
        """Makes the log longer by so many records of 96 bytes: cancels of nothing, of which nobody hears."""
        end, ports, s = time.monotonic() + ENOUGH, list(self.native), None
        while count:
            assert time.monotonic() < end, f"the exchange does not take orders in its own format: {self.log()}"
            try:
                if not s:
                    s, hello, _ = venue.come_back(ports[0], 20)
                    done = hello.order
                began, n = time.monotonic(), min(count, 500)
                s.sendall(b"".join(venue.command(venue.CANCEL, done + k + 1, 20, target=1) for k in range(n)))
                venue.answers(s, n)
                done, count = done + n, count - n
                time.sleep(max(0, began + n / a_second - time.monotonic()))
            except (OSError, AssertionError):  # That one does not lead, or not any more.
                s = None
                ports.reverse()
                time.sleep(0.05)
        s.close()

    def forget(self, until, what="the log to forget", rare=None):
        """Makes the log longer until it is so. The gateways that are not away have to keep up, and to save: this is not about
        them. On a busy disk a save can take as long as many files of the log. `rare` is a machine whose gateway saves seldom."""
        end = time.monotonic() + ENOUGH
        while not until():
            assert time.monotonic() < end, f"timed out waiting for {what}: {self.log()}"
            self.fill(5000)
            for i in self.machines:
                if self.gate[i].poll() is None and self.up[i].poll() is None:
                    self.wait(f"the gateway of machine {i} to keep up", lambda i=i: not self.reads(i) or self.newest_file(i) - self.reads(i) <= 1, 60)
                    behind = self.newest_file(i) - self.place(i)
                    if i != rare and self.reads(i) and behind > 2:
                        time.sleep(min(behind - 2, 3))

    def sent(self, sender):
        assert sender.wait(ENOUGH) == 0, f"the exchange did not take orders in its own format: {self.log()}"

    def too_far(self, i):
        """The gateway of machine i is gone until the log has lost the record that its newest state goes on from."""
        self.away[i] = float("inf")
        if self.gate[i].poll() is None:
            self.kill(self.gate, i)
        self.forget(lambda: self.log_begins(i) > self.place(i))

    def back(self, i, *options):
        self.away.pop(i, None)
        self.start_gate(i, *options)

    def day(self, i, seconds=60):
        self.wait(f"the gateway of machine {i} to have the day", lambda: self.has_the_day(i), seconds)

    def refuses(self, i):
        """Nobody gets into the gateway of machine i."""
        try:
            with socket.create_connection(("127.0.0.1", self.soup[i]), 1) as s:
                s.sendall(encode("soup", "Login Request Packet", dict(username="ALPHA", password="secret", requested_session="", requested_sequence_number=1)))
                s.settimeout(1)
                return not s.recv(100)
        except TimeoutError:
            return False
        except OSError:
            return True


class Two:
    """Two machines whose logs have forgotten their first file, with traders. The folder stays if something is wrong."""

    def __init__(self, a, orders=3000, options=TWO):
        self.a, self.orders, self.options = a, orders, (*options, "--quiet-ms", 1000)

    def __enter__(self):
        a = self.a
        self.world = world = Machines(True, a.seed, options=self.options, gate_options=OFTEN)
        try:
            self.rnd = random.Random(a.seed)
            self.bots, self.flood = [Bot(world, user, a.seed) for user in TRADERS], Flood(world, "FLOOD", a.seed)
            self.flood.send(self.orders)
            world.forget(lambda: min(world.log_begins(0), world.log_begins(1)) > 1)
            self.calm()
        except BaseException:
            world.close(keep=True)
            raise
        return self

    def __exit__(self, kind, *_):
        self.world.close(keep=kind is not None)

    def settle(self):
        settle(self.world, self.bots, ENOUGH)

    def calm(self, rounds=60):
        trade(self.world, self.bots, rounds)
        self.settle()
        self.world.whole()

    def told(self):
        return {user: raw(self.world, user) for user in TRADERS}

    def leads_alone(self, i, before):
        """The other machine dies. Machine i has to tell the same story, and to go on with it. Then the other one is back."""
        world = self.world
        for table in (world.up, world.gate):
            if table[1 - i].poll() is None:
                world.kill(table, 1 - i)
        same_story(world, before, i)
        trade(world, self.bots, 40)
        self.settle()
        world.start(1 - i)
        world.start_gate(1 - i)
        world.whole()
        world.day(1 - i)

    def all_the_same(self):
        self.calm()
        compare(self.world, self.bots, others=NATIVE)
        states = [{p.name: p.read_bytes() for p in self.world.streams(i).glob("state-*")} for i in (0, 1)]
        for seq in states[0].keys() & states[1].keys():
            assert states[0][seq] == states[1][seq], f"{seq} is not the same on both machines"


def limit(a):
    with Two(a) as t:
        world = t.world
        for turn in range(4):
            before, i = t.told(), 1 - world.led()
            world.away[i] = float("inf")
            world.kill(world.gate, i)
            needs, gone = world.place(i), turn % 2
            world.forget(lambda n=needs - 1 + gone: world.log_begins(i) > n)
            meanwhile = threading.Thread(target=world.fill, args=(40_000,))
            meanwhile.start()
            time.sleep(t.rnd.uniform(0, 0.3))
            world.back(i)
            world.day(i)
            meanwhile.join()
            world.whole()
            t.leads_alone(i, before)
        t.all_the_same()
        return "it had to lead each time"


def quiet(a):
    with Two(a) as t:
        world, i = t.world, 1 - t.world.led()
        before = t.told()
        world.too_far(i)
        if world.led() == i:
            world.other_leads(i)
        world.kill(world.up, i)
        was = world.newest_state(1 - i)
        world.forget(lambda: world.newest_state(1 - i) > was + 10_000, "a state that machine i can not know")
        t.settle()
        world.back(i)
        time.sleep(t.rnd.uniform(2, 4))
        world.start(i)
        world.whole()
        world.wait(f"the gateway of machine {i}, whose log has all by now, to ask the other one again", lambda: world.has_the_day(i), 20)
        t.leads_alone(i, before)
        t.all_the_same()
        return "it asked again"


def giver(a):
    with Two(a) as t:
        world = t.world
        steps, deaths = t.rnd.sample(["messages-saved", "written", "saved", "named", "dropped"], 2), 0
        for way in ["none", "no exchange", "old", *steps]:
            before, i = t.told(), 1 - world.led()
            other = 1 - i
            if way == "none":  # They are gone from the disk while it runs.
                world.too_far(i)
                for p in world.streams(other).glob("state-*"):
                    p.unlink()
            elif way == "no exchange":
                world.too_far(i)
                world.kill(world.up, other)
            else:  # It saves once, and then only when it is asked. The log that comes to a new disk begins after that.
                world.kill(world.gate, other)
                world.start_gate(other, "--save-ms", 10_000, *(() if way == "old" else ("--die-at", way, "--die-on", 2)))
                world.day(other)
                was = world.newest_state(other)
                world.forget(lambda: world.newest_state(other) > was, rare=other)
                world.forget(lambda: world.newest_file(other) - world.place(other) >= 3, rare=other)
                world.new_disk(i)
            died = world.deaths
            world.back(i)
            end = time.monotonic() + 90
            while not world.has_the_day(i):
                assert time.monotonic() < end, f"{way}: the gateway of machine {i} does not get the day: {world.log()}"
                world.tend()
                time.sleep(0.01)
            deaths += world.deaths - died
            if way == "no exchange":
                world.start(other)
            world.whole()
            world.day(other)
            t.leads_alone(i, before)
        t.all_the_same()
        return f"it gave the day all the same. It died {deaths} times while it made a state: {', '.join(steps)}"


class Held(Slow):
    """A slow line that can also stand still, or be cut. What was on its way is lost then, as when a machine dies."""

    def __init__(self, to, rate):
        self.hold, self.links = False, []
        super().__init__(to, rate)

    def cut(self):
        for s in self.links:
            with contextlib.suppress(OSError):
                s.shutdown(socket.SHUT_RDWR)
        self.links.clear()

    def carry(self, a, b, rate):
        self.links += (a, b)

        class Waits:
            """Our end of the line. It reads nothing while the line stands still."""

            def recv(_, most):
                while self.hold:
                    time.sleep(0.01)
                return a.recv(most)

            def close(_):
                a.close()

        super().carry(Waits() if rate else a, b, rate)


class Line:
    """The gateway of machine i gets the day from the other one over a slow line. It takes about so many seconds."""

    def __init__(self, world, i, seconds):
        self.world, self.i = world, i
        size = sum(p.stat().st_size for p in world.streams(1 - i).glob("*"))
        self.size, self.slow = size, Held(world.gives[1 - i], int(size / seconds))

    def start_gate(self):
        """start_gate() takes the port of the other gateway from this table, so only this one gets the slow line."""
        gives, self.world.gives = self.world.gives, list(self.world.gives)
        self.world.gives[1 - self.i] = self.slow.port
        self.world.back(self.i)
        self.world.gives = gives

    def until(self, part):
        """So much of the day has come."""
        self.world.wait("the day to come over the slow line", lambda: self.slow.carried > part * self.size, 60)


def dies(a):
    with Two(a, orders=PIECES) as t:
        world, carried = t.world, []
        for whole in (False, True):
            before, i = t.told(), 1 - world.led()
            other = 1 - i
            world.new_disk(i)
            world.whole()
            line = Line(world, i, 6)
            line.start_gate()
            line.until(t.rnd.uniform(0.1, 0.8))
            for table in (world.gate, world.up)[: 1 + whole]:
                world.kill(table, other)
            line.slow.cut()
            carried.append(line.slow.carried / line.size)
            if whole:
                world.wait(f"machine {i} to lead alone", lambda: world.leader() == i)
            end = time.monotonic() + t.rnd.uniform(1.5, 3)
            while time.monotonic() < end:
                assert world.refuses(i) and not world.has_the_day(i), f"machine {i} has a part of the day and lets people in: {world.log()}"
            if whole:
                world.start(other)
            world.start_gate(other)
            world.day(other)
            world.day(i)
            world.whole()
            t.leads_alone(i, before)
        t.all_the_same()
        return f"the giver died after {', '.join(f'{x:.0%}' for x in carried)} of the day"


def expired(a):
    with Two(a, orders=PIECES) as t:
        world = t.world
        before, i = t.told(), 1 - world.led()
        other = 1 - i
        world.new_disk(i)
        world.whole()
        line = Line(world, i, 8)
        line.start_gate()
        line.until(t.rnd.uniform(0.2, 0.7))
        line.slow.hold = True
        too_old = world.newest_file(i)
        world.forget(lambda: world.log_begins(i) > too_old)
        world.kill(world.gate, other)
        line.slow.cut()
        time.sleep(t.rnd.uniform(0, 0.5))
        world.start_gate(other)
        line.slow.hold = False
        world.day(other)
        world.day(i, 90)
        world.whole()
        t.leads_alone(i, before)
        t.all_the_same()
        return f"{'a second state was needed' if 'can not be read on' in world.said(i) else 'the first state was enough'}"


def empty(a):
    with Two(a) as t:
        world, before, i = t.world, t.told(), 1 - t.world.led()
        lost = []
        for turn in range(5):
            world.new_disk(i)  # The first one follows. The next one leads.
            if t.rnd.random() < 0.5:  # It is lost once more before it is full, and then its gateway is there first.
                world.kill(world.up, i)
                shutil.rmtree(world.dir / str(i), ignore_errors=True)
                world.start_gate(i)
                time.sleep(t.rnd.uniform(0, 1))
                world.start(i, "--rejoin", "yes")
            else:
                world.start_gate(i)
            world.day(i)
            world.whole()
            world.day(1 - i)
            lost.append(i)
            i = 1 - i if turn != 2 else i
        same_story(world, before, world.led())
        t.leads_alone(0, before)
        t.leads_alone(1, before)
        t.all_the_same()
        return f"the disks of machines {lost} were lost"


class Watch(threading.Thread):
    """Which snapshots and states there were on each machine."""

    def __init__(self, world):
        super().__init__(daemon=True)
        self.world, self.over = world, False
        self.snapshots, self.states = [set(), set()], [set(), set()]
        self.start()

    def run(self):
        while not self.over:
            for i in (0, 1):
                self.snapshots[i] |= {p.name for p in (self.world.dir / str(i)).glob("R-*.snapshot")}
                self.states[i] |= {p.name for p in self.world.streams(i).glob("state-*")}
            time.sleep(0.02)


def many(a, enough=20):
    with Two(a, options=(*TWO, "--keep-mb", 12)) as t:
        world, watch = t.world, Watch(t.world)
        before, began, senders = t.told(), [world.log_begins(i) for i in (0, 1)], []
        end = time.monotonic() + ENOUGH
        while min(map(len, (*watch.snapshots, *watch.states))) < enough:
            assert time.monotonic() < end, f"only {[len(x) for x in (*watch.snapshots, *watch.states)]} snapshots and states"
            senders = [p for p in senders if p.poll() is None] or [world.sender(30_000, 6000), world.sender(30_000, 6000)]
            t.flood.send(500)
            trade(world, t.bots, 5)
            for i in (0, 1):
                world.wait(f"the gateway of machine {i} to keep up", lambda i=i: world.newest_file(i) - world.reads(i) <= 3, 60)
                log = world.megabytes(i)
                assert log <= 12 + 14, f"{log} MB of log on machine {i}"
                assert len(list(world.streams(i).glob("state-*"))) <= 3, f"machine {i} keeps old states"
        for p in senders:
            world.sent(p)
        watch.over = True
        t.calm()
        day = [ask_all(world, i, world.listener.session, world.listener.next - 1) for i in (0, 1)]
        assert day[0] == day[1], "the two machines tell the public different things"
        world.wait("both files of messages to be as long", lambda: len({(world.streams(i) / "messages").stat().st_size for i in (0, 1)}) == 1)
        assert (world.streams(0) / "messages").read_bytes() == (world.streams(1) / "messages").read_bytes(), "the files with the messages are not the same"
        same_story(world, before, world.led())
        now = t.told()
        for i in (0, 1):
            t.leads_alone(i, now)
        t.all_the_same()
        return f"{[len(x) for x in watch.snapshots]} snapshots, {[len(x) for x in watch.states]} states, the logs began with files {began} and now with {[world.log_begins(i) for i in (0, 1)]}, {len(day[0])} public messages"


def gates(a):
    with Two(a) as t:
        world, story = t.world, []
        for leads, blank in t.rnd.sample([(x, y) for x in (True, False) for y in (True, False)], 4):
            before, i = t.told(), world.led() if leads else 1 - world.led()
            gone = [world.gate[0], world.gate[1], world.up[i]]
            t.rnd.shuffle(gone)
            for p in gone:
                p.kill()
            for p in gone:
                assert p.wait() == -9, f"a program died by itself: {world.log()}"
            if blank:
                shutil.rmtree(world.dir / str(i))
            world.wait(f"machine {1 - i} to lead", lambda: world.leader() == 1 - i)
            if t.rnd.random() < 0.7:
                world.fill(t.rnd.randrange(5000, 20_000))  # Far less than what the log keeps.
            back = [lambda: world.start(i, *(("--rejoin", "yes") if blank else ())), lambda: world.start_gate(i), lambda: world.start_gate(1 - i)]
            order = t.rnd.sample(range(3), 3)
            for k in order:
                time.sleep(t.rnd.choice([0, 0.05, 0.5, 1.5]))
                back[k]()
            world.day(1 - i)
            world.day(i)
            world.whole()
            t.settle()
            same_story(world, before, world.led())
            story.append(f"{'the leader' if leads else 'the follower'}{' and its disk' * blank}, back in order {''.join(map(str, order))}")
            t.calm()
            t.leads_alone(i, before)
        t.all_the_same()
        return "; ".join(story)


def lost(a):
    with Two(a) as t:
        world = t.world
        i = 1 - world.led()
        world.new_disk(i)
        world.whole()
        line = Line(world, i, 20)
        line.start_gate()
        line.until(0.2)
        line.slow.hold = True
        way = t.rnd.choice(["disk", "both"])
        if way == "disk":  # The only one that had the day, while the other one has a part of it.
            world.new_disk(1 - i)
            line.slow.cut()
        else:
            for k in (0, 1):
                world.away[k] = float("inf")
                world.kill(world.gate, k)
            world.forget(lambda: all(world.log_begins(k) > world.place(k) for k in (0, 1)))
        for k in (0, 1):
            if world.gate[k].poll() is not None:
                said = world.said(k).count(NO_WAY)
                world.back(k)
                world.wait(f"the gateway of machine {k} to say so", lambda k=k, said=said: world.said(k).count(NO_WAY) > said)
        world.whole()
        end = time.monotonic() + 4
        while time.monotonic() < end:
            for k in (0, 1):
                assert world.refuses(k) and not world.has_the_day(k), f"machine {k} lets people into a day that it does not have: {world.log()}"
        was = world.newest_file(world.led())
        world.fill(30_000)
        assert world.newest_file(world.led()) > was, "the exchange does not go on"
        world.alive()
        return f"{'the disk with the day' if way == 'disk' else 'both gateways too late'}: both stay closed, the exchange goes on"


def file(a):
    with Two(a) as t:
        world, how = t.world, []
        for turn in range(3):
            before, i = {**t.told(), "FLOOD": raw(world, "FLOOD")}, 1 - world.led()
            world.kill(world.gate, i)
            messages = world.streams(i) / "messages"
            how.append(t.rnd.choice(["all of it", "the end", "its bytes"]))
            if how[-1] == "all of it":
                messages.unlink()
            elif how[-1] == "the end":
                with messages.open("r+b") as f:
                    f.truncate(t.rnd.randrange(messages.stat().st_size))
            else:
                messages.write_bytes(bytes(messages.stat().st_size))
            world.start_gate(i)
            world.whole()
            day = ask_all(world, 1 - i, world.listener.session, world.listener.next - 1)
            assert ask_all(world, i, world.listener.session, world.listener.next - 1) == day, f"machine {i} tells the public another story"
            # Most of the file is what FLOOD was told. A gateway may find out only now that it has gone, and then it needs the other
            # one. See `unnoticed` for what comes of it if nobody asks.
            world.other_leads(1 - i)
            same_story(world, before, i)
            t.settle()
            world.whole()
            t.leads_alone(i, before)
        t.all_the_same()
        return f"gone: {', '.join(how)}. It came from the other machine"


def unnoticed(a):
    with Two(a) as t:
        world = t.world
        before, i = {"FLOOD": raw(world, "FLOOD")}, 1 - world.led()
        assert len(before["FLOOD"]) > 1000
        world.kill(world.gate, i)
        (world.streams(i) / "messages").unlink()
        world.start_gate(i)
        world.whole()
        world.day(i)
        time.sleep(10)  # The other gateway is there all the time, and has everything.
        size, said = (world.streams(i) / "messages").stat().st_size, world.said(i)[-200:]
        for table in (world.up, world.gate):
            world.kill(table, 1 - i)
        try:
            same_story(world, before, i)
        except AssertionError as error:
            raise AssertionError(f"10 s after its start the gateway had {size} bytes of messages and had said only {said!r}. Then the other machine died, and: {str(error)[:200]}") from None
        return "a gateway whose messages are gone gets them while it still can"


def damaged(a):
    with Two(a, orders=12_000) as t:
        world = t.world
        before = {user: raw(world, user) for user in (*TRADERS, "FLOOD")}
        name, count = world.listener.session, world.listener.next - 1
        day = ask_all(world, 0, name, count)
        assert day == ask_all(world, 1, name, count)
        # Every block that the newest state of both names is bad on one of them. After the head of 44 bytes a state has their
        # number, and for each its place, size and checksum.
        states = [max(world.streams(i).glob("state-*")).read_bytes() for i in (0, 1)]
        blocks = min((list(struct.iter_unpack("<QII", s[52 : 52 + 16 * int.from_bytes(s[44:52], "little")])) for s in states), key=len)
        assert len(blocks) > 20
        for i in (0, 1):
            with (world.streams(i) / "messages").open("r+b") as f:
                for at, size, _ in blocks[i::2]:
                    at += t.rnd.randrange(size)
                    f.seek(at)
                    byte = f.read(1)
                    f.seek(at)
                    f.write(bytes([byte[0] ^ 1]))
        told, wrong = [None, None], []

        def ask(i):
            try:
                told[i] = ask_all(world, i, name, count)
            except AssertionError as error:
                wrong.append(error)

        asking = [threading.Thread(target=ask, args=(i,)) for i in (0, 1)]
        for x in asking:
            x.start()
        for x in asking:
            x.join()
        assert not wrong, f"each message is still good on one of the machines, but: {wrong[0]}"
        assert told == [day, day], "somebody was told another story"
        same_story(world, before, world.led())
        t.settle()
        world.whole()
        # The other machine's bad places in what only one client can ask for. Nobody has yet, so its gateway must not be alone.
        world.other_leads(world.led())
        same_story(world, before, world.led())
        t.settle()
        world.whole()
        t.leads_alone(world.led(), before)
        t.all_the_same()
        return f"{len(blocks)} blocks, each bad on one of two disks, and nobody was told a bad one"


TESTS = {t.__name__: t for t in (limit, quiet, giver, dies, expired, empty, many, gates, lost, file, unnoticed, damaged)}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("which", nargs="*", default=list(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    a = parser.parse_args()
    failed = []
    for which in a.which:
        began = time.monotonic()
        try:
            said = TESTS[which](a)
            print(f"ok   {which}: {said} ({time.monotonic() - began:.0f} s)", flush=True)
        except Exception:  # The others are still worth knowing.
            traceback.print_exc()
            print(f"FAIL {which}", flush=True)
            failed.append(which)
    sys.exit(len(failed) > 0)


if __name__ == "__main__":
    main()
