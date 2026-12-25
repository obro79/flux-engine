"""Presses both buttons of the live page and checks what it claims against the logs.

    python3 tests/live.py                 every test, about a minute and a half
    python3 tests/live.py loss            the ones you name
    python3 tests/live.py --build X       against another build

While a test runs, a thread writes down which programs are really alive. At its end
honest() compares that with every state the page was sent. It then has page.js show
each of them, without a browser (live/page_words.mjs), and checks what a visitor reads.
"""

import argparse
import contextlib
import http.client
import json
import os
import re
import resource
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from datetime import datetime
from pathlib import Path
from types import SimpleNamespace
from zoneinfo import ZoneInfo

ENGINE = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ENGINE / "live"), str(ENGINE / "tests")]
import show  # noqa: E402  First, because it says where the next ones are.
import safe_rig  # noqa: E402
import venue  # noqa: E402
from programs import HEAD, now_ns  # noqa: E402

KILL, STOP, CONT = signal.SIGKILL, signal.SIGSTOP, signal.SIGCONT
PARTS = {
    "Recorder A": "A", "Recorder B": "B", "Engine": "engine",
    "Machine 1": "machine1", "Machine 2": "machine2", "Witness": "witness",
}  # fmt: skip
SEED = 0x58554C46  # The checksums of entries start here. See src/log.hpp.
SURE = "Recorder B had all", "was back at", "log matched all"  # What only a check may say.


def ago(text):
    """How many seconds ago the time in this text was."""
    now = datetime.now(ZoneInfo("America/Los_Angeles"))
    said = datetime.strptime(re.search(r"at (\d+:\d\d:\d\d\s[ap]m)\sPacific", text)[1], "%I:%M:%S\N{NO-BREAK SPACE}%p")
    return (now.hour * 3600 + now.minute * 60 + now.second - said.hour * 3600 - said.minute * 60 - said.second) % 86400


def read_page(*steps):
    """What the page shows after each step: a state, "gone", or a number of milliseconds to wait."""
    lines = "\n".join(map(json.dumps, steps))
    program = ["node", ENGINE / "live/page_words.mjs"]
    out = subprocess.run(program, input=lines, capture_output=True, text=True, check=True).stdout
    for word in ("undefined", "NaN", "Infinity", "null", "object"):
        assert word not in out, f"the page says {word}"
    return [json.loads(line) for line in out.splitlines()]


