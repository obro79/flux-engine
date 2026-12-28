"""Reads a scenario: which day is played, on which exchange, and what breaks when.

    python3 day/scenario.py day/scenarios/two-kills.txt       prints it with "random" written out

    tape     made-up, seed 7                # a made-up day of 90 s. Another length: made-up, seed 7, 180 s
                                            # Many stocks, from 9:30 to 16:00: made-up, seed 7, 300 stocks
                                            # Or one from a file: file /path/of/a.tape
    setup    two copies, memory             # or disk. Then, if wanted: silence 100 ms
    speed    1                              # market time runs this many times as fast
    speak    flux                           # our own format. Or nasdaq: OUCH 5.0 and ITCH 5.0, through nasdaq_gate
    allow    trading stops for 1 s

    09:30:15      kill the leader, back after 3 s
    09:30:30      lose 20% of prices on line A, for 5 s
    09:30:45      freeze the follower, for 300 ms
    50 ms later   kill the leader, back after 3 s
    random        3 faults, seed 42, between 09:30:55 and 09:31:10, only kill freeze

WHEN a fault comes is market time. HOW LONG it lasts, and "later", is real time, because
a takeover does not get faster when the day does.

"later" counts from the start of the line above it, and belongs to that line. Every other
fault waits until both copies hold the same log.

In a day that speaks nasdaq there is one more to kill: "kill the leader's gateway, back after 500 ms".
By chance only if it is asked for: "random 5 faults, seed 42, between 10:00 and 15:00, only kill double gateway".

"random" becomes ordinary lines before anything runs, and those lines are what is played
and kept. The same seed always gives the same lines. Any word that is not known here
stops the start: a misspelled fault that is quietly left out would be a test of nothing.
"""

import argparse
import random
import re
import sys
from dataclasses import dataclass, field, replace
from pathlib import Path

LEADER, FOLLOWER, WITNESS = "the leader", "the follower", "the witness"
WHOM = (LEADER, FOLLOWER, WITNESS, "the leader and the witness")
GATEWAY = "the leader's gateway"
SPEAK = ("flux", "nasdaq")
LINES = {"line A": "A", "line B": "B", "both lines": "AB"}
KINDS = ("kill", "freeze", "lose", "double")  # What random takes by itself. "gateway" has to be asked for: "only kill gateway".
TICK = 1_000_000  # Everything here is written in whole milliseconds, and kept in nanoseconds.
MOST = 1000  # Lines. More is a mistake.


class Wrong(Exception):
    """The scenario cannot be played. Says which line and why."""


@dataclass(frozen=True)
class Fault:
    what: str  # kill, freeze or lose
    to: str  # Whom, or which line of prices.
    at: int = 0  # Market time, in nanoseconds since midnight. For "later" it is not used.
    after: int | None = None  # Real time after the start of the line above.
    lasts: int | None = None  # Real time. None: a killed part stays dead until the end.
    percent: int = 0
    planned: bool = field(default=True, compare=False)  # Not so if somebody pressed a button.

    def words(self):
        if self.what == "kill":
            return f"kill {self.to}" + (f", back after {length(self.lasts)}" if self.lasts is not None else "")
        if self.what == "freeze":
            return f"freeze {self.to}, for {length(self.lasts)}"
        return f"lose {self.percent}% of prices on {self.to}, for {length(self.lasts)}"

    def text(self):
        when = clock(self.at) if self.after is None else f"{length(self.after)} later"
        return f"{when:<13} {self.words()}"


@dataclass(frozen=True)
class Scenario:
    seed: int | None = 7  # Of the made-up day, or None if a file is played.
    seconds: int = 90
    stocks: int = 1  # More than one: the other kind of made-up day, a whole one with everything that Nasdaq's file has.
    tape: str = ""
    store: str = "memory"
    silence: int | None = None  # How long a copy hears nothing before it wants to lead. None: as the exchange has it.
    speed: float = 1
    speak: str = "flux"
    allow: int = 1_000_000_000
    faults: tuple = ()

    def text(self):
        silence = f", silence {length(self.silence)}" if self.silence else ""
        day = f"made-up, seed {self.seed}" + (f", {self.stocks} stocks" if self.stocks > 1 else f", {self.seconds} s" if self.seconds != 90 else "")
        head = [
            f"tape     {day if self.seed is not None else f'file {self.tape}'}",
            f"setup    two copies, {self.store}{silence}",
            f"speed    {self.speed:g}",
            *([f"speak    {self.speak}"] if self.speak != "flux" else []),
            f"allow    trading stops for {length(self.allow)}",
        ]
        return "\n".join([*head, "", *(f.text() for f in self.faults)]).rstrip() + "\n"

    def starts(self):
        """Every fault with the market time it belongs to. For "later" that of the line it hangs on."""
        at = 0
        for f in self.faults:
            at = f.at if f.after is None else at
            yield at, f

    def check_against(self, first, last):
        """A fault outside the day would never come, and nobody would notice."""
        for at, f in self.starts():
            if not first <= at < last:
                raise Wrong(f'"{f.text()}" is outside the day, {clock(first)} to {clock(last)}')

    def with_fault(self, *group):
        """With one more line, or a line and what hangs on it, at its place in time."""
        return replace(self, faults=in_order([*groups(self.faults), list(group)]))


