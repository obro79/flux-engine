"""The live page: the market data engine and the exchange on two machines, at work.

    make live                          then open http://127.0.0.1:8700
    make live CXX=clang++              on Linux
    make live RECORDING=DIR            the prices come from a recorder's log A in DIR

parts.py runs the programs. This file decides what the page may say, and page.js only
shows it. The web server is the one of the break-it page. It listens on this machine only.

Three rules. When nothing new came for a second, the numbers go. That nothing was
missing is said only after a check that began after the kill, with what it covered and
when. And that line goes when one of the parts that it speaks of stops working.
"""

import argparse
import contextlib
import signal
import sys
import threading
import time
from datetime import datetime
from pathlib import Path
from zoneinfo import ZoneInfo

import parts  # First, because it says where the next ones are.
import server
from faults import catch_up, quiet, wait, wait_feeds
from programs import Ended, now_ns
from reference import ASSETS
from stage import DISK_TO_GO_ON, DISK_TO_START, RUN_BYTES, Refused, Stage, free, note

HERE = Path(__file__).resolve().parent
ONE = 10**8
VENUES = ["Coinbase", "Kraken", "Bitstamp", "Bitfinex"]
COINS = ["BTC", "ETH", "SOL", "LINK"]
HOLD = 6.0  # Seconds a killed part stays dead, so that everybody can see the other one carry on.
TRIM = 20  # Seconds between two rounds of deleting old log files.
ENOUGH = 1000  # Answers before a 99% is shown, so that at least ten of them decide it.
OLD_MS = 1000
PATIENCE = 15  # Seconds that a step after a kill may take. Then it has failed.
WELL = ("Working", "Leading", "Following")
OTHER = {"machine1": "machine2", "machine2": "machine1"}
NAME = {"A": "Recorder A", "machine1": "Machine 1", "machine2": "Machine 2"}

server.FILES.update({
    "/": (HERE / "page.html", "text/html; charset=utf-8"),
    "/page.css": (HERE / "page.css", "text/css; charset=utf-8"),
    "/page.js": (HERE / "page.js", "text/javascript; charset=utf-8"),
})  # fmt: skip