class Visitor:
    """Watches the page as a browser does, with the server in this process."""

    def __init__(self, build, **options):
        show.HOLD = options.get("hold", 6)  # Seconds that a killed part stays dead.
        self.web = show.serve(0, build, options.get("recording"), 300)
        self.port, self.show, self.run = self.web.server_port, self.web.stage, self.web.stage.run
        self.state, self.states, self.dead, self.left = {"phase": "starting"}, [], {}, False
        for job in (self.follow, self.note_the_dead):
            threading.Thread(target=job, daemon=True).start()
        try:
            self.until("the page to be live", lambda s: s["phase"] == "running")
        except BaseException:
            self.close()
            raise

    def follow(self):
        c = http.client.HTTPConnection("127.0.0.1", self.port)
        c.request("GET", "/live")
        with contextlib.suppress(OSError, http.client.HTTPException):
            for line in c.getresponse():
                if line.startswith(b"data: "):
                    self.state = json.loads(line[6:])
                    self.states.append((time.monotonic(), self.state))

    def note_the_dead(self):
        while not self.left:
            for name in PARTS.values():
                self.dead.setdefault(name, []).append((time.monotonic(), not self.run.alive(name)))
            time.sleep(0.02)

    def was_dead(self, name, began, ended):
        """All the time from well before a look until after it. On a slow computer we look seldom too, so
        this wants to know it from the last time before that and from the first time after it."""
        seen = self.dead[name][:]
        first = max((i for i, (at, _) in enumerate(seen) if at < began - 0.7), default=None)
        last = next((i for i, (at, _) in enumerate(seen) if at > ended), None)
        return first is not None and last is not None and all(dead for _, dead in seen[first : last + 1])

    def until(self, what, test, seconds=60):
        end = time.monotonic() + seconds
        while not test(self.state):
            assert time.monotonic() < end, f"timed out waiting for {what}: {self.state}"
            assert self.state["phase"] != "ended", f"it ended while waiting for {what}: {self.state}"
            time.sleep(0.02)
        return self.state

    def press(self, what, to):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        c.request("POST", "/break", json.dumps({"what": what, "to": to}), {"Content-Type": "application/json"})
        r = c.getresponse()
        return r.status, r.read()

    def part(self, name):
        """What the page says about one program."""
        return next(p["state"] for side in self.state["parts"].values() for p in side if PARTS[p["name"]] == name)

    def well(self):
        """Until every part works."""
        self.until("everything to work", lambda _: all(self.part(n) in show.WELL for n in PARTS.values()), 20)

    def refused(self, side):
        code, body = self.press("kill", side)
        assert code == 409, f"killing the {side} was allowed: {self.state['parts'][side]}"
        return json.loads(body)["error"]

    def kill(self, side):
        code, body = self.press("kill", side)
        assert code == 200, body
        self.until("the press to show", lambda s: s["moments"][side]["busy"])

    def over(self, side):
        return self.until(f"the end of killing the {side}", lambda s: not s["moments"][side]["busy"], 150)["moments"][
            side
        ]

    def honest(self, wrong=0):
        """No state calls a part working that was dead, or says that all is there before it was compared."""
        running = [s for _, s in self.states if s["phase"] == "running"]
        for s, page in zip(running, read_page(*running), strict=True):
            dead = {p["name"] for side in s["parts"].values() for p in side if self.was_dead(PARTS[p["name"]], *s["looked"])}
            for side, parts in s["parts"].items():
                m = s["moments"][side]
                assert all(p["state"] == "Stopped" and p.get("share") is None for p in parts if p["name"] in dead), parts
                sure = any(words in m["text"] for words in SURE)
                assert sure == (m["tone"] == "good"), m
                assert not sure or (m["first_ms"] > 0 and "Pacific" in m["text"]), m
                assert not (dead & {p["name"] for p in parts} and "was back" in m["text"]), f"{dead} dead, and {m}"
                assert page[side]["moment"][::2] == [m["tone"], m["text"]], (page[side], m)
                assert [p[1:3] for p in page[side]["parts"]] == [[p["name"], p["state"]] for p in parts], page[side]
            assert "Engine" not in dead or s["market"] is None, "prices of a dead engine"
            assert (page["cost"] == "–") == (not s["market"] or s["market"]["cost"] is None), (page["cost"], s["market"])
            assert (page["book"][0][0] == "–") == (s["venue"] is None), (page["book"], s["venue"])
            speeds = [(p["state"], p["per_second"]) for p in s["parts"]["recorder"][:2]]
            assert all(state == "Working" or speed is None for state, speed in speeds), speeds
            silent = all(speed is None for _, speed in speeds)  # Or one that works was looked at only once so far.
            assert (page["messages"] == "–") == silent, (page["messages"], s["parts"])
            assert not s["market"] or s["market"]["wrong"] <= wrong, s["market"]

    def close(self):
        self.left = True
        run = self.run
        self.show.close()
        self.web.shutdown()
        self.web.server_close()
        assert all(p.poll() is not None for p in run.up.values()), "a program was left running"
        assert not run.dir.exists(), "the logs were left behind"


def truth(run, name):
    """What the log of one machine says, replayed from nothing: (reply of the audit, the replay)."""
    folder = Path(tempfile.mkdtemp(dir=run.dir))
    (folder / "log").symlink_to(run.released[name].folder)
    rig = SimpleNamespace(build=run.build, dir=folder)
    return venue.replay(rig), rig


