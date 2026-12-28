"""A day in Nasdaq's published formats. run.py plays it, and what is different is here.

    python3 day/run.py --speak nasdaq day/scenarios/two-kills.txt

    trader -- OUCH 5.0 over SoupBinTCP --> nasdaq_gate -> safe     on each of the two machines
    public <- ITCH 5.0 over MoldUDP64, two lines -- nasdaq_gate

A machine is both programs. What kills or freezes it does so to both, and both come back. "kill the leader's
gateway" kills only that one: the exchange leads on, and nobody can reach it until its gateway is back.

The judge is asked twice, once with the logs of both machines, and once without them, as anybody
outside could: with what the accounts were told and what the public got. The worse word counts.

These formats have no message for "this price is old". So the pages, which show that, do not play this.
"""

import bisect
import json
import signal
import subprocess
import time
from array import array
from pathlib import Path

import notes
import run as runs
import venue
from run import KILL, MS, NAMES, SECOND, TERM, Cannot, now_ns

ORDER_OF_WORDS = (runs.KEPT, runs.NOT_KNOWN, runs.STOPPED, runs.BROKEN)


class Machines(runs.Machines):
    """The same, with nasdaq_gate beside each copy."""

    def __init__(self, build, folder, plan, guard, lines):
        super().__init__(build, folder, plan, guard, lines)
        self.more = ("--keep-mb", 64 + (200 * lines >> 20))  # What the client wrote is in the log too.
        ports = venue.free_ports(8)
        self.soup, self.asks, self.gives, self.nasdaq = ports[:2], ports[2:4], ports[4:6], ports[6:]
        self.gate = {}

    def begin(self):
        super().begin()
        for i in range(2):
            self.start_gate(i)

    def start_gate(self, i):
        command = [self.build / "nasdaq_gate", "--dir", self.dir / str(i), "--setup", self.dir / "setup", "--exchange", self.ports[i], "--beat-ms", 100, "--store", self.store]
        command += ["--port", self.soup[i], "--ask-port", self.asks[i], "--give-port", self.gives[i], "--other", self.gives[1 - i]]
        command += ["--feed-port-a", self.nasdaq[0], "--feed-port-b", self.nasdaq[1]]
        self.gate[i] = self.spawn(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=self.errors[3])

    def start(self, i, *options):
        super().start(i, *options)
        if i in self.gate:  # Not the first time, when it still has no folder.
            self.start_gate(i)

    def hit(self, i, sign):
        if i in self.gate:
            self.gate[i].send_signal(sign)
        super().hit(i, sign)

    def kill(self, i):
        code = super().kill(i)
        if i in self.gate:
            self.gate[i].wait(5)
        return code

    def wake(self, i):
        super().wake(i)
        if i in self.gate:
            self.gate[i].send_signal(signal.SIGCONT)

    def kill_gate(self, i):
        self.gate[i].kill()
        return self.gate[i].wait(5)

    def close(self):
        self.others += self.gate.values()
        super().close()


class Breaker(runs.Breaker):
    def do(self, f, asked):
        if f.to != runs.scenario.GATEWAY:
            return super().do(f, asked)
        self.tried += 1
        leader = self.machines.leader()
        if leader is None:
            self.note(f, asked, "nobody", end=now_ns(), why="nobody was leading")
            return self.end(f)
        note = self.note(f, asked, f"the gateway of {NAMES[leader]}", led=True)
        alive = self.machines.gate[leader].poll() is None
        if alive and self.machines.kill_gate(leader) == -KILL:
            note["proof"] = "ended by signal 9"
        else:
            note["why"] = "it was dead already"
        self.at(note["begin"] + f.lasts, self.gate_back, f, leader, note)

    def gate_back(self, f, i, note):
        if self.machines.gate[i].poll() is not None:
            self.machines.start_gate(i)
        self.end(f, note)


class Follower(runs.Follower):
    """Only has what is on the two lines, and what the gateways repeat."""

    def command(self, machines, seen):
        command = [machines.build / "nasdaq_follow", "--seen", seen, "--told", "yes", "--ask-port", ",".join(map(str, machines.asks))]
        return [*command, "--feed-port-a", machines.nasdaq[0], "--feed-port-b", machines.nasdaq[1]]

    def level(self):
        """Does it have every message that it knows of?"""
        self.lose("", 0)
        return self.said.get("next", 0) > self.said.get("known", 0) > 0


