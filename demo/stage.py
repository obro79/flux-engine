"""Keeps a run going, accepts presses, tells the page what is true now, and collects proof.

a recorder is saving     a real message in its own log within the last second
sent, lost and wrong     "tool verify", which reads both logs from the start

A check vouches only for messages sent before Run.spoken_since(). So a fault is
"done" only once a check covers the moment it was over. If the run ends first,
we cannot say what it lost, and the page says that.
"""

import collections
import contextlib
import shutil
import tempfile
import threading
import time

from faults import FEED_FAULTS, behind, catch_up, cut, drop, freeze, kill, quiet
from programs import NORMAL, Ended, Run, now_ns

RATES = {"10000": 10_000, "50000": 50_000}
BURST = 10  # Seconds a faster rate lasts.
FEEDS = {"A": "A", "B": "B", "both": "AB"}

GAP, PER_MINUTE = 0.25, 40  # Limits on presses, for everybody together.
LINES = 30  # History lines kept, newest first. More only while the oldest still waits for its proof.
IDLE = 30  # Seconds without a viewer before everything stops.
SILENT_MS = 1000  # A recorder this long without a real message is not saving. One comes every 0.5 ms.
OLD_MS = 500  # A price this old is not called current.
FRESH = 15  # Seconds. If nothing newer than this is checked, the totals are not called current. A burst is 10 s.

# A run ends here, so its logs stay small and checks quick. New presses stop, and
# faults still open get a minute to finish. The hard limits below never wait.
RUN_MESSAGES, RUN_SECONDS, LAST_CALL = 500_000, 600, 60
RUN_BYTES = 2 << 30
DISK_TO_START, DISK_TO_GO_ON = 5 << 30, 3 << 30

# Our name for each total -> the checker's.
COUNTED = {"sent": "messages", "lost": "missing", "answers": "answers_checked", "wrong": "answers_wrong"}


class Refused(Exception):
    """A press that cannot be allowed right now. The text is shown to the visitor."""


def note(text):
    with contextlib.suppress(OSError):  # The terminal may be gone.
        print(f"demo: {text}", flush=True)


def free():
    return shutil.disk_usage(tempfile.gettempdir()).free