def buttons(build):
    """Both kills, one during the other. Then all is held still, and the page's numbers must be those of the logs."""
    v = Visitor(build)
    try:
        run, leader = v.run, v.run.leader()
        told = lambda: sum(f.stat().st_size for f in run.dir.glob("told-*")) // venue.REPORT.size  # noqa: E731

        def number(text, pattern, before, count, least=0.5):
            """The number in the sentence is about what was there when it was checked, a moment ago."""
            said, now = int(re.search(pattern, text)[1].replace(",", "")), count()
            assert now - before >= said >= (now - before) * least, f"{text} But it was {now - before}."

        with v.show.trimming:  # Old files are being deleted, so the kill has to wait, and nothing may say that it did not.
            sent = run.sent()
            v.kill("recorder")
            assert run.alive("A") and v.state["moments"]["recorder"]["tone"] == "calm", v.state["moments"]
        v.refused("recorder")
        assert v.press("coin", "ETH")[0] == 409, "the coin changed while recorder A was dead"
        s = v.until("the first check", lambda s: s["moments"]["recorder"]["tone"] == "good")
        number(s["moments"]["recorder"]["text"], r"had all\s([\d,]+) messages", sent, run.sent, 0.1)  # The check took a while, too.
        v.kill("leader")
        a = v.over("recorder")
        assert "Recorder A was back" in a["text"] and ago(a["text"]) < 20, a
        number(a["text"], r"None of ([\d,]+) messages", sent, run.sent)
        b = v.over("leader")
        assert "was back" in b["text"] and "Both logs agreed" in b["text"] and ago(b["text"]) < 20, b
        number(b["text"], r"all ([\d,]+) reports", 0, told)
        assert run.leader() not in (leader, None), "the same machine leads"
        v.well()
        time.sleep(1.2)
        now = [v.state["moments"][side]["text"] for side in ("recorder", "leader")]
        assert now == [a["text"], b["text"]], f"nothing was checked again, and yet the words changed: {now}"

        # What the checks said goes when it is not the whole story any more, and does not come back by itself.
        run.say("drop B 5")
        m = v.until("the loss to show", lambda s: s["moments"]["recorder"]["tone"] != "good", 5)["moments"]["recorder"]
        assert "missed messages after the check" in m["text"], m
        for side, name in (("recorder", "B"), ("leader", "witness")):
            run.signal(name, STOP)
            v.until(f"the frozen {name} to show", lambda _, name=name: v.part(name) not in show.WELL, 5)
            s = v.until("the line to go", lambda s, side=side: s["moments"][side]["tone"] == "bad", 5)
            assert s["moments"][side]["first_ms"] is None, s["moments"]
            assert side == "recorder" or "vote" in v.refused(side)
            run.signal(name, CONT)
        v.well()
        v.until("no more alarm", lambda s: {m["tone"] for m in s["moments"].values()} == {"calm"}, 5)

        # The coin.
        assert v.press("coin", "ETH")[0] == 200
        s = v.until("ETH", lambda s: s["coin"] == "ETH" and s["market"])
        assert s["market"]["order"] == 10 and 13_000 < s["market"]["cost"] < 17_000, s["market"]
        end = time.monotonic() + 1
        while time.monotonic() < end:  # Asking the engine must not disturb what the page looks at.
            run.view()

        # The exchange stops, so the engine's last answer must be the end of both logs.
        while True:
            run.signal("exchange", STOP)
            stopped = time.monotonic()
            time.sleep(0.1)
            logs = run.read()
            if logs["A"].number == logs["B"].number:
                break
            run.signal("exchange", CONT)  # It had sent its last message to only one of them.
            time.sleep(0.05)
        for name in "AB":  # Or they would notice the silence, and take back every book.
            run.signal(name, STOP)
        time.sleep(0.2)
        eth = run.view()["quotes"][1]
        v.until("the prices to go", lambda s: s["market"] is None, 5)
        old = time.monotonic() - stopped
        assert old < 1.8, f"the prices stayed for {old:.1f} s after the last message"
        shown = next(s["market"] for _, s in reversed(v.states) if s["market"])
        silent = lambda _: v.part("A") == v.part("B") == "Saving nothing"  # noqa: E731
        v.until("the recorders to look silent", silent, 5)
        found = run.tool("verify", 60)
        assert found["missing"] == 0 and found["answers_wrong"] == 0 and found["answers_checked"] > 0, found
        books = {b["stream"]: b for b in found["books"]}
        for i, at in enumerate(shown["venues"]):
            best = books[i * 12 + 1]["bids"][0][0] / 1e8, books[i * 12 + 1]["asks"][0][0] / 1e8
            assert (at["bid"], at["ask"]) == best, f"the page showed {at}, the logs say {best}"
        assert abs(eth["buy_cost"] - shown["cost"]) < 1e-6, (eth, shown)

        # The traders stop, so the other side is still too.
        run.signal("traders", STOP)
        time.sleep(2)
        s = v.state
        for part in s["parts"]["leader"][:2]:
            said, rig = truth(run, PARTS[part["name"]])
            assert part["entries"] == said["commands"], (part, said)
            told = sum(f.stat().st_size for f in run.dir.glob("told-*")) // venue.REPORT.size
            assert 0 <= sum(map(len, rig.reports.values())) - told < 100, "the traders miss more than the last fills"
            for i, side in enumerate(("bids", "asks")):
                levels = sorted(([p, q] for stock, side, p, q in rig.book if (stock, side) == (1, i)), reverse=not i)[:5]
                assert s["venue"][side] == levels, (side, s["venue"][side], levels)
            trades = [(c[1], *c[4:6]) for c in venue.CHANGE.iter_unpack(rig.changes) if c[0]][::-1][:10]
            assert [(t["side"], t["price"], t["quantity"]) for t in s["venue"]["trades"]] == trades
        assert s["venue"]["took_us"]["half"] is None, "how fast traders are answered, when there are none"
        v.honest()
        ms = {"recorder_ms": round(a["first_ms"], 1), "leader_ms": round(b["first_ms"])}
        return {**ms, "old_s": round(old, 1), "answers": found["answers_checked"]}
    finally:
        v.close()


