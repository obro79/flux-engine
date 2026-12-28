"""Plays one day against the exchange, breaks things while it runs, and gives the verdict.

    make && python3 day/run.py day/scenarios/two-kills.txt
    python3 day/run.py --speak nasdaq day/scenarios/two-kills.txt      the same day in OUCH and ITCH, see nasdaq_run.py

What happens, in this order:
  1. The scenario is read, with "random" written out. The tape is made, or opened.
  2. Is there room? If less than 2 GB would stay free, nothing starts.
  3. Two copies of the exchange and the witness start, then the price followers, then the player.
  4. Each fault is done for real when it is due: a kill is signal 9, a freeze is SIGSTOP. For
     each one there is proof from outside the program that was hit.
  5. When every order is answered, everything stops, and the judge compares the notes, the
     tape and both logs.
  6. The last line is KEPT, STOPPED, BROKEN or NOT KNOWN, and the exit code is 0, 2, 1 or 3.

The judge looks at what was said and stored. This program adds what only it can see: whether
each fault really came, whether anybody was trading when it did, and whether the player itself
was late. If one of those is not certain, the word is NOT KNOWN, whatever the judge says.

The run is written to build/last_day.txt as it was, so it can be played again. Everything
else is in a temporary folder that goes away, unless --keep names a place for it.
"""

import argparse
import bisect
import contextlib
import heapq
import itertools
import json
import os
import re
import secrets
import shutil
import signal

import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "tests")]
import meter  # noqa: E402
import notes  # noqa: E402
import safe_rig  # noqa: E402
import scenario  # noqa: E402
import tape as tapes  # noqa: E402
import venue  # noqa: E402

KILL, STOP, CONT, TERM = signal.SIGKILL, signal.SIGSTOP, signal.SIGCONT, signal.SIGTERM
MS, SECOND = 10**6, 10**9
KEPT, STOPPED, BROKEN, NOT_KNOWN = "KEPT", "STOPPED", "BROKEN", "NOT KNOWN"
CODES = {KEPT: 0, STOPPED: 2, BROKEN: 1, NOT_KNOWN: 3}
KEEP_FREE = 2 << 30  # Bytes that stay free on this disk, whatever happens.
PATIENCE = 20 * SECOND  # So long a fault waits for both copies to hold the same log.
HEALED = 10  # So many seconds without any answer, after the last fault, and the day is over.
LATE, LATE_PART = 5 * MS, 0.01  # The player's own lateness that spoils a run: more than this, in more than this part.
NAMES = ("copy 0", "copy 1", "the witness")
WITNESS = 2


class Refused(Exception):
    """Nothing was started. Says why."""


class Cannot(Exception):
    """The run cannot go on, so nobody can say how it went."""


def now_ns():
    """The clock of the exchange and the player, so that all notes can be compared."""
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW if sys.platform == "darwin" else time.CLOCK_BOOTTIME)


def free(path):
    return shutil.disk_usage(path).free


class Guard:
    """All programs of a run are in one group. A helper ends that group and removes the folder if
    this program dies, even by kill -9. So it is there before the folder and before any of them."""

    HELPER = 'cat; kill -s KILL -- "-$1"; sleep 0.3; test -z "$2" || rm -rf -- "$2"'

    def __init__(self, folder):
        quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
        self.anchor = subprocess.Popen(["cat"], stdin=subprocess.PIPE, process_group=0, **quiet)
        self.helper = subprocess.Popen(
            ["/bin/sh", "-c", self.HELPER, "helper", str(self.anchor.pid), str(folder or "")],
            stdin=subprocess.PIPE, start_new_session=True, **quiet,
        )  # fmt: skip

    def spawn(self, command, **pipes):
        return subprocess.Popen([str(x) for x in command], process_group=self.anchor.pid, **pipes)

    def close(self):
        for p in (self.anchor, self.helper):
            p.kill()
            p.wait()
            p.stdin.close()