class Stage:
    def __init__(self, build):
        self.build = build
        self.lock = threading.RLock()
        self.news = threading.Condition(self.lock)
        self.quitting = threading.Event()  # The whole server is stopping.
        self.viewers, self.last_viewer = 0, time.monotonic()
        self.run, self.runs = None, 0
        self.last_call = None  # When this run passed its limit, so no more presses.
        self.state, self.serial = {"phase": "starting"}, 0
        self.past = dict.fromkeys(("sent", "lost", "answers", "wrong", "unsure"), 0)  # From finished runs.
        self.check = None  # The newest check of this run that worked.
        self.told = 0  # Losses of this run that some history line already accounts for.
        self.busy = {}  # What is broken now: part -> the fault that broke it.
        self.faults = collections.deque()  # The history.
        self.made = 0
        self.presses = collections.deque(maxlen=PER_MINUTE)
        self.rate = NORMAL
        self.samples = collections.deque(maxlen=8)
        self.threads = [threading.Thread(target=t, daemon=True) for t in (self.watch, self.prove)]
        for t in self.threads:
            t.start()

    # What a visitor may do.

    def press(self, what, to):
        with self.lock:
            now = time.monotonic()
            if self.state["phase"] != "running":
                raise Refused("Still starting. Try again in a moment.")
            if self.last_call or self.run.ended.is_set():
                raise Refused("A fresh run is about to start. Try again in a moment.")
            if self.presses and now - self.presses[-1] < GAP:
                raise Refused("That was very quick. Try again.")
            if len(self.presses) == PER_MINUTE and now - self.presses[0] < 60:
                raise Refused("That is a lot of breaking. Wait a minute, then carry on.")
            if len(self.faults) >= LINES and self.faults[-1]["step"] != "done":
                raise Refused("The checker has fallen behind. Try again in a moment.")
            if what in FEED_FAULTS and to in FEEDS:
                parts, job = tuple(FEEDS[to]), drop if what == "drop" else cut
            elif what == "kill" and to in ("A", "B", "engine"):
                parts, job = (to,), kill
            elif what == "freeze" and to == "engine":
                parts, job = ("engine",), freeze
            elif what == "rate" and to in RATES:
                parts, job = ("speed",), self.burst
            else:
                raise ValueError("no such action")
            if any(p in self.busy for p in parts):
                raise Refused("That part is still recovering. Try again in a moment.")
            self.presses.append(now)
            return self.begin(what, to, parts, job)["id"]

    def begin(self, what, to, parts=(), job=None):
        """Adds a line to the history. With no job there is nothing to wait for, so the caller settles it."""
        with self.lock:
            self.made += 1
            others = self.open_faults()
            fault = {"id": self.made, "what": what, "to": to, "at": time.time(), "parts": parts}
            fault |= {"step": "broken" if job else "checking", "with": [f["id"] for f in others]}
            for f in others:  # A loss can then name everything it could be due to.
                f["with"].append(self.made)
            self.faults.appendleft(fault)
            while len(self.faults) > LINES and self.faults[-1]["step"] == "done":
                self.faults.pop()
            for p in parts:
                self.busy[p] = fault
            if job:
                threading.Thread(target=self.carry_out, args=(job, fault, self.run), daemon=True).start()
            return fault

    def carry_out(self, job, fault, run):
        with contextlib.suppress(Ended):  # Then finish() has the last word on this fault.
            try:
                job(run, fault)
            except TimeoutError:
                fault["failed"] = True
            except Ended:
                raise
            except Exception as error:  # A bug here must show on the page, not vanish.
                fault["failed"] = True
                note(f"{fault['what']} {fault['to']}: {error!r}")
            with self.lock:  # However long it then takes, nothing is said about losses until a check covers this.
                if not run.ended.is_set():
                    fault["step"], fault["over"] = "checking", now_ns()
                    self.free_parts(fault)

    def settle(self, fault, covered):
        """Ends a fault. If no check covers it, only a loss we did see can be shown."""
        with self.lock:
            self.free_parts(fault)
            lost = self.check["missing"] - self.told if self.check else 0
            if covered or lost:
                shown = ("messages", "missing", "answers_checked", "answers_wrong", "only_a", "only_b")
                fault["proof"] = {k: self.check[k] for k in shown}
                # Every loss goes on one line only, so the lines add up to the total.
                fault["proof"]["lost_here"] = lost
                self.told = self.check["missing"]
            fault["covered"] = covered
            fault["step"] = "done"

    def free_parts(self, fault):
        for p in fault["parts"]:
            if self.busy.get(p) is fault:
                del self.busy[p]

    def burst(self, run, fault):
        self.set_rate(run, RATES[fault["to"]])
        fault["fastest"] = 0
        end = time.monotonic() + BURST
        while time.monotonic() < end:
            if run.ended.wait(0.2):
                raise Ended
            fault["fastest"] = max(fault["fastest"], *(self.state.get("saving") or [0]))
            if (late := self.state.get("behind_ms")) is not None:  # Whatever caused it. The line names what overlapped.
                fault["worst_ms"] = max(fault.get("worst_ms", 0), late)
        self.set_rate(run, NORMAL)

    def set_rate(self, run, rate):
        run.say(f"rate {rate}")
        self.rate = rate

    # What the page shows as true right now.

    def recorder(self, run, name):
        fault = self.busy.get(name)
        if not run.alive(name):
            return "dead"
        if fault and fault["what"] in FEED_FAULTS:
            return fault["what"]
        if fault and fault["step"] == "recovering":
            return "returning"
        return "silent" if quiet(run.logs[name]) > SILENT_MS else "ok"

    def engine(self, run, seen):
        fault = self.busy.get("engine")
        if not run.alive("engine"):
            return "dead"
        if fault and fault["step"] == "recovering":
            return "returning"
        if seen["engine_age_ms"] > 300:
            return "frozen"
        return "ok" if seen["ready"] else "returning"

    def watch(self):
        """Looks at the system five times a second and tells every page."""
        while not self.quitting.wait(0.2):
            try:
                self.look()
            except Ended:
                pass
            except Exception as error:
                note(f"watching: {error!r}")
                if self.run and not self.run.ended.is_set():
                    self.stop_run("reader")
                self.quitting.wait(1)

    def look(self):
        run, now = self.run, time.monotonic()
        if not run:
            return self.renew() if self.viewers else None
        if run.ended.is_set():  # finish() is at work.
            return self.tell({"phase": "starting"})
        logs = run.read()
        for name in ("exchange", "saver"):
            if not run.alive(name):
                return self.stop_run(name)
        for name in ("A", "B", "engine"):
            with self.lock:
                if not run.alive(name) and name not in self.busy:  # Nobody broke this. It must not pass unseen.
                    self.begin("crash", name, (name,), kill)
        idle = not self.viewers and now - self.last_viewer > IDLE
        messages = [log.messages for log in logs.values()]
        if idle or max(messages) > RUN_MESSAGES or now - run.began > RUN_SECONDS:
            self.last_call = self.last_call or now
        finished = self.last_call and (not self.open_faults() or now - self.last_call > LAST_CALL)
        if finished or run.size() > RUN_BYTES or free() < DISK_TO_GO_ON:
            return run.end()  # From this thread, because the other may be stuck in a check. Stopping frees it.
        seen = run.view()
        if not seen:
            return self.tell({"phase": "starting"})
        self.samples.append((now, messages))
        late, coin = behind(run, seen), seen["quotes"][0]
        parts = {n: self.recorder(run, n) for n in "AB"} | {"engine": self.engine(run, seen)}
        ready = self.check and (seen["ready"] or self.state["phase"] == "running")
        return self.tell({
            "phase": "running" if ready else "starting", "run": self.runs, "rate": self.rate, "parts": parts,
            "last_call": bool(self.last_call), "behind_ms": late, "saving": self.saving(),
            "cost": coin["buy_cost"] if coin["venues"] else None, "sources": coin["venues"],
            "price_old": parts["engine"] != "ok" or late is None or late > OLD_MS,
        })  # fmt: skip

    def saving(self):
        """Real messages a second at each recorder, over the last second or two."""
        if len(self.samples) < 2:
            return None
        (t0, a), (t1, b) = self.samples[0], self.samples[-1]
        return [round((y - x) / (t1 - t0)) for x, y in zip(a, b, strict=True)]

    def tell(self, state):
        with self.news:
            check, total = self.check, dict(self.past)
            if check:
                for ours, theirs in COUNTED.items():
                    total[ours] += check[theirs]
                state |= {"age_s": self.unchecked(), "book": check["book"]}
            unread = self.run is not None and self.unchecked() > FRESH
            # Only then may the page show a green zero.
            sure = state["phase"] == "running" and not (unread or self.open_faults() or total["unsure"])
            state |= {"total": total, "unread": unread, "sure": sure, "busy": sorted(self.busy)}
            state["faults"] = [f.copy() for f in self.faults]
            self.state, self.serial = state, self.serial + 1
            self.news.notify_all()

    # The proof.

    def unchecked(self):
        """Seconds of this run, up to now, that no check covers yet."""
        if not self.check:
            return time.monotonic() - self.run.began
        return (now_ns() - self.check["covers"]) / 1e9

    def prove(self):
        """Runs the check over and over. Rests three times as long as it took, but not
        long enough for the totals to grow old, and not while a fault is waiting."""
        while not self.quitting.is_set():
            run, took = self.run, 0.0
            if run:
                try:
                    if run.ended.is_set():
                        self.finish(run)
                    else:
                        took = self.check_run(run)
                except (Ended, TimeoutError):  # No proof this time.
                    pass
                except Exception as error:
                    note(f"checking: {error!r}")
            rested = time.monotonic() + min(max(0.4, took * 3), FRESH / 4)
            while time.monotonic() < rested and not self.quitting.wait(0.1):
                if run and (run.ended.is_set() or self.open_faults("checking")):
                    break

    @staticmethod
    def verify(run):
        """One look at everything so far. None if it does not cover all it should."""
        covers = run.spoken_since()
        seen = run.tool("verify", 60)
        if not covers or not seen or any(seen["damaged"]):  # It stops reading a log at the first damage.
            return None
        book = next((b for b in seen.pop("books") if b["stream"] == 0), None)
        book = book and {side: book[side][:8] for side in ("bids", "asks")}
        return seen | {"book": book, "covers": covers}

    def check_run(self, run):
        began = time.monotonic()
        new = self.verify(run)
        # A message can look lost when one recorder has not got to it yet. So let
        # both catch up, and look again before saying it.
        if new and new["missing"] > (self.check["missing"] if self.check else 0):
            before = self.holes(run)
            catch_up(run)
            new = self.verify(run)
            if self.holes(run) != before:  # A new one. The other copy may still be on its way, so ask the next check.
                new = None
        if new:
            self.accept(new)
        return time.monotonic() - began

    @staticmethod
    def holes(run):
        """How many message numbers each recorder has jumped over so far."""
        return [log.skipped for log in run.read().values()]

    def accept(self, new):
        with self.lock:
            self.check = new
            for f in reversed(self.open_faults("checking")):  # The oldest first, so a loss goes on its line.
                if new["covers"] > f["over"]:
                    self.settle(f, True)
            if new["missing"] > self.told and not self.open_faults():  # No press can have caused it.
                self.settle(self.begin("lost", ""), True)

    def open_faults(self, *steps):
        with self.lock:
            return [f for f in self.faults if (f["step"] in steps if steps else f["step"] != "done")]

    # Starting and ending runs.

    def renew(self):
        with self.lock:
            if self.quitting.is_set():
                return
            if free() < DISK_TO_START:
                return self.tell({"phase": "full"})
            self.runs += 1
            self.rate, self.last_call = NORMAL, None
            self.samples.clear()
            self.run = Run(self.build, seed=self.runs)
            self.tell({"phase": "starting"})

    def stop_run(self, why):
        """Something no restart can mend. Say so, and let finish() start again from nothing."""
        with self.lock:
            self.begin("ended", why)["step"] = "broken"  # Never over. Nobody can say what was on its way just then.
        self.run.end()

    def finish(self, run):
        """Checks a run that has ended one last time, and keeps its totals."""
        try:
            last = self.verify(run)  # Waits until every program has stopped.
        except Exception as error:  # Whatever is wrong, the next run must be able to start.
            note(f"last check: {error!r}")
            last = None
        run.close()
        with self.lock:
            if last:
                self.accept(last)
            unproven = self.open_faults()
            for f in reversed(unproven):
                f["cut_short"] = f["step"] != "checking"
                self.settle(f, False)
            if self.check:
                for ours, theirs in COUNTED.items():
                    self.past[ours] += self.check[theirs]
            self.past["unsure"] += bool(unproven or not last)
            self.run, self.check, self.told = None, None, 0
            self.tell({"phase": "starting"})

    def close(self):
        with self.lock:
            self.quitting.set()
            self.news.notify_all()
            run = self.run
        if run:
            run.close()
        for t in self.threads:
            t.join(10)