def outside(build):
    """Parts die or freeze and nobody pressed a button. The page says so, and the buttons refuse."""
    v = Visitor(build)
    try:
        run = v.run
        shows = lambda name, state: v.until(f"{name}: {state}", lambda _: v.part(name) == state, 5)  # noqa: E731

        # Some changes of the book are lost on both lines, and nobody repairs that. The exchange still says that it lives.
        f, ask, take = run.prices.follower, run.prices.follower.asked_of, run.prices.follower.take
        f.asked_of = lambda *_: None
        f.take = lambda m, live: venue.PACKET.unpack_from(m)[8] == safe_rig.HEARTBEAT and take(m, live)
        time.sleep(0.3)
        f.take = take
        v.until("the book with a hole to go", lambda s: s["venue"] is None, 3)
        assert v.part(run.leader()) == "Leading", v.state["parts"]
        f.asked_of = ask
        v.until("the repaired book", lambda s: s["venue"], 5)

        run.signal("B", STOP)
        shows("B", "Saving nothing")
        run.signal("B", CONT)
        shows("B", "Working")
        run.signal("B", KILL)
        shows("B", "Stopped")
        v.refused("recorder")
        hear, run.heard_from_look = run.heard_from_look, lambda line: hear(line | {"ready": False})
        assert shows("engine", "Not answering")["market"] is None  # It lives, but it has not caught up.
        run.heard_from_look = hear
        shows("engine", "Working")
        run.signal("engine", STOP)
        assert shows("engine", "Not answering")["market"] is None
        run.signal("engine", KILL)
        shows("engine", "Stopped")
        other = show.OTHER[run.leader()]
        run.signal("traders", STOP)  # Then no log grows, and only the leader knows that it is alone.
        time.sleep(0.3)
        run.signal(other, STOP)
        shows(other, "Catching up")
        v.refused("leader")
        run.signal(other, KILL)
        shows(other, "Stopped")
        v.refused("leader")
        run.signal(run.leader(), STOP)
        v.until("the book to go", lambda s: s["venue"] is None, 5)
        assert "Leading" not in {p["state"] for p in v.state["parts"]["leader"]}, v.state["parts"]
        time.sleep(1)
        v.honest()
        return {}
    finally:
        v.close()