def clock(t):
    """Nanoseconds since midnight as 09:30:15, or 09:30:15.250."""
    ms = t // TICK
    s = ms // 1000
    return f"{s // 3600:02}:{s // 60 % 60:02}:{s % 60:02}" + (f".{ms % 1000:03}" if ms % 1000 else "")


def length(ns):
    ms = ns // TICK
    return f"{ms // 1000} s" if ms and ms % 1000 == 0 else f"{ms} ms"


def when(text):
    m = re.fullmatch(r"(\d\d):(\d\d)(?::(\d\d)(?:\.(\d{1,3}))?)?", text)
    if not m or int(m[1]) > 23 or int(m[2]) > 59 or int(m[3] or 0) > 59:
        raise Wrong(f'"{text}" is not a time like 09:30:15')
    return ((int(m[1]) * 60 + int(m[2])) * 60 + int(m[3] or 0)) * 10**9 + int((m[4] or "").ljust(3, "0")) * TICK


def how_long(text):
    m = re.fullmatch(r"(\d{1,6}) (ms|s)", text)
    if not m or not int(m[1]):
        raise Wrong(f'"{text}" is not a time like 300 ms or 3 s')
    return int(m[1]) * (10**9 if m[2] == "s" else TICK)


def fault(text):
    """What a line says after its time."""
    if m := re.fullmatch(r"kill (.+?)(?:, back after (.+))?", text):
        found = Fault("kill", m[1], lasts=how_long(m[2]) if m[2] else None)
    elif m := re.fullmatch(r"freeze (.+?), for (.+)", text):
        found = Fault("freeze", m[1], lasts=how_long(m[2]))
    elif m := re.fullmatch(r"lose (\d{1,3})% of prices on (.+?), for (.+)", text):
        found = Fault("lose", m[2], percent=int(m[1]), lasts=how_long(m[3]))
        if m[2] not in LINES:
            raise Wrong(f'prices come on line A, line B or both lines, not on "{m[2]}"')
        if not 0 < found.percent <= 100:
            raise Wrong(f"{m[1]}% of the prices cannot be lost")
        return found
    else:
        raise Wrong(f'"{text}" is not a fault I know')
    if found.to == GATEWAY and found.what == "kill" and found.lasts:
        return found  # It has to come back, or nobody could trade until the end.
    if found.to not in WHOM:
        raise Wrong(f'I can {found.what} {", ".join(WHOM[:3])} or {WHOM[3]}, not "{found.to}"')
    return found


def groups(faults):
    """Each line together with the ones that hang on it."""
    all_of_them = []
    for f in faults:
        if f.after is None:
            all_of_them.append([])
        all_of_them[-1].append(f)
    return all_of_them


def in_order(together):
    return tuple(f for group in sorted(together, key=lambda g: g[0].at) for f in group)


def written_out(text):
    """"random" as a list of groups. Only random() is used: Python promises that one never changes for a seed."""
    m = re.fullmatch(r"(\d{1,3}) faults?, seed (\d+), between (\S+) and (\S+?)(?:, only ([a-z ]+))?", text)
    if not m:
        raise Wrong(f'"random {text}" is not like "random 3 faults, seed 42, between 09:30:55 and 09:31:10"')
    count, seed, first, last = int(m[1]), int(m[2]), when(m[3]), when(m[4])
    kinds = tuple(m[5].split()) if m[5] else KINDS
    for kind in kinds:
        if kind not in (*KINDS, "gateway"):
            raise Wrong(f'random knows {", ".join(KINDS)} and gateway, not "{kind}"')
    if first >= last or not count:
        raise Wrong("random needs at least one fault, and a time that ends after it begins")
    rnd = random.Random(seed)

    def pick(of):
        return of[int(rnd.random() * len(of))]

    # Each fault has a stretch of its own, and comes in the first half of it. So they do not pile up.
    step, out = (last - first) / count, []
    for i in range(count):
        at = int(first + (i + rnd.random() / 2) * step) // TICK * TICK
        kind = pick(kinds)
        if kind == "kill":
            out.append([Fault("kill", pick(WHOM[:3]), at, lasts=(1000 + int(rnd.random() * 2000)) * TICK)])
        elif kind == "freeze":
            out.append([Fault("freeze", pick(WHOM[:3]), at, lasts=(50 + int(rnd.random() * 950)) * TICK)])
        elif kind == "gateway":
            out.append([Fault("kill", GATEWAY, at, lasts=(100 + int(rnd.random() * 900)) * TICK)])
        elif kind == "lose":
            lost = 5 + int(rnd.random() * 45)
            out.append([Fault("lose", pick(tuple(LINES)), at, percent=lost, lasts=(1 + int(rnd.random() * 3)) * 10**9)])
        else:
            out.append(double(at, wait=(20 + int(rnd.random() * 80)) * TICK))
    return out


