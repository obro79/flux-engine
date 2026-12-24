"""The live page: the market data engine and the exchange on two machines, at work.

    make live                          then open http://127.0.0.1:8700
    make live RECORDING=DIR            the prices come from a recorder's log A in DIR

parts.py runs the programs. This file decides what the page may say, and page.js only
shows it. The web server is the one of the break-it page. It listens on this machine only.

Two rules. A number that is more than a second old is not shown. And "nothing is
missing" is said only after a check compared everything, and that began after the kill.
"""

import argparse
import contextlib
import signal
import sys
import threading
import time
from pathlib import Path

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
OTHER = {"machine1": "machine2", "machine2": "machine1"}
NAME = {"machine1": "Machine 1", "machine2": "Machine 2"}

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
        self.behind = {}  # Entries that a machine had to reach by now.
        self.trimmed = time.monotonic()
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
            states = [p["state"] for p in self.state["parts"][to]]
            if any(s not in ("Working", "Leading", "Following") for s in states):
                raise Refused("Both have to be working first.")
            self.moments[to] = {"step": "killed"}
            job = self.kill_recorder if to == "recorder" else self.kill_leader
            threading.Thread(target=self.carry_out, args=(job, self.moments[to]), daemon=True).start()
            return to

    def busy(self, side):
        return self.moments[side]["step"] not in ("calm", "over", "failed")

    def carry_out(self, job, moment):
        try:
            job(self.run, moment)
            moment["step"] = "over"
        except Ended:
            pass
        except Exception as error:  # Whatever went wrong, the page must not go on as if it had not.
            moment["step"] = "failed"
            note(f"after a kill: {error!r}")

    def kill_recorder(self, run, moment):
        began = now_ns()
        run.signal("A", signal.SIGKILL)
        run.up["A"].wait()
        dead, saved = now_ns(), run.read()["B"].messages
        # Only a message that was sent after recorder A was gone proves anything.
        first = wait(run, lambda: min((seen for sent, seen, *_ in run.answers if sent > dead), default=0), every=0.02)
        moment["first_ms"] = (first - began) / 1e6
        moment |= {"missing": self.missing(run, dead), "saved": run.read()["B"].messages - saved}
        hold(run, began)
        if run.recording:
            return  # See replay.py.
        since = now_ns()
        moment["step"] = "returning"
        run.start("A")
        wait_feeds(run, {"parts": ["A"]}, since)
        moment |= {"missing": self.missing(run, now_ns()), "back": True}

    @staticmethod
    def missing(run, since):
        """How many messages are in neither log. A lost one shows when its market sends the next, so
        this waits until every market has sent something after `since`."""

        def look():
            found = Stage.verify(run)
            return found if found and found["covers"] > since else None

        found = wait(run, look, 90, 0.2)
        if found["missing"]:  # Or recorder B has not got to them yet. So let it, and look again.
            catch_up(run)
            found = wait(run, look, 90, 0.2)
        return found["missing"]

    def kill_leader(self, run, moment):
        old = run.leader()
        moment["killed"] = old
        sessions, began = set(run.traders["heard"]), time.monotonic()
        run.signal(old, signal.SIGKILL)
        run.up[old].wait()

        def heard():
            """A new leader begins a new session, and every report names its own. The traders note when each is new."""
            return min((t for name, t in run.traders["heard"].items() if name not in sessions), default=0)

        first = wait(run, heard)
        moment["first_ms"] = (first - began) * 1000
        moment |= run.check_told([OTHER[old]])
        hold(run, now_ns() - (time.monotonic() - began) * 1e9)
        moment["step"] = "returning"
        run.follow_again(old)
        run.start(old)
        wait(run, lambda: run.whole() and run.released[old].seq >= self.behind.get(old, 1), 30, 0.05)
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
                note((self.run.dir / "stderr").read_text()[-1500:])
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
        logs, machines = run.read(), run.read_machines()
        run.prices.read()
        self.samples = [*self.samples, (now, logs["A"].messages, logs["B"].messages, run.traders["answered"])][-11:]
        if now - self.trimmed > TRIM and not self.busy("recorder"):
            self.trimmed = now
            threading.Thread(target=trim, args=(run,), daemon=True).start()
        state = {"coin": ASSETS[run.coin], "coins": COINS, "recorded": bool(run.recording)}
        state |= {"parts": {"recorder": self.recorders(), "leader": self.machines()}, "engine": self.engine()}
        state |= {"market": self.market(), "venue": self.venue(), "moments": self.words()}
        first = self.state["phase"] == "starting"
        everything = state["market"] and state["venue"] and run.whole()
        self.tell(state | {"phase": "starting" if first and not everything else "running"})
        self.behind = {name: machines[OTHER[name]].seq for name in OTHER}
        return None

    def tell(self, state):
        with self.news:
            self.state, self.serial = state, self.serial + 1
            self.news.notify_all()

    def per_second(self, column):
        old, new = self.samples[0], self.samples[-1]
        return round((new[column] - old[column]) / (new[0] - old[0])) if len(self.samples) > 1 else None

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
            speed = self.per_second(1 + i)
            found.append({"name": f"Recorder {name}", "state": state, "per_second": speed, "share": share})
        return found

    def market_fresh(self):
        seen = self.run.looked
        return bool(seen) and seen["checked"] > 0 and (now_ns() - seen["at"]) / 1e6 < OLD_MS

    def engine(self):
        seen = self.run.looked
        if not self.run.alive("engine"):
            return "Stopped"
        works = self.market_fresh() and seen["ready"] and (now_ns() - seen["beat"]) / 1e6 < OLD_MS
        return "Working" if works else "Not answering"

    def market(self):
        """The prices of one coin and what they rest on, or None if they are not from right now."""
        seen = self.run.looked
        if self.engine() != "Working" or not any(seen["venues"]):
            return None
        venues = [
            {"name": name, "from": "AB"[v[0]], "bid": v[1] / ONE, "ask": v[2] / ONE} if v else {"name": name}
            for name, v in zip(VENUES, seen["venues"], strict=True)
        ]
        whole = seen["filled"] == seen["order"] * ONE
        return {
            "venues": venues, "order": seen["order"], "cost": seen["cost"] / ONE if whole else None,
            "delay_us": spread(self.run.delays), "checked": seen["checked"], "wrong": seen["wrong"],
        }  # fmt: skip

    def machines(self):
        run, leader = self.run, self.run.leader()
        found = []
        for name, log in run.released.items():
            if not run.alive(name):
                state = "Stopped"
            elif name == leader:
                state = "Leading" if run.prices.age_ms() < OLD_MS else "Not answering"
            elif log.seq < self.behind.get(name, 0):
                state = "Catching up"
            else:
                state = "Following" if leader else "Waiting"
            found.append({"name": NAME[name], "state": state, "entries": log.seq})
        return found

    def venue(self):
        """The book and the trades of our own exchange, or None if no machine is sending prices right now."""
        run, prices = self.run, self.run.prices
        if prices.age_ms() > OLD_MS or not all(prices.book):
            return None
        bids, asks = (sorted(side.items(), reverse=not i)[:5] for i, side in enumerate(prices.book))
        told = time.monotonic() - run.told_at < OLD_MS / 1000  # The traders are there, and still say what they hear.
        return {
            "bids": bids, "asks": asks, "trades": list(prices.trades)[:10],
            "took_us": spread(run.took if told else []), "per_second": self.per_second(3) if told else None,
        }  # fmt: skip

    # What the page says about the last kill.

    def words(self):
        found = {}
        for side, words in (("recorder", self.recorder_words), ("leader", self.leader_words)):
            m = self.moments[side].copy()
            tone, text = words(m)
            if m["step"] == "failed":
                tone, text = "bad", "Something went wrong, so nothing can be said about what was lost."
            found[side] = {"tone": tone, "text": text, "first_ms": m.get("first_ms"), "busy": self.busy(side)}
        return found

    def recorder_words(self, m):
        recorded = self.run.recording
        if m["step"] == "calm":
            return "calm", "Both recorders save the same messages. Kill one, and the engine has the other."
        if "first_ms" not in m:
            return "mend", "Recorder A is stopped."
        if "missing" not in m:
            slow = " A quiet market can make this take a minute." if recorded else ""
            return "mend", f"Recorder A is stopped. Comparing both logs.{slow}"
        if m["missing"]:
            return "bad", f"{m['missing']:,} messages are in neither log. They are lost."
        if m.get("back"):
            return "good", "Recorder A is back. Both logs were compared: no message is missing."
        alone = " It stays off, because a recording can not be joined in the middle." if recorded else ""
        return "good", f"No message is missing. Recorder B saved {m['saved']:,} after the kill.{alone}"

    def leader_words(self, m):
        if "killed" not in m:
            return "calm", "Both machines have each order before its trader gets an answer. Kill the one that leads."
        old, new = NAME[m["killed"]], NAME[OTHER[m["killed"]]]
        if "first_ms" not in m:
            return "mend", f"{old} is stopped."
        if "missing" not in m:
            return "mend", f"{new} answers now. Comparing what traders were told with its log."
        if not m["same"]:
            return "bad", "The two machines have different logs."
        if m["missing"]:
            return "bad", f"{m['missing']:,} of {m['told']:,} reports that traders were told do not match the log."
        if m.get("back"):
            return "good", f"{old} is back, and both logs agree. Nothing that a trader was told is missing."
        return "good", f"Nothing that a trader was told is missing. All {m['told']:,} reports match {new}'s log."

    def close(self):
        with self.lock:
            self.quitting.set()
            self.news.notify_all()
        self.run.close()
        self.watcher.join(10)


def trim(run):
    """Deletes the old log files that neither the engine nor its checkpoint needs. If it can not now, then next time."""
    with contextlib.suppress(Ended):
        run.tool("prune", 30)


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