def stuck(build):
    """A job after a kill fails. What it killed has to come back, and the page must not forget that it failed."""
    v = Visitor(build, hold=1)
    try:
        run, usual, show.PATIENCE = v.run, show.PATIENCE, 2
        for frozen, side in (("engine", "recorder"), ("witness", "leader")):  # The buttons still trust these two.
            run.signal(frozen, STOP)
            v.kill(side)
        for side in ("recorder", "leader"):
            m = v.over(side)
            assert m["tone"] == "bad" and "Something went wrong" in m["text"] and "started again" in m["text"], m
        for frozen in ("engine", "witness"):
            run.signal(frozen, CONT)
        v.well()
        s = v.until("both sides to go on", lambda s: s["market"] and s["venue"])
        assert all("Something went wrong" in m["text"] for m in s["moments"].values()), s["moments"]

        # Now both kills work, and here is a clock of our own to compare with. What must answer
        # next stands still for a while, so that a wrong time can not hide in a small one.
        show.PATIENCE, ms = usual, {}
        for side in ("recorder", "leader"):
            frozen = "engine" if side == "recorder" else show.OTHER[run.leader()]
            old = "A" if side == "recorder" else run.leader()
            if side == "recorder":
                run.signal(frozen, STOP)
            began = time.monotonic()
            assert v.press("kill", side)[0] == 200
            pressed = time.monotonic()
            while run.alive(old):
                time.sleep(0.001)
            run.signal(frozen, STOP)
            time.sleep(0.7)
            low = (time.monotonic() - pressed) * 1000
            run.signal(frozen, CONT)
            first = lambda s, side=side: s["moments"][side]["first_ms"]  # noqa: E731
            said = first(v.until("the first new answer", first))
            high = (time.monotonic() - began) * 1000
            assert low <= said <= high, f"{side}: the page says {said} ms, a clock says {low} to {high}"
            ms[side] = round(said)
        assert v.over("recorder")["tone"] == v.over("leader")["tone"] == "good", v.state["moments"]

        # Without the witness nobody could take over. So the page says it, and refuses.
        run.signal("witness", KILL)
        v.until("the dead witness to show", lambda _: v.part("witness") == "Stopped", 5)
        assert "vote" in v.refused("leader") and v.state["moments"]["leader"]["tone"] == "bad", v.state["moments"]
        time.sleep(1)
        assert v.state["venue"], "the exchange stopped"
        v.honest()
        return ms
    finally:
        show.PATIENCE = usual
        v.close()


def change_command(run, name):
    """Changes one entry in the log of one machine, checksums too: the quantity in a cancel, which no report shows."""
    path = min((run.dir / str(show.parts.MACHINES.index(name))).glob("R-*.log"))
    with open(path, "r+b") as f:
        data, at = f.read(200_000), 0
        while True:
            length, *_ = head = HEAD.unpack_from(data, at)
            body = data[at + HEAD.size : at + HEAD.size + length]
            if length == venue.COMMAND.size and (c := venue.COMMAND.unpack(body))[7] == venue.CANCEL:
                break
            at += HEAD.size + (length + 7 & ~7)
        body = venue.COMMAND.pack(*c[:5], c[5] + 1, *c[6:])
        new = HEAD.pack(length, zlib.crc32(body, SEED), *head[2:-1], 0)[:-4]
        f.seek(at)
        f.write(new + zlib.crc32(new).to_bytes(4, "little") + body)


def loss(build):
    """Something really is lost or changed. The page has to say what, on either side."""
    v = Visitor(build)
    try:
        run = v.run

        def change_told():  # As if a trader had been told something else once.
            with open(run.dir / "told-2", "r+b") as f:
                f.seek(5 * venue.REPORT.size + 40)
                byte = f.read(1)[0]
                f.seek(-1, os.SEEK_CUR)
                f.write(bytes([byte ^ 1]))

        good = lambda side: v.until("the first check", lambda s: s["moments"][side]["tone"] == "good")  # noqa: E731
        v.until("some reports", lambda _: (run.dir / "told-2").stat().st_size > 10 * venue.REPORT.size)
        v.kill("recorder")
        good("recorder")
        run.say("drop B 50")  # Recorder A is dead, so nobody has these.
        v.kill("leader")
        good("leader")
        change_told()
        a, b = v.over("recorder"), v.over("leader")
        assert (a["tone"], a["text"].split()[0]) == ("bad", "50"), a
        assert (b["tone"], b["text"].split()[0]) == ("bad", "1"), b

        change_told()  # Back to what it was.
        v.well()
        new = show.OTHER[run.leader()]
        v.kill("leader")
        good("leader")
        change_command(run, new)
        c = v.over("leader")
        assert c["tone"] == "bad" and "different logs" in c["text"], c
        v.honest()
        return {"said": [m["text"] for m in (a, b, c)]}
    finally:
        v.close()