class Answers:
    """When each line of the tape was answered, as the player noted it. Less than 0: OUCH has no answer for it, because a
    cancel came too late, and this is when a later answer showed that. In all else like notes.Heard."""

    def __init__(self, path):
        self.path = Path(path)
        self.by_line, self.sent = array("q"), []
        self.when, self.told = [], {}

    def read(self):
        self.by_line = array("q", map(abs, notes.times(self.path)))
        self.sent = notes.times(self.path.parent / "sent")
        self.when = sorted(filter(None, self.by_line))
        # In the order of being sent, and for each the soonest answer to it or to a later one.
        pairs = sorted((s, a) for s, a in zip(self.sent, self.by_line, strict=True) if s and a)
        self.sent_at, self.soonest = [s for s, _ in pairs], [a for _, a in pairs]
        for i in reversed(range(len(pairs) - 1)):
            self.soonest[i] = min(self.soonest[i], self.soonest[i + 1])

    def answered_at(self, _names):
        return self.by_line

    def next_after(self, t):
        """When the first line was answered that went out after t. What went out before may have been on its way back."""
        i = bisect.bisect_right(self.sent_at, t)
        return self.soonest[i] if i < len(self.soonest) else None


class Run(runs.Run):
    SPEAK = "nasdaq"
    PROGRAMS = ("safe", "pair", "nasdaq_gate", "nasdaq_player", "nasdaq_follow", "nasdaq_judge")
    MACHINES, FOLLOWER, BREAKER, PLAYER, HEARD, ANSWERS = Machines, Follower, Breaker, "nasdaq_player", "answered", Answers

    def prepare(self):
        super().prepare()
        command = [self.build / self.PLAYER, "--tape", self.tape.path, "--setup", self.dir / "setup"]
        made = subprocess.run([str(x) for x in command], capture_output=True, text=True)
        if made.returncode:
            raise runs.Refused(made.stderr.strip())
        self.first_open = 0  # The first line without an answer.

    def room(self):
        """As room_for, with what a client wrote in the log, and the streams of both formats beside it."""
        waiting, _ = self.tape.crowd()
        lines, trades = self.tape.lines, self.tape.trades
        copy = 200 * lines + 3 * (32 * min(1 << 20, 2 * lines) + 64 * waiting) + 10 * (16 << 20)
        streams = 80 * (lines + trades) + 48 * (lines + 2 * trades) + 200 * waiting
        seen = 64 * (lines + 2 * trades)
        return int(2 * (copy + streams + seen) + (140 + 24 + 32) * lines + (128 << 20))

    def programs(self):
        gates = {f"gateway {i}": p.pid for i, p in self.machines.gate.items() if p.returncode is None}
        return super().programs() | gates

    def player_ports(self):
        return self.machines.soup

    def look_for_answers(self):
        """Has the first line that waited its answer now?"""
        for i, p in self.machines.gate.items():
            if p.poll() not in (None, -KILL):
                raise Cannot(f"gateway {i} ended by itself: {self.last_words(3)}")
        with open(self.dir / self.HEARD, "rb") as f:
            f.seek(8 * self.first_open)
            while data := f.read(1 << 18):
                rows = array("q", data)
                n = rows.index(0) if 0 in rows else len(rows)
                if n:
                    self.first_open, self.moved = self.first_open + n, now_ns()
                if n < len(rows):
                    return

    def watch(self):
        super().watch()
        # The last prices can still be on their way, or lost on both lines and asked for again.
        latest = now_ns() + runs.HEALED * SECOND
        time.sleep(0.3)
        while not all([f.level() for f in self.followers]) and now_ns() < latest:
            time.sleep(0.02)

    def finish(self):
        super().finish()
        for i, p in self.machines.gate.items():
            p.send_signal(TERM)
            if self.ended(p, f"gateway {i}"):
                self.trouble.append(f"gateway {i} failed at the end: {self.last_words(3)}")

    def judge_command(self, said, faults, logs):
        return [str(self.build / "nasdaq_judge") if i == 0 else x for i, x in enumerate(super().judge_command(said, faults, logs))]

    def asked(self, name, same_as):
        """Both ways. A fault, a stop or a doubt that one of them has counts."""
        inside, words = super().asked(name, same_as)
        self.logs = ()
        try:
            outside, more = super().asked(f"{name}_outside", same_as)
        finally:
            self.logs = (0, 1)
        if inside["word"] == outside["word"] == runs.KEPT and inside["fingerprint"] != outside["fingerprint"]:
            raise Cannot("the two ways to judge do not have the same trades and books, so one of them is wrong")
        worst = max((inside, outside), key=lambda j: ORDER_OF_WORDS.index(j["word"]))
        return worst | {"inside": inside, "outside": outside}, words + more

    def lost(self, heard, judged):
        """The judge looks for the order behind every answer in the logs. If one were missing, the word were BROKEN."""
        return None if judged["inside"]["word"] == runs.BROKEN else 0