def spread(values):
    """The time that half were under and the time that 99 of 100 were under, or None for what is not known yet."""
    ranked = sorted(values)
    return {
        "half": ranked[len(ranked) // 2] if ranked else None,
        "most": ranked[len(ranked) * 99 // 100] if len(ranked) >= ENOUGH else None,
    }


def clock(t):
    """Always on one line, so with spaces that do not break."""
    text = datetime.fromtimestamp(t, ZoneInfo("America/Los_Angeles")).strftime("%-I:%M:%S %p").lower() + " Pacific"
    return text.replace(" ", "\N{NO-BREAK SPACE}")


def states(parts):
    return " ".join(f"{p['name']}: {p['state'].lower()}." for p in parts)


class Show:
    """Has what the web server asks of a stage: press(), state, and who is watching."""

    def __init__(self, build, recording=None, idle=300):
        self.lock = threading.RLock()
        self.news = threading.Condition(self.lock)
        self.quitting = threading.Event()
        self.viewers, self.last_viewer = 0, time.monotonic()
        self.state, self.serial = {"phase": "starting"}, 0
        self.idle = idle
        # What the last kill of each side led to.
        self.moments = {"recorder": {"step": "calm"}, "leader": {"step": "calm"}}
        self.samples = []  # (when, messages in log A, in log B, orders answered), for the speeds.
        self.behind = {}  # Entries that a machine had to reach by now: what the other one had at the look before.
        self.trimmed, self.trimming = time.monotonic(), threading.Lock()
        self.well = {}  # When each part last worked.
        self.run = parts.Parts(build, recording)
        self.watcher = threading.Thread(target=self.watch, daemon=True)
        self.watcher.start()

    # Presses.

    def press(self, what, to):
        with self.lock:
            if self.state["phase"] != "running":
                raise Refused("Still starting. Try again in a moment.")
            if what == "coin" and to in COINS:
                if self.busy("recorder"):
                    raise Refused("Wait until recorder A is back.")
                self.run.watch_coin(ASSETS.index(to))
                return to
            if what != "kill" or to not in self.moments:
                raise ValueError("no such action")
            if self.busy(to):
                raise Refused("The last kill is not over yet. Try again in a moment.")
            if ill := [p for p in self.parts(to) if p["state"] not in WELL]:
                without = " Without its vote the other machine can not take over." if ill[0]["name"] == "Witness" else ""
                raise Refused(f"Not now. {states(ill)}{without}")
            self.moments[to] = {"step": "killed"}
            job = self.kill_recorder if to == "recorder" else self.kill_leader
            threading.Thread(target=self.carry_out, args=(to, job, self.moments[to]), daemon=True).start()
            return to

    def busy(self, side):
        return self.moments[side]["step"] not in ("calm", "over", "failed")

    def carry_out(self, side, job, moment):
        try:
            job(self.run, moment)
            moment["step"] = "over"
        except Ended:
            pass
        except Exception as error:  # Whatever went wrong, the page must not go on as if it had not.
            note(f"after a kill: {error!r}. The last words of the programs:\n{self.last_words()}")
            try:
                self.start_again(side, moment)
            except Exception as again:
                note(f"it could not be started again: {again!r}")
            moment["step"] = "failed"

    def last_words(self):
        """The end of what the programs printed. Their folder is deleted when the page stops."""
        with contextlib.suppress(FileNotFoundError):
            return (self.run.dir / "stderr").read_text()[-1500:]

    def start_again(self, side, moment):
        """The job failed. Its part must not stay dead for that, or nobody could press the button again."""
        name = moment.get("killed")
        if not name or self.run.alive(name) or (side == "recorder" and self.run.recording):
            return
        self.run.bring_back(name)
        moment["again"] = True

    def kill_recorder(self, run, moment):
        with self.trimming:  # Or it could delete what the check has to read.
            began, moment["killed"] = now_ns(), "A"
        run.signal("A", signal.SIGKILL)
        run.up["A"].wait()
        dead, before = now_ns(), run.sent()
        # Only a message that was sent after recorder A was gone proves anything.
        new = lambda: min((seen for sent, seen, *_ in run.answers if sent > dead), default=0)  # noqa: E731
        moment["first_ms"] = (wait(run, new, PATIENCE, 0.02) - began) / 1e6
        moment |= self.compare(run, dead, before)
        hold(run, began)
        if run.recording:
            return  # See replay.py.
        since = now_ns()
        moment["step"] = "returning"
        run.bring_back("A")
        wait_feeds(run, {"parts": ["A"]}, since)
        moment |= {**self.compare(run, now_ns(), before), "back": True}

    @staticmethod
    def compare(run, since, before):
        """How many messages are in neither log. A lost one shows when its market sends the next, so
        this waits until every market has sent something after `since`. `messages` is how many
        came after the first `before` and were looked for, and `at` is when."""

        def look():
            skipped = {name: log.skipped for name, log in run.read().items()}
            facts = {"messages": run.sent() - before, "at": time.time(), "skipped": skipped}
            found = Stage.verify(run)
            return found and found["covers"] > since and facts | {"missing": found["missing"]}

        found = wait(run, look, 90, 0.2)
        if found["missing"]:  # Or recorder B has not got to them yet. So let it, and look again.
            catch_up(run)
            found = wait(run, look, 90, 0.2)
        return found

    def kill_leader(self, run, moment):
        if not (old := run.leader()):
            raise RuntimeError("the leader went before it could be killed")
        moment["killed"] = old
        sessions, began = set(run.traders["heard"]), time.monotonic()
        run.signal(old, signal.SIGKILL)
        run.up[old].wait()

        def heard():
            """A new leader begins a new session, and every report names its own. The traders note when each is new."""
            return min((t for name, t in run.traders["heard"].items() if name not in sessions), default=0)

        moment["first_ms"] = (wait(run, heard, PATIENCE) - began) * 1000
        moment |= run.check_told([OTHER[old]])
        hold(run, now_ns() - (time.monotonic() - began) * 1e9)
        moment["step"] = "returning"
        run.bring_back(old)

        def level():
            if not run.alive(old):
                raise RuntimeError(f"{old} stopped again by itself")
            return run.whole() and run.released[old].seq >= self.behind.get(old, 1)

        wait(run, level, 30, 0.05)
        moment |= {**run.check_told(list(OTHER)), "back": True}

    # What is true now.

    def watch(self):
        """Looks at everything five times a second and tells every page."""
        why = None
        while not why and not self.quitting.wait(0.2):
            try:
                why = self.look()
            except Exception as error:
                note(f"watching: {error!r}")
                why = "This page could not read what the programs wrote."
        if why:
            note(why)
            if "itself" in why:  # Its last words are in this file, which is about to be deleted.
                note(self.last_words())
            self.tell({"phase": "ended", "why": why})
            time.sleep(0.5)  # So that every page has it.
            self.quitting.set()

    def look(self):
        """Tells the pages what is true now. Returns why the run has to end, or None."""
        run, now = self.run, time.monotonic()
        if not self.viewers and now - self.last_viewer > self.idle:
            return "Nobody was watching any more."
        if run.size() > RUN_BYTES or free() < DISK_TO_GO_ON:
            return "This computer is low on disk space."
        if not run.alive("exchange"):
            return "The recording is over." if run.recording else "The pretend exchange stopped by itself."
        if not all(map(run.alive, ("saver", "look", "traders"))):
            return "A helper program of this page stopped by itself."
        before = {name: run.released[OTHER[name]].seq for name in OTHER}
        logs, _ = run.read(), run.read_machines()
        self.behind = before
        run.prices.read()
        self.samples = [*self.samples, (now, logs["A"].messages, logs["B"].messages, run.traders["answered"])][-11:]
        if now - self.trimmed > TRIM:
            self.trimmed = now
            threading.Thread(target=self.trim, daemon=True).start()
        state = {"coin": ASSETS[run.coin], "coins": COINS, "recorded": bool(run.recording)}
        began = time.monotonic()
        state |= {"parts": {side: self.parts(side) for side in self.moments}}
        state["looked"] = [began, time.monotonic()]  # For the tests. On a slow computer a page hears of it much later.
        for part in (p for side in state["parts"].values() for p in side if p["state"] in WELL):
            self.well[part["name"]] = now
        state |= {"market": self.market(), "venue": self.venue(), "moments": self.words(state["parts"])}
        first = self.state["phase"] == "starting"
        everything = state["market"] and state["venue"] and run.whole()
        self.tell(state | {"phase": "starting" if first and not everything else "running"})
        return None

    def tell(self, state):
        with self.news:
            self.state, self.serial = state, self.serial + 1
            self.news.notify_all()

    def per_second(self, column):
        old, new = self.samples[0], self.samples[-1]
        return round((new[column] - old[column]) / (new[0] - old[0])) if len(self.samples) > 1 else None

    def trim(self):
        """Deletes the old log files that neither the engine nor its checkpoint needs. If it can not now, then next time."""
        with self.trimming, contextlib.suppress(Ended):
            if not self.busy("recorder"):
                self.run.tool("prune", 30)

    def parts(self, side):
        """What each part of one side does right now."""
        if side == "recorder":
            return [*self.recorders(), {"name": "Engine", "state": self.engine()}]
        return [*self.machines(), {"name": "Witness", "state": self.run.witness()}]

    def recorders(self):
        """The two recorders, and whose copy the first answer to each message of the last second used."""
        run, second = self.run, now_ns() - 10**9
        used = [source for _, seen, source, measured in run.answers if measured and seen > second and source < 2]
        found = []
        for i, name in enumerate("AB"):
            state = "Working"
            if not run.alive(name):
                state = "Stopped"
            elif quiet(run.logs[name]) > OLD_MS:
                state = "Coming back" if self.moments["recorder"]["step"] == "returning" else "Saving nothing"
            share = round(100 * used.count(i) / len(used)) if used and state == "Working" else None
            speed = self.per_second(1 + i) if state == "Working" else None
            found.append({"name": f"Recorder {name}", "state": state, "per_second": speed, "share": share})
        return found

    def engine(self):
        looked, now = self.run.looked, now_ns()
        if not self.run.alive("engine"):
            return "Stopped"
        works = looked and looked["checked"] and now - min(looked["at"], looked["ready"]) < OLD_MS * 1e6
        return "Working" if works else "Not answering"

    def market(self):
        """The prices of one coin and what they rest on, or None if nothing new came for a second: from
        the exchange to a recorder, from the engine, or from look.cpp."""
        seen, logs = self.run.looked, self.run.logs.values()
        if self.engine() != "Working" or not any(seen["venues"]):
            return None
        age = max(quiet(*logs), (now_ns() - min(seen["at"], seen["ready"])) / 1e6)
        if age > OLD_MS:
            return None
        venues = [
            {"name": name, "from": "AB"[v[0]], "bid": v[1] / ONE, "ask": v[2] / ONE} if v else {"name": name}
            for name, v in zip(VENUES, seen["venues"], strict=True)
        ]
        whole = seen["filled"] == seen["order"] * ONE
        return {
            "venues": venues, "order": seen["order"], "cost": seen["cost"] / ONE if whole else None,
            "delay_us": spread(self.run.delays), "checked": seen["checked"], "wrong": seen["wrong"], "age_ms": age,
        }  # fmt: skip

    def machines(self):
        run, leader, whole = self.run, self.run.leader(), self.run.whole()
        found = []
        for name, log in run.released.items():
            if not run.alive(name):
                state = "Stopped"
            elif name == leader:
                state = "Leading" if run.prices.age_ms() < OLD_MS else "Not answering"
            elif log.seq < self.behind.get(name, 0) or (leader and not whole):
                state = "Catching up"
            else:
                state = "Following" if leader else "Waiting"
            found.append({"name": NAME[name], "state": state, "entries": log.seq})
        return found

    def venue(self):
        """The book and the trades of our own exchange, or None if no machine is sending prices right now."""
        run, prices = self.run, self.run.prices
        age = max(prices.age_ms(), prices.behind_ms())
        if age > OLD_MS or not all(prices.book):
            return None
        bids, asks = (sorted(side.items(), reverse=not i)[:5] for i, side in enumerate(prices.book))
        told = time.monotonic() - run.told_at < OLD_MS / 1000  # The traders are there, and still say what they hear.
        return {
            "bids": bids, "asks": asks, "trades": list(prices.trades)[:10],
            "took_us": spread(run.took if told else []), "per_second": self.per_second(3) if told else None,
            "age_ms": age,
        }  # fmt: skip

    # What the page says about the last kill.

    def words(self, parts):
        found = {}
        for side, words in (("recorder", self.recorder_words), ("leader", self.leader_words)):
            m = self.moments[side].copy()
            tone, text = words(m)
            if m["step"] == "failed":
                again = f" {NAME[m['killed']]} was started again." if m.get("again") else ""
                tone, text = "bad", f"Something went wrong, so nothing can be said about what was lost.{again}"
            elif tone != "bad" and (ill := self.ill(parts[side], m)):
                tone, text = "bad", states(ill)
                with self.lock:
                    if self.moments[side]["step"] == "over":  # What was said is over for good, also if the part comes back.
                        self.moments[side] = m = {"step": "calm"}
            found[side] = {"tone": tone, "text": text, "first_ms": m.get("first_ms"), "busy": self.busy(side)}
        return found

    def ill(self, parts, moment):
        """The parts that do not work, other than the one that is dead because of the button.
        One that only looks slow has a second, so that a short pause of this computer does not count."""
        if self.state["phase"] == "starting":
            return []
        killed = NAME.get(moment.get("killed")) if self.run.recording or moment["step"] != "over" else None
        soon = time.monotonic() - 1
        found = [p for p in parts if p["state"] not in WELL and p["name"] != killed]
        return [p for p in found if p["state"] == "Stopped" or self.well.get(p["name"], 0) < soon]

    def recorder_words(self, m):
        recorded = self.run.recording
        if "killed" not in m:
            return "calm", "Both recorders listen to the same feed. Kill one, and the engine goes on with the other."
        if "first_ms" not in m:
            return "mend", "Recorder A is stopped."
        if "missing" not in m:
            slow = " A quiet market can make this take a minute." if recorded else ""
            return "mend", f"Recorder A is stopped. Comparing both logs.{slow}"
        at = clock(m["at"])
        if m["missing"]:
            return "bad", f"{m['missing']:,} messages were in neither log at {at}. They are lost."
        # Recorder A missed what came while it was dead. That is no news.
        if any(self.run.logs[name].skipped > m["skipped"][name] for name in ("AB" if m["step"] == "over" else "B")):
            return "mend", f"A recorder missed messages after the check at {at}. Nothing is known about those."
        if m.get("back"):
            return "good", f"Recorder A was back at {at}. None of {m['messages']:,} messages since the kill was missing."
        alone = " In a recording, A stays off." if recorded else ""
        return "good", f"Recorder B had all {m['messages']:,} messages since the kill, checked at {at}.{alone}"

    def leader_words(self, m):
        if "killed" not in m:
            return "calm", "Both machines have each order before its trader gets an answer. Kill the one that leads."
        old, new = NAME[m["killed"]], NAME[OTHER[m["killed"]]]
        if "first_ms" not in m:
            return "mend", f"{old} is stopped."
        if "missing" not in m:
            return "mend", f"{new} answers now. Comparing what traders were told with its log."
        at, told = clock(m["at"]), f"{m['told']:,} reports told to traders"
        if not m["same"]:
            return "bad", f"The two machines had different logs at {at}."
        if m["missing"]:
            return "bad", f"{m['missing']:,} of {told} did not match the log at {at}."
        if m.get("back"):
            return "good", f"{old} was back at {at}. Both logs agreed, and matched all {told}."
        return "good", f"{new}'s log matched all {told}, checked at {at}."

    def close(self):
        with self.lock:
            self.quitting.set()
            self.news.notify_all()
        self.run.close()
        self.watcher.join(10)


def hold(run, began):
    """Waits until the part has been dead for HOLD seconds."""
    if run.ended.wait(max(0, HOLD - (now_ns() - began) / 1e9)):
        raise Ended


def serve(port, *how):
    web = server.Server(("127.0.0.1", port), server.Page)
    web.stage = Show(*how)
    threading.Thread(target=web.serve_forever, daemon=True).start()
    return web


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=8700)
    parser.add_argument("--build", type=Path, default=HERE.parent / "build")
    parser.add_argument("--recording", type=Path, help="a folder with a recorder's log A")
    parser.add_argument("--idle", type=float, default=300, help="stop when nobody has watched for so many seconds")
    options = parser.parse_args()
    if options.recording and not any(options.recording.glob("A-*.log")):
        parser.error(f"there is no log A in {options.recording}")
    if free() < DISK_TO_START:
        parser.error("this needs 5 GB of free disk")
    asked = []
    # Ctrl-Z too, as in demo/server.py: it would pause this program but not the others.
    for sign in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT, signal.SIGTSTP):
        signal.signal(sign, lambda *_: asked.append(True))
    web = serve(options.port, options.build.resolve(), options.recording and options.recording.resolve(), options.idle)
    print(f"open http://127.0.0.1:{web.server_port}   (Ctrl-C stops everything)", flush=True)
    while not asked and not web.stage.quitting.is_set():
        time.sleep(0.1)
    web.stage.close()


if __name__ == "__main__":
    sys.exit(main())