def slow(build):
    """The engine stands still for 0.4 s, again and again. The slowest answers have to be in the 99% of the page.
    look.cpp also reports the answers that it does not measure, with both times. They say how slow it really was."""
    v = Visitor(build)
    try:
        run, everything, seen = v.run, [], now_ns()
        run.delays = []
        for _ in range(10):
            for sign in (STOP, CONT):
                run.signal("engine", sign)
                time.sleep(0.4)
            new = [a for a in run.answers if a[1] > seen]
            seen = max(a[1] for a in new)
            everything += [(a[1] - a[0]) / 1000 for a in new]
        everything, measured = sorted(everything), sorted(run.delays)
        ms = [round(all_[len(all_) * 99 // 100] / 1000) for all_ in (everything, measured)]
        late = [round(100 * sum(d > 100_000 for d in all_) / len(all_)) for all_ in (everything, measured)]
        assert ms[1] > ms[0] * 0.7 and late[1] > late[0] / 2 > 5, f"all against measured: 99% {ms} ms, slow {late}%"
        shown = v.until("the figures", lambda s: s["market"])["market"]["delay_us"]["most"]
        assert shown > ms[0] * 700, f"the page says {shown} us, it was {ms[0]} ms"

        # One answer on the board is not what the logs say.
        time.sleep(0.5)
        run.signal("engine", STOP)
        time.sleep(0.1)  # For it to really stand still.
        with open(run.dir / "board", "r+b") as f:  # The first slot: its version, and then Quote in src/engine.hpp.
            f.seek(8 + 40)
            cost = int.from_bytes(f.read(8), "little")
            f.seek(-8, os.SEEK_CUR)
            f.write((cost + 1).to_bytes(8, "little"))
        v.until("no price at all", lambda s: s["market"] is None, 5)
        s = next(s for _, s in reversed(v.states) if s["market"])  # The last one, from before that answer was too old.
        assert s["market"]["wrong"] == 1 and s["market"]["cost"] is None, f"the logs do not support this: {s['market']}"
        run.signal("engine", CONT)
        s = v.until("the next answers", lambda s: s["market"] and s["market"]["cost"], 5)
        assert s["market"]["wrong"] == 1 and read_page(s)[0]["alarm"], s["market"]
        v.honest(wrong=1)
        return {"99%_ms": ms, "over_100ms_%": late}
    finally:
        v.close()


def unproven(build):
    """While no check covers the kill, the page does not say that nothing is missing, however long that takes."""
    v = Visitor(build, hold=1)
    try:
        run, before, go = v.run, now_ns(), threading.Event()
        real_time, real_check = run.spoken_since, run.check_told
        run.spoken_since = lambda: before  # The checker works, but vouches only for what came before the kill.
        run.check_told = lambda machines: go.wait(30) and real_check(machines)  # This one hangs.
        v.kill("recorder")
        v.kill("leader")
        v.until("both new answers", lambda s: all(m["first_ms"] for m in s["moments"].values()))
        end = time.monotonic() + 3
        while time.monotonic() < end:
            assert {m["tone"] for m in v.state["moments"].values()} == {"mend"}, v.state["moments"]
            time.sleep(0.05)
        run.spoken_since = real_time
        go.set()
        assert v.over("recorder")["tone"] == v.over("leader")["tone"] == "good", v.state["moments"]
        v.honest()
        return {}
    finally:
        v.close()


def page(build):
    """What page.js shows gets no older than a second, also when the server says nothing more."""
    part = lambda name, state: {"name": name, "state": state, "per_second": 5000, "share": 50, "entries": 9}  # noqa: E731
    calm = {"tone": "calm", "text": "Fine.", "first_ms": 12, "busy": False}
    state = {
        "phase": "running", "coin": "BTC", "coins": ["BTC"], "recorded": False, "moments": {"recorder": calm, "leader": calm},
        "parts": {"recorder": [part("Recorder A", "Working")], "leader": [part("Machine 1", "Leading")]},
        "market": {"venues": [{"name": "Kraken", "from": "A", "bid": 1, "ask": 2}], "order": 1, "cost": 1234.5,
                   "delay_us": {"half": 50, "most": 90}, "checked": 1, "wrong": 0, "age_ms": 700},
        "venue": {"bids": [[4999, 5]], "asks": [[5001, 7]], "trades": [], "took_us": {"half": 80, "most": None},
                  "per_second": 70, "age_ms": 0},
    }  # fmt: skip
    new, early, some, none, again, gone = read_page(state, 100, 500, 700, state, "gone")
    assert (new["cost"], new["book"][0], new["orders"]) == ("$1,234.50", ["5,001", "7"], "70"), new
    assert early == new, "the numbers went too early"
    assert (some["cost"], some["delay-half"], some["orders"]) == ("–", "–", "70"), "prices of 1.3 s ago"
    assert none["status"] == "This page has heard nothing for a second.", none
    for side in ("recorder", "leader"):
        (_, _, state, _, number), said = none[side]["parts"][0], none[side]["moment"][1:]
        assert (state, number, said) == ("Not known", "–", ["–", "–"]), none
    assert {none[k] for k in ("cost", "orders", "took-half", "messages")} == {"–"} and none["book"][0] == ["–"] * 2
    assert again["cost"] == "$1,234.50" and gone["phase"] == "gone", (again, gone)
    return {}


def recording(build):
    """A recording is played in the place of the fake exchange. The one used here is of the fake exchange itself."""
    with tempfile.TemporaryDirectory(prefix="flux-live-") as folder:
        v = Visitor(build)
        try:
            time.sleep(5)
            for path in sorted(v.run.dir.glob("A-*.log")):
                shutil.copy(path, folder)
        finally:
            v.close()
        v = Visitor(build, recording=Path(folder), hold=1)
        try:
            assert v.state["recorded"], "the page calls recorded prices made up"
            v.kill("recorder")
            a = v.over("recorder")
            assert a["tone"] == "good" and "stays off" in a["text"], a
            with contextlib.suppress(AssertionError):
                v.until("the end", lambda s: s["phase"] == "ended")
            assert v.state["why"] == "The recording is over.", v.state
            v.honest()
            return {"first_ms": round(a["first_ms"], 1)}
        finally:
            v.close()


def stops(build):
    """Ctrl-C, nobody watching, and kill -9 of the page's own server. Nothing is left, in memory or on the disk."""
    seen = {}
    for how in ("ctrl-c", "nobody", "kill -9"):
        with tempfile.TemporaryDirectory(prefix="flux-live-") as folder:
            idle = "1" if how == "nobody" else "300"
            program = subprocess.Popen(
                [sys.executable, ENGINE / "live/show.py", "--build", build, "--port", "0", "--idle", idle],
                stdout=subprocess.PIPE, text=True, env=os.environ | {"TMPDIR": folder}, start_new_session=True,
            )  # fmt: skip
            try:
                assert program.stdout.readline().startswith("open http://127.0.0.1:")
                group = {line.split()[1] for line in processes() if folder in line} - {str(program.pid)}
                assert group, "none of the programs was found"
                began = time.monotonic()
                if how != "nobody":
                    program.send_signal(signal.SIGINT if how == "ctrl-c" else KILL)
                assert program.wait(20) == (-KILL if how == "kill -9" else 0)
                while left := [p for p in processes() if p.split()[1] in group or folder in p] + os.listdir(folder):
                    assert time.monotonic() - began < 20, f"left after {how}: {left}"
                    time.sleep(0.1)
                seen[how] = round(time.monotonic() - began, 1)
            finally:
                program.kill()
                program.wait()
    return {"seconds": seen}


def processes():
    """Each as "pid group command"."""
    out = subprocess.run(["ps", "-A", "-ww", "-o", "pid=,pgid=,command="], capture_output=True, text=True, check=True)
    return out.stdout.splitlines()


TESTS = {test.__name__: test for test in (buttons, outside, stuck, loss, slow, unproven, page, recording, stops)}

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--build", type=Path, default=ENGINE / "build")
    options = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))
    failed = False
    for name in options.tests or TESTS:
        began = time.monotonic()
        try:
            result = {"passed": True, **TESTS[name](options.build.resolve())}
        except Exception as error:
            failed, result = True, {"passed": False, "why": f"{type(error).__name__}: {error}"}
        print(json.dumps({"test": name, "seconds": round(time.monotonic() - began), **result}), flush=True)
    sys.exit(failed)