def double(at, wait=50 * TICK, frozen=300 * TICK, back=3 * 10**9):
    """The follower stands still when the leader dies, so what the leader had not handed over is lost."""
    return [Fault("freeze", FOLLOWER, at, lasts=frozen), Fault("kill", LEADER, after=wait, lasts=back)]


def head(scenario, word, rest):
    if word == "tape":
        if m := re.fullmatch(r"made-up, seed (\d{1,9})(?:, (\d{1,4}) s)?", rest):
            if not 12 <= int(m[2] or 90) <= 3600:
                raise Wrong("a made-up day has 12 to 3600 seconds")
            return replace(scenario, seed=int(m[1]), seconds=int(m[2] or 90), tape="")
        if m := re.fullmatch(r"made-up, seed (\d{1,9}), (\d{1,4}) stocks", rest):
            if not 4 <= int(m[2]) <= 5000:
                raise Wrong("a made-up day of many stocks has 4 to 5000")
            return replace(scenario, seed=int(m[1]), stocks=int(m[2]), tape="")
        if m := re.fullmatch(r"file (\S.*)", rest):
            return replace(scenario, seed=None, tape=m[1])
        raise Wrong(f'the tape is "made-up, seed 7" or "file" and its path, not "{rest}"')
    if word == "setup":
        m = re.fullmatch(r"two copies, (memory|disk)(?:, silence (.+))?", rest)
        if not m:
            raise Wrong(f'the setup is "two copies, memory" or "two copies, disk", not "{rest}"')
        return replace(scenario, store=m[1], silence=how_long(m[2]) if m[2] else None)
    if word == "speed":
        if not re.fullmatch(r"\d{1,4}(\.\d{1,3})?", rest) or not 0.1 <= float(rest) <= 1000:
            raise Wrong(f'the speed is a number from 0.1 to 1000, not "{rest}"')
        return replace(scenario, speed=float(rest))
    if word == "speak":
        if rest not in SPEAK:
            raise Wrong(f'a day speaks {" or ".join(SPEAK)}, not "{rest}"')
        return replace(scenario, speak=rest)
    m = re.fullmatch(r"trading stops for (.+)", rest)
    if not m:
        raise Wrong(f'what I can allow is "trading stops for 1 s", not "{rest}"')
    return replace(scenario, allow=how_long(m[1]))


def parse(text):
    found, together, said, last = Scenario(), [], set(), None
    lines = text.splitlines()
    if len(lines) > MOST:
        raise Wrong(f"a scenario has at most {MOST} lines")
    for number, line in enumerate(lines, 1):
        line = " ".join(line.split("#")[0].split())
        if not line:
            continue
        word, _, rest = line.partition(" ")
        try:
            if word in ("tape", "setup", "speed", "speak", "allow"):
                if word in said:
                    raise Wrong(f"{word} is there twice")
                said.add(word)
                found = head(found, word, rest)
            elif word == "random":
                together += written_out(rest)
                last = None
            elif m := re.fullmatch(r"(\d+ m?s) later (.+)", line):
                if last is None:
                    raise Wrong('"later" needs a line above it that says when')
                last.append(replace(fault(m[2]), after=how_long(m[1])))
            elif re.match(r"\d", word):
                last = [replace(fault(rest), at=when(word))]
                together.append(last)
            else:
                raise Wrong(f'I do not know the word "{word}"')
        except Wrong as why:
            raise Wrong(f"line {number}: {why}") from None
    if missing := {"tape", "setup"} - said:
        raise Wrong(f"it does not say which {' and which '.join(sorted(missing))}")
    return speaking(replace(found, faults=in_order(together)), found.speak)


def speaking(plan, speak):
    if speak != "nasdaq" and any(f.to == GATEWAY for f in plan.faults):
        raise Wrong(f"only a day that speaks nasdaq has a gateway to kill: {GATEWAY}")
    return replace(plan, speak=speak)


def read(path):
    try:
        return parse(Path(path).read_text())
    except (OSError, UnicodeDecodeError) as e:
        raise Wrong(f"{path}: {e}") from None


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Prints a scenario as it will be played.")
    parser.add_argument("file")
    try:
        print(read(parser.parse_args().file).text(), end="")
    except Wrong as why:
        sys.exit(f"scenario: {why}")