class Machines(safe_rig.Rig):
    """The two copies and the witness, as tests/safe_rig.py starts them, but guarded."""

    def __init__(self, build, folder, plan, guard, lines):
        # Not super().__init__: that one makes its own folder, and a price follower in Python.
        self.dir, self.build, self.store = folder, build, plan.store
        self.quiet = plan.silence or 200 * MS
        self.waits = ["--quiet-ms", str(self.quiet // MS), "--beat-ms", str(max(1, self.quiet // MS // 10))]
        self.proxy, self.up, self.others = {}, {}, []
        # The judge needs the whole log. By itself a copy deletes what is old.
        self.more = ("--keep-mb", 64 + (110 * lines >> 20))
        ports = venue.free_ports(9)  # In one go. Two calls could give the same one.
        self.peers, self.ports, self.repair, self.lines = ports[:3], ports[3:5], ports[5:7], ports[7:]
        self.errors = [open(folder / f"stderr{i}", "a") for i in range(4)]
        self.woken = 0  # When one that stood still or was dead went on last.
        self.spawn = guard.spawn

    def command(self, i, *options):
        return super().command(i, *self.waits, *options)

    def begin(self):
        for i in range(3):
            self.start(i, "--new", "yes")
        self.whole()

    def say(self, i, words):
        self.errors[i].write(f"pair {i}: term 0 {words}\n")  # What it said in its last life is over.
        self.errors[i].flush()

    def start(self, i, *options):
        self.say(i, "starts")
        self.up[i] = self.spawn(self.command(i, *options), stdin=subprocess.DEVNULL, stderr=self.errors[i])
        self.woken = now_ns()

    def alive(self, i):
        return self.up[i].poll() is None

    def hit(self, i, sign):
        self.up[i].send_signal(sign)

    def kill(self, i):
        """What the system says about its end, or None if it lives on."""
        self.hit(i, KILL)
        try:
            code = self.up[i].wait(5)
        except subprocess.TimeoutExpired:
            return None
        self.say(i, "is dead")
        return code

    def stands_still(self, i):
        """Has the system told us, its parent, that it was stopped? It says so once for each stop."""
        p = self.up[i]
        pid, status = os.waitpid(p.pid, os.WNOHANG | os.WUNTRACED)
        if pid and not os.WIFSTOPPED(status):
            p.returncode = os.waitstatus_to_exitcode(status)
        return bool(pid) and os.WIFSTOPPED(status) and os.WSTOPSIG(status) == STOP

    def wake(self, i):
        self.up[i].send_signal(CONT)
        self.woken = now_ns()

    def the_same(self):
        """Do both copies hold the same log? The leader says so. Not to be trusted for a moment after
        something came back, because it may not have noticed yet."""
        return now_ns() - self.woken > 2 * self.quiet and all(map(self.alive, (0, 1))) and not self.alone()

    def close(self):
        for p in [*self.up.values(), *self.others]:
            p.kill()
        for p in [*self.up.values(), *self.others]:
            p.wait()
            for pipe in (p.stdin, p.stdout):
                if pipe:
                    pipe.close()
        for f in self.errors:
            f.close()


class Follower:
    """A price follower. It can be told to lose packets, and says how many it threw away."""

    def __init__(self, machines, seen, seed):
        self.p = machines.spawn(
            [*self.command(machines, seen), "--seed", seed],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=machines.errors[3], text=True,
        )  # fmt: skip
        machines.others.append(self.p)
        self.losing = {"A": 0, "B": 0}
        self.said = {}  # Its last answer.

    def command(self, machines, seen):
        return [machines.build / "venue_client", "--role", "watch", "--seen", seen, "--told", "yes", *machines.client_ports()]

    def lose(self, lines, percent):
        """Returns how many packets of each line it has thrown away so far."""
        for line in lines:
            self.losing[line] = percent * 10
        try:
            self.p.stdin.write(f"lose {self.losing['A']} {self.losing['B']}\n")
            self.p.stdin.flush()
            self.said = json.loads(self.p.stdout.readline())
            thrown = self.said["thrown"]
        except (OSError, ValueError, KeyError):
            return None
        return dict(zip("AB", thrown, strict=True))


class Breaker(threading.Thread):
    """Does the faults, one after another, and collects the proof for each."""

    def __init__(self, run, groups):
        super().__init__(daemon=True)
        self.run_, self.machines, self.follower = run, run.machines, run.followers[0]
        self.news = threading.Condition()
        self.count = itertools.count()
        self.todo = []  # A heap of (when, number, what to do).
        self.waiting = 0  # Groups that have not begun.
        self.open = []  # What is broken now, and what hangs on it. Prices do not count.
        self.done = []  # A dict for each program that was hit, and each loss of prices, in order.
        self.losing = []  # Every loss of prices that goes on now. Two may overlap.
        self.tried = 0  # Lines of the scenario that had their turn.
        self.over, self.error = False, None
        for group in groups:
            self.add(group, run.due(group[0].at))
        self.start()

    def add(self, group, at):
        with self.news:
            self.waiting += 1
            self.at(at, self.begin, group, at)

    def at(self, when, job, *about):
        with self.news:
            heapq.heappush(self.todo, (when, next(self.count), job, about))
            self.news.notify()

    def run(self):
        try:
            while True:
                with self.news:
                    while not self.over and (not self.todo or self.todo[0][0] > now_ns()):
                        left = (self.todo[0][0] - now_ns()) / SECOND if self.todo else 1
                        self.news.wait(min(max(left, 0.0001), 1))
                    if self.over:
                        return
                    _, _, job, about = heapq.heappop(self.todo)
                job(*about)
        except Exception as e:  # The main thread looks at this.
            self.error = e

    def busy(self):
        with self.news:
            return bool(self.waiting or self.open or any(f["end"] is None and not f["for_good"] for f in self.done))

    def begin(self, group, asked):
        now = now_ns()
        if any(f.what != "lose" for f in group):
            if self.open or not self.machines.the_same():
                if now - asked < PATIENCE:
                    return self.at(now + 2 * MS, self.begin, group, asked)
                for f in group:
                    self.note(f, asked, "nobody", end=now, why="the two copies never held the same log again")
                self.waiting -= 1
                self.tried += len(group)
                return
            self.open += group
        at = now
        for f in group:
            at += f.after or 0
            self.at(at, self.do, f, asked + (at - now))
        self.waiting -= 1

    def note(self, f, asked, whom, **more):
        said = {"line": f.text(), "what": f.what, "to": whom, "planned": f.planned, "begin": now_ns(), "end": None}
        said |= {"waited_ms": 0, "proof": None, "led": False, "for_good": f.what == "kill" and f.lasts is None} | more
        if said["end"]:
            said["end"] = max(said["end"], said["begin"])  # The end was read off the clock first, and the judge takes no fault that ends before it begins.
        said["waited_ms"] = round((said["begin"] - asked) / MS, 1)
        self.done.append(said)
        self.run_.changed()
        return said

    def end(self, f, *notes):
        for note in notes:
            note["end"] = now_ns()
        self.open = [o for o in self.open if o is not f]
        self.run_.changed()

    def do(self, f, asked):
        self.tried += 1
        if f.what == "lose":
            return self.lose(f, asked)
        leader = self.machines.leader()
        who = {scenario.LEADER: [leader], scenario.FOLLOWER: [1 - leader if leader is not None else None]}
        who = who.get(f.to, [WITNESS] if f.to == scenario.WITNESS else [leader, WITNESS])
        if None in who:
            self.note(f, asked, "nobody", end=now_ns(), why="nobody was leading")
            return self.end(f)
        (self.kill if f.what == "kill" else self.freeze)(f, asked, who, leader)

    def kill(self, f, asked, who, leader):
        notes = []
        for i in who:
            alive = self.machines.alive(i)
            notes.append(self.note(f, asked, NAMES[i], led=i == leader))
            code = self.machines.kill(i)
            if alive and code == -KILL:
                notes[-1]["proof"] = "ended by signal 9"
            else:
                notes[-1]["why"] = "it was dead already" if not alive else f"it ended with {code}" if code else "it lives on"
        if f.lasts is None:
            self.open = [o for o in self.open if o is not f]  # It stays dead, and that holds up nobody.
        else:
            self.at(notes[0]["begin"] + f.lasts, self.back, f, who, notes)

    def back(self, f, who, notes):
        for i in who:
            if not self.machines.alive(i):
                self.machines.start(i)
        self.end(f, *notes)

    def freeze(self, f, asked, who, leader):
        notes = []
        for i in who:
            notes.append(self.note(f, asked, NAMES[i], led=i == leader))
            if self.machines.alive(i):
                self.machines.hit(i, STOP)
        self.look(f, who, notes)

    def look(self, f, who, notes):
        """Asks until the system says that they stand still, and lets them go when it is time."""
        now, begin = now_ns(), notes[0]["begin"]
        for i, note in zip(who, notes, strict=True):
            if not note["proof"] and self.machines.alive(i) and self.machines.stands_still(i):
                note["proof"] = "the operating system says that it stands still"
        if all(n["proof"] for n in notes) or now > begin + f.lasts:
            return self.at(begin + f.lasts, self.wake, f, who, notes)
        self.at(now + MS, self.look, f, who, notes)

    def wake(self, f, who, notes):
        for i, note in zip(who, notes, strict=True):
            if self.machines.alive(i):
                self.machines.wake(i)
            else:
                note["proof"], note["why"] = None, "it died"
        self.end(f, *notes)

    def lose(self, f, asked):
        lines = scenario.LINES[f.to]
        note = self.note(f, asked, f"prices on {f.to}")
        self.losing.append(f)
        self.at(note["begin"] + f.lasts, self.found, f, note, lines, self.throw_away(lines))

    def throw_away(self, lines):
        """As many as the losses that go on now ask for. So the end of one is not the end of another."""
        thrown = None
        for line in lines:
            thrown = self.follower.lose(line, max([f.percent for f in self.losing if line in scenario.LINES[f.to]], default=0))
        return thrown

    def found(self, f, note, lines, before):
        self.losing = [o for o in self.losing if o is not f]
        after = self.throw_away(lines)
        if before and after:
            note["packets"] = sum(after[line] - before[line] for line in lines)
        if note.get("packets"):
            note["proof"] = f"{note['packets']} packets thrown away"
        else:
            note["why"] = "no packet was thrown away"
        self.end(f, note)

    def stop(self):
        with self.news:
            self.over = True
            self.news.notify()
        self.join()


class Run:
    """One run, from the scenario to the verdict. The page (stage.py) looks in while it goes on."""

    # What nasdaq_run.py has others for.
    SPEAK = "flux"
    PROGRAMS = ("safe", "pair", "player", "judge")
    MACHINES, FOLLOWER, BREAKER, PLAYER, HEARD, ANSWERS = Machines, Follower, Breaker, "player", "heard", notes.Heard

    def __init__(self, plan, build, keep=None, say=print, changed=lambda: None):
        self.plan, self.build, self.say, self.changed = plan, Path(build).resolve(), say, changed
        self.keep = keep
        self.machines = self.breaker = self.player = self.tape = None
        self.followers, self.start_, self.trouble = [], None, []
        self.player_said = {}  # What it printed at its end.
        self.meter = None
        self.heard_rows, self.newest, self.moved = 0, {}, 0  # What was heard so far, and when an answer last came.
        self.stopping = threading.Event()  # Set it from anywhere, and all ends early.
        self.asking = threading.Lock()  # The judge is asked by one at a time, and by nobody once the folder goes.
        self.phase = "starting"
        self.logs = (0, 1)  # Whose logs the judge gets.
        if plan.speak != self.SPEAK:
            raise Refused(f"this day speaks {plan.speak}, and only day/run.py plays that")
        missing = [p for p in self.PROGRAMS if not (self.build / p).exists()]
        if missing:
            raise Refused(f"run make first, {', '.join(missing)} not built")
        self.dir = Path(keep).resolve() if keep else Path(tempfile.gettempdir()) / f"flux-day-{secrets.token_hex(6)}"
        if self.dir.exists():
            raise Refused(f"{keep or self.dir} is there already")
        self.guard = Guard(None if keep else self.dir)
        try:
            self.dir.mkdir(0o700, parents=True)
            self.prepare()
        except BaseException:
            self.close()
            raise

    def prepare(self):
        try:
            if self.plan.stocks > 1:
                if not (self.build / "day").exists():
                    raise Refused("run make first, day not built")
                self.tape = tapes.many_stocks(self.dir / "tape", self.build, self.plan.seed, self.plan.stocks)
            elif self.plan.seed is not None:
                self.tape = tapes.made_up(self.dir / "tape", self.plan.seed, self.plan.seconds)
            else:
                self.tape = tapes.read(self.plan.tape)
        except tapes.BadTape as e:
            raise Refused(str(e)) from None
        self.plan.check_against(self.tape.first, self.tape.last)
        need, there = self.room(), free(self.dir)
        self.say(f"disk: this run may need {need / 1e9:.2f} GB, and {there / 1e9:.1f} GB are free")
        if there - need < KEEP_FREE:
            raise Refused("less than 2 GB would stay free on the disk, so nothing was started")
        if self.tape.real:
            self.say("Real Nasdaq orders. Do not publish.")
        (self.dir / "scenario.txt").write_text(self.plan.text())

    def room(self):
        return room_for(self.tape)

    def due(self, at):
        """Market time as our clock's. The plan is fixed when the player has begun."""
        return self.start_ + round((at - self.tape.first) / self.plan.speed)

    def market(self, now):
        return self.tape.first + round((now - self.start_) * self.plan.speed)

    def go(self):
        """Plays the day. After this everything has stopped, and the notes are complete."""
        try:
            self.machines = self.MACHINES(self.build, self.dir, self.plan, self.guard, self.tape.lines)
            self.machines.begin()
            self.followers = [self.FOLLOWER(self.machines, self.dir / f"seen{i}", i + 1) for i in range(2)]
            for follower in self.followers:
                if not follower.lose("AB", 0):
                    raise Cannot(f"a price follower did not start: {self.last_words(3)}")
            self.meter = meter.Meter(self.programs, self.dir, now_ns)
            self.begin_player()
            self.breaker = self.BREAKER(self, scenario.groups(self.plan.faults))
            self.phase = "playing"
            self.changed()
            self.watch()
        except AssertionError as e:  # From the rig.
            raise Cannot(str(e)) from None
        finally:
            self.phase = "ending"
            self.changed()
            if self.breaker:
                self.breaker.stop()
            if self.meter:
                self.meter.stop()
        self.finish()

    def programs(self):
        """What the meter looks at. The witness and this program itself do next to nothing."""
        alive = {name: self.machines.up.get(i) for i, name in enumerate(NAMES)}
        alive |= {f"follower {i}": f.p for i, f in enumerate(self.followers)} | {"the player": self.player}
        return {name: p.pid for name, p in alive.items() if p and p.returncode is None}

    def player_ports(self):
        return self.machines.ports

    def begin_player(self):
        command = [self.build / self.PLAYER, "--tape", self.tape.path, "--notes", self.dir, "--speed", self.plan.speed]
        command += ["--port", ",".join(map(str, self.player_ports()))]
        self.player = self.machines.spawn(
            command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=self.machines.errors[3], text=True
        )
        self.machines.others.append(self.player)
        # First come the orders that wait at the start. Then it says when the first timed one is due.
        while not (m := re.search(r"first timed line is due at (\d+)", self.last_words(3, 10**6))):
            if self.player.poll() is not None or self.stopping.wait(0.005):
                raise Cannot(f"the player did not start: {self.last_words(3)}")
        self.start_ = int(m[1])

    def last_words(self, i, most=300):
        return (self.dir / f"stderr{i}").read_text()[-most:].strip()

    def press(self, *group, planned=False):
        """Somebody pressed a button. The fault gets a line of its own, so this run can be repeated."""
        now = now_ns()
        at = max(self.tape.first, self.market(now)) // MS * MS
        first, *rest = group
        group = [scenario.replace(first, at=at, planned=planned), *(scenario.replace(f, planned=planned) for f in rest)]
        self.plan = self.plan.with_fault(*group)
        (self.dir / "scenario.txt").write_text(self.plan.text())
        self.breaker.add(group, now)

    def look_for_answers(self):
        """The player notes what it hears row by row, in a file with room at its end. So the last row can be searched,
        and from there back the last answer. Refusals do not count: a player that is let in nowhere gets them all the time."""
        with open(self.dir / "heard", "rb") as f:
            row = lambda n, size: os.pread(f.fileno(), size, n * notes.HEARD.size)  # noqa: E731
            rows, known = os.fstat(f.fileno()).st_size // notes.HEARD.size, self.heard_rows
            self.heard_rows = known + bisect.bisect_left(range(known, rows), True, key=lambda n: not any(row(n, 8)))
            for n in reversed(range(known, self.heard_rows)):
                _, number, request, _, trader = notes.HEARD.unpack(row(n, notes.HEARD.size))
                if number and request and number > self.newest.get(trader, 0):
                    self.newest[trader], self.moved = number, now_ns()
                    return

    def watch(self):
        """Until every order is answered. Sees to it that nothing goes wrong unseen."""
        last_due = self.due(self.tape.last)
        while self.player.poll() is None or self.breaker.busy():
            time.sleep(0.02)
            if self.stopping.is_set():
                raise Cannot("the run was stopped before its end")
            if self.breaker.error:
                raise self.breaker.error
            if free(self.dir) < KEEP_FREE:
                raise Cannot("the disk was filling up, so the run was stopped")
            broken = {n["to"] for n in list(self.breaker.done) if n["end"] is None}
            for i, name in enumerate(NAMES):
                if not self.machines.alive(i) and name not in broken and self.machines.up[i].returncode != -KILL:
                    raise Cannot(f"{name} ended by itself: {self.last_words(i)}")
            for follower in self.followers:
                if follower.p.poll() is not None:
                    raise Cannot(f"a price follower ended by itself: {self.last_words(3)}")
            self.look_for_answers()  # One that is only slow may take as long as it needs. How slow is said at the end.
            whole_at = max([last_due, self.moved, *(n["begin"] if n["for_good"] else n["end"] or now_ns() for n in list(self.breaker.done))])
            if self.player.poll() is None and now_ns() > whole_at + (HEALED + 1) * SECOND:
                self.trouble.append(f"the player still waits, and nobody was answered for {HEALED} s after the last fault")
                return self.player.kill()

    def finish(self):
        """Everything stops, in an order that lets both logs become whole."""
        with contextlib.suppress(ValueError):
            self.player_said = json.loads(self.player.stdout.read())
        if self.player.returncode not in (0, -KILL):
            self.trouble.append(f"the player gave up: {self.last_words(3)}")
        for i in range(3):
            if not self.machines.alive(i):  # Killed, and not to come back while the day lasts.
                self.machines.start(i)
        with contextlib.suppress(AssertionError):  # If they never agree, the judge sees that they differ.
            self.machines.wait("both copies to hold the same log", self.machines.the_same, HEALED)
        time.sleep(0.3)  # For the last of the prices.
        for follower in self.followers:
            follower.p.send_signal(TERM)
            if self.ended(follower.p, "a price follower"):
                self.trouble.append(f"a price follower failed: {self.last_words(3)}")
        for i in range(3):  # All at one moment, or the last one would take over and write that down.
            self.machines.up[i].send_signal(TERM)
        for i in range(3):
            if self.ended(self.machines.up[i], NAMES[i]):
                self.trouble.append(f"{NAMES[i]} failed at the end: {self.last_words(i)}")

    def ended(self, p, name, seconds=30):
        """Its exit code. What it still has to say is read and not used: a price follower ends with its whole book, and
        if nobody took that it would wait for ever."""
        try:
            p.communicate(timeout=seconds)
        except subprocess.TimeoutExpired:
            self.trouble.append(f"{name} did not end within {seconds} s")
            p.kill()
            return 0  # Said already.
        return p.returncode

    # What the judge gets, and what it said.

    def fault_notes(self):
        """The faults in the judge's words. One that did not come has no proof, and the judge asks for one."""
        end, lines = now_ns(), []
        for n in self.breaker.done if self.breaker else []:
            proof = {"kill": "signal=9", "freeze": "state=T"}.get(n["what"], f"packets={n.get('packets', 0)}")
            whom = n["to"].replace(" ", "-")
            lines.append(f"{n['begin']} {n['end'] or end} {n['what']} {whom} {proof if n['proof'] else 'none'}")
        return "\n".join(lines or ["none"]) + "\n"

    def ask_judge(self, name="verdict", same_as=None):
        """Also while the day goes on. Then it says NOT KNOWN at best, but what it compared counts."""
        with self.asking:
            return self.asked(name, same_as)

    def judge_command(self, said, faults, logs):
        command = [self.build / "judge", "--tape", self.tape.path, "--sent", self.dir / "sent", "--ready", self.dir / "ready"]
        command += ["--heard", self.dir / "heard"]
        for i in range(len(self.followers)):
            command += ["--seen", self.dir / f"seen{i}"]
        for i in logs:
            command += ["--log", self.dir / str(i)]
        return [*command, "--faults", faults, "--speed", self.plan.speed, "--allow-ms", self.plan.allow // MS, "--json", said]

    def asked(self, name, same_as):
        if self.stopping.is_set():
            raise Cannot("the run was stopped before its end")
        faults, said = self.dir / f"{name}.faults", self.dir / f"{name}.json"
        faults.write_text(self.fault_notes())
        command = self.judge_command(said, faults, self.logs)
        command += ["--same-as", same_as] if same_as else []
        judge = self.guard.spawn(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        latest = now_ns() + 600 * SECOND
        try:
            while True:
                try:
                    out, err = judge.communicate(timeout=0.2)
                    break
                except subprocess.TimeoutExpired:
                    if self.stopping.is_set():
                        raise Cannot("the run was stopped before its end") from None
                    if now_ns() > latest:
                        raise Cannot("the judge needed more than 10 minutes") from None
        except BaseException:
            judge.kill()
            judge.communicate()
            raise
        if judge.returncode not in (0, 1, 2, 3):
            raise Cannot(f"the judge failed with {judge.returncode}: {err.strip()}")
        return json.loads(said.read_text()), out

    def close(self):
        self.stopping.set()
        if self.breaker and self.breaker.is_alive():
            self.breaker.stop()
        if self.machines:
            self.machines.close()
        with self.asking:  # Another thread may have asked the judge, who writes into the folder.
            if not self.keep:
                shutil.rmtree(self.dir, ignore_errors=True)
        self.guard.close()  # Last, so that a kill -9 until now leaves nothing either.

    def result(self, said=None, same_as=None):
        """The judge's word, and what only this side can know. A broken promise stays one, but
        nothing else counts if the faults or the player were not what the scenario says."""
        judged, words = said or self.ask_judge(same_as=same_as)
        names, heard = notes.Names(self.tape), self.ANSWERS(self.dir / self.HEARD)
        heard.read()
        sent, answered = notes.times(self.dir / "sent"), heard.answered_at(names)
        self.about_faults(names, heard, sent, answered)
        doubts = list(self.trouble)
        for n in self.breaker.done:
            if not n["proof"]:
                doubts.append(f"nothing shows that this happened: {n['line']}. {n.get('why', '')}".strip(". "))
            elif not n["orders_due"] and n["what"] != "lose":
                doubts.append(f"no order was due while this lasted: {n['line']}")
        if missing := len(self.plan.faults) - self.breaker.tried:
            doubts.append(f"{missing} of the planned faults did not come")
        late = self.lateness(names)
        if late["part"] > LATE_PART:
            doubts.append(f"the player itself was over {LATE // MS} ms late with {late['part']:.2%} of its orders, and {LATE_PART:.0%} is allowed")
        word = judged["word"]
        if word != BROKEN and doubts:
            word = NOT_KNOWN
        return {
            "word": word,
            "why": [judged["why"]] if word == BROKEN else doubts + judged["unknown"] + judged["stopped"],
            "judge": judged,
            "words": words,
            "faults": self.breaker.done,
            "late": late,
            "speed": self.speed(heard, answered),
            "used": self.meter.result(self.start_, heard.when[-1] if heard.when else self.start_),
            "answered": len(heard.when),
            "lost": self.lost(heard, judged),
        }

    def speed(self, heard, answered):
        """How fast the day really went: until the last answer, and not until the last order was due. And how long
        the answers took, counted from when each order was due. So whatever waited in a queue is in it."""
        planned = (self.tape.last - self.tape.first) / self.plan.speed
        took = (heard.when[-1] if heard.when else 0) - self.start_
        said = {"asked": self.plan.speed, "reached": round(self.plan.speed * planned / took, 3) if took > 0 else 0}
        return said | {"seconds": round(took / SECOND, 1), "answer": self.player_said.get("answer")}

    def lost(self, heard, _judged):
        """Orders that were answered and are not in the log."""
        return notes.lost(heard.told, self.taken())

    def taken(self):
        """What the log of the copy that led last has of each trader."""
        leader = self.machines.leader()
        log = notes.Log(self.dir / str(leader or 0))
        log.read()
        return log.taken

    def about_faults(self, names, heard, sent, answered):
        """How much was going on when it broke, and how long until somebody was answered again."""
        due = [self.due(t) for t in names.due[names.standing :]]
        for n in self.breaker.done:
            begin, end = n["begin"], max(n["end"] or now_ns(), n["begin"] + self.machines.quiet)
            n["orders_due"] = bisect.bisect_right(due, end) - bisect.bisect_left(due, begin)
            n["orders_on_their_way"] = sum(1 for s, a in zip(sent, answered, strict=True) if 0 < s <= begin and not 0 < a <= begin)
            again = heard.next_after(begin) if n["led"] else None  # The end of a follower or the witness stops nobody.
            others = [o["begin"] for o in self.breaker.done if o["begin"] > begin and o["what"] == "kill"]
            if n["what"] == "kill" and again and not any(o < again for o in others):
                n["answers_again_ms"] = round((again - begin) / MS, 1)

    def lateness(self, names):
        """The player's own: when it came to each line, less when that was due. Waiting for the
        exchange is not in it. If it stood still, it came late to all that was due meanwhile."""
        ready = notes.times(self.dir / "ready")
        timed = range(names.standing + 1, len(ready))
        late = sum(not ready[n] or ready[n] - self.due(names.due[n - 1]) > LATE for n in timed)
        still = self.player_said.get("stood_still_ms", 0)
        return {"orders": len(timed), "late": late, "stood_still_ms": still, "part": late / len(timed) if timed else 1}


def room_for(tape):
    """Bytes, at the most. Worked out from the sizes of the records, and compared with real runs in tests/day_stage.py."""
    waiting, traders = tape.crowd()
    reports = 88 * min(100_000 * traders, tape.lines + 2 * tape.trades)
    # A copy keeps two snapshots and may be writing a third. Each holds the orders that wait, twice.
    snapshot = reports + 32 * min(1 << 20, 2 * tape.lines) + 64 * waiting
    # The journal goes back to the older of the two, and between two the log grows by as much as one weighs.
    journal = 150 * min(tape.lines, 2 * snapshot // 96)
    # And the log, files made ahead of time, and the tail of the journal.
    copy = 96 * tape.lines + journal + 3 * snapshot + 10 * (16 << 20) + (128 << 20)
    seen = 48 * (tape.lines + 2 * tape.trades) * 1.1
    return int(2 * copy + 2 * seen + (240 + 16 + 32) * tape.lines + (64 << 20))  # The player sets aside 240 for the answers to a line.


def tell(result, say):
    """What a person reads. The word comes last."""
    say(result["words"].rstrip())
    for n in result["faults"]:
        extra = [f"waited {n['waited_ms']} ms"] if n["waited_ms"] > 100 else []
        extra += [f"{n['orders_on_their_way']} orders on their way"]
        extra += [f"answers again after {n['answers_again_ms']} ms"] if "answers_again_ms" in n else []
        say(f"  {n['line']}\n      {n['to']}: {n['proof'] or 'NO PROOF'}, {', '.join(extra)}")
    late = result["late"]
    say(f"  the player: {late['late']} of {late['orders']} orders over {LATE // MS} ms late by its own fault, and it stood still for {late['stood_still_ms']:.0f} ms at most")
    say_numbers(result, say)
    if result["lost"] is not None:
        say(f"  confirmed orders lost: {result['lost']} of {result['answered']}")
    for why in result["why"]:
        say(f"  {why}")


def say_numbers(result, say):
    speed, used = result["speed"], result["used"]
    say(f"  speed asked {speed['asked']:g}, reached {speed['reached']:g}, in {speed['seconds']} s")
    if speed["answer"]:
        in_ms = {k: f"{v / MS:.3g} ms" for k, v in speed["answer"].items() if k != "count"}
        say(f"  from due to answered: half in {in_ms['p50']}, 99% in {in_ms['p99']}, 99.9% in {in_ms['p999']}, all in {in_ms['max']}")
    for name, p in used["programs"].items():
        if p["cores"] is not None:
            say(f"  {name}: {p['memory_mb']} MB of its own, its busiest thread {p['busy_half']:.0%} of a core in half of the time, over 90% for {p['full_seconds']} of {used['seconds']} s, all threads {p['cores']:.0%}, wrote {p['written_mb']} MB")
    say(f"  the run took {used['disk_mb']} MB of disk at most, the load of this computer was {used['load']}")


def once(plan, build, keep=None, say=print, same_as=None):
    """A whole run. Always ends in a verdict, and always cleans up."""
    kind = Run
    if plan.speak == "nasdaq":
        from nasdaq_run import Run as kind  # Only now, because it needs this file.
    run = kind(plan, build, keep, say)
    try:
        try:
            run.go()
        except Cannot as why:
            return {"word": NOT_KNOWN, "why": [str(why)], "scenario": run.plan.text()}
        result = run.result(same_as=same_as) | {"scenario": run.plan.text()}
        tell(result, say)
        return result
    except Cannot as why:
        return {"word": NOT_KNOWN, "why": [str(why)], "scenario": run.plan.text()}
    finally:
        run.close()


class Stopped(BaseException):
    """Ctrl-C, or somebody ended us. Goes through every finally on its way out."""


def stop_on_signals():
    def stop(*_):
        for sign in signs:  # The cleanup is not to be disturbed by a second one.
            signal.signal(sign, signal.SIG_IGN)
        raise Stopped

    signs = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT)
    for sign in signs:
        signal.signal(sign, stop)


def main():
    parser = argparse.ArgumentParser(description="Plays a scenario and gives the verdict.")
    parser.add_argument("scenario")
    parser.add_argument("--build", type=Path, default=HERE.parent / "build")
    parser.add_argument("--keep", help="a new folder for the notes, the logs and the verdict")
    parser.add_argument("--speak", choices=scenario.SPEAK, help="orders and prices in our own format or in Nasdaq's published ones, whatever the scenario says")
    parser.add_argument("--same-as", help="the fingerprint of another run of the same day")
    options = parser.parse_args()
    stop_on_signals()
    try:
        plan = scenario.read(options.scenario)
        if options.speak:
            plan = scenario.speaking(plan, options.speak)
        result = once(plan, options.build, options.keep, same_as=options.same_as)
    except (scenario.Wrong, Refused) as why:
        print(f"not started: {why}", file=sys.stderr)
        return 4
    except Stopped:
        print("stopped, and everything is cleaned up", file=sys.stderr)
        return 130
    last = HERE.parent / "build/last_day.txt"
    last.parent.mkdir(parents=True, exist_ok=True)
    last.write_text(result["scenario"])
    if options.keep:
        (Path(options.keep) / "result.json").write_text(json.dumps(result, indent=1))
    if "words" not in result:
        print("\n".join(result["why"]))
    print(result["word"])
    return CODES[result["word"]]


if __name__ == "__main__":
    sys.modules["run"] = sys.modules["__main__"]  # nasdaq_run.py is to find this one, and not load it a second time.
    sys.exit(main())
