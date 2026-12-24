"""Keeps a run going, breaks things on request, times each recovery and collects proof.

Where each claim on the page comes from:
  a recorder is back       a new connection, then a real message, in its own log
  a recorder is saving     a real message in its own log within the last second
  a drop was noticed       a fresh list for a market whose numbers had a hole
  the engine is back       "tool view": ready, beating, and using new messages
  sent, lost and wrong     "tool verify", which reads both logs from the start
"""

import collections
import contextlib
import shutil
import signal
import tempfile
import threading
import time

from programs import NORMAL, Ended, Run, now_ns

RATES = {"10000": 10_000, "50000": 50_000}
BURST = 10  # Seconds a faster rate lasts.
DROP = 100  # Messages lost by one press.
HOLD = 2.0  # Seconds a killed or frozen program stays that way, so it can be seen.
FEEDS = {"A": "A", "B": "B", "both": "AB"}
FEED_FAULTS = {"cut": "cut {}", "drop": f"drop {{}} {DROP}", "damage": "damage {}"}

GAP, PER_MINUTE = 0.25, 40  # Limits on presses, for everybody together.
IDLE = 30  # Seconds without a viewer before everything stops.
GIVE_UP = 15  # Seconds before a recovery is reported as failed.
SILENT_MS = 1000  # A recorder this long without a real message is not saving. One comes every 0.5 ms.
OLD_MS = 500  # A price this old is not called current.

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
        self.over = threading.Event()
        self.viewers, self.last_viewer = 0, time.monotonic()
        self.run, self.runs = None, 0
        self.closing = None  # When this run passed its limit.
        self.state, self.serial = {"phase": "starting"}, 0
        self.past = dict.fromkeys(("sent", "lost", "answers", "wrong", "unread"), 0)  # From finished runs.
        self.check, self.unread = None, False  # The newest proof of this run, and whether the last try failed.
        self.told = 0  # Losses of this run that some history line already accounts for.
        self.busy = {}  # What is broken now: part -> the fault that broke it.
        self.faults = collections.deque(maxlen=30)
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
            if self.state["phase"] != "running" or not self.check:
                raise Refused("Still starting. Try again in a moment.")
            if self.closing or self.run.over.is_set():
                raise Refused("A fresh run is about to start. Try again in a moment.")
            if self.presses and now - self.presses[-1] < GAP:
                raise Refused("That was very quick. Try again.")
            if len(self.presses) == PER_MINUTE and now - self.presses[0] < 60:
                raise Refused("That is a lot of breaking. Wait a minute, then carry on.")
            if what in FEED_FAULTS and to in FEEDS:
                parts, job = tuple(FEEDS[to]), self.drop if what == "drop" else self.cut
            elif what == "kill" and to in ("A", "B", "engine"):
                parts, job = (to,), self.kill
            elif what == "freeze" and to == "engine":
                parts, job = ("engine",), self.freeze
            elif what == "rate" and to in RATES:
                parts, job = ("speed",), self.burst
            else:
                raise ValueError("no such action")
            if any(p in self.busy for p in parts):
                raise Refused("That part is still recovering. Try again in a moment.")
            self.presses.append(now)
            return self.begin(what, to, parts, job)["id"]

    def begin(self, what, to, parts=(), job=None):
        """Adds a line to the history. With no job there is nothing to wait for but the proof."""
        with self.lock:
            self.made += 1
            others = [f for f in self.faults if f["step"] != "done"]
            fault = {"id": self.made, "what": what, "to": to, "at": time.time(), "parts": parts, "run": self.runs}
            fault |= {"step": "broken" if job else "checking", "with": [f["id"] for f in others]}
            for f in others:  # A loss can then name everything it could be due to.
                f["with"].append(self.made)
            self.faults.appendleft(fault)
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
            self.settle(fault, self.proven(run, fault))

    def proven(self, run, fault):
        """Waits for a check that is sure to include any loss from this fault. False if none came."""
        with self.lock:
            fault["step"] = "checking"
            self.free_parts(fault)
        # A lost message only shows as a hole once its market speaks again.
        ended = now_ns()
        try:
            self.wait(run, lambda: min(map(max, *(log.heard for log in run.read().values()))) > ended)
            asked = time.monotonic()
            self.wait(run, lambda: self.unread or (self.check and self.check["began"] > asked), 90, 0.05)
        except TimeoutError:
            return False
        return not self.unread

    def settle(self, fault, proven):
        with self.lock:
            if fault["step"] == "done":
                return
            self.free_parts(fault)
            if proven and self.check:
                shown = ("messages", "missing", "answers_checked", "answers_wrong", "only_a", "only_b")
                fault["proof"] = {k: self.check[k] for k in shown}
                # Every loss goes on one line only, so the lines add up to the total.
                fault["proof"]["lost_here"] = self.check["missing"] - self.told
                self.told = self.check["missing"]
            fault["step"] = "done"

    def free_parts(self, fault):
        for p in fault["parts"]:
            if self.busy.get(p) is fault:
                del self.busy[p]

    # The faults. Each one returns when a direct fact says the system has recovered.

    @staticmethod
    def wait(run, test, seconds=GIVE_UP, every=0.002):
        end = time.monotonic() + seconds
        while not (found := test()):
            if time.monotonic() > end:
                raise TimeoutError
            if run.over.wait(every):
                raise Ended
        return found

    def cut(self, run, fault):
        since = now_ns()
        self.shout(run, fault)
        self.wait_feeds(run, fault, since)

    def shout(self, run, fault):
        run.say("\n".join(FEED_FAULTS[fault["what"]].format(name) for name in fault["parts"]))

    def wait_feeds(self, run, fault, since):
        """A recorder is back when its own log has a new connection and then a real message."""

        def back():
            logs = [log for name, log in run.read().items() if name in fault["parts"]]
            return all(log.opened > since and log.spoke for log in logs) and max(log.spoke for log in logs)

        fault["recovered_ms"] = (self.wait(run, back) - since) / 1e6

    def drop(self, run, fault):
        logs = [log for name, log in run.read().items() if name in fault["parts"]]
        before, since = [log.skipped for log in logs], now_ns()
        self.shout(run, fault)

        def noticed():
            """Nobody sends a fresh list for a market with a hole unless the engine asked for it."""
            fresh = [t for log in logs for gap, t in tuple(log.mended) if gap > since]
            return fresh and min(fresh)

        def all_missed():
            run.read()
            return all(log.skipped >= n + DROP for log, n in zip(logs, before, strict=True))

        self.wait(run, all_missed)
        with contextlib.suppress(TimeoutError):  # Not noticed is worth saying, but it is not a failed recovery.
            fault["noticed_ms"] = (self.wait(run, lambda: run.read() and noticed(), 3) - since) / 1e6

    def kill(self, run, fault):
        name, t = fault["to"], now_ns()
        run.signal(name, signal.SIGKILL)
        run.up[name].wait()
        since = self.hold(run, fault, t)
        run.start(name)
        if name == "engine":
            self.wait_engine(run, fault, since)
        else:
            self.wait_feeds(run, fault, since)

    def freeze(self, run, fault):
        t = now_ns()
        run.signal("engine", signal.SIGSTOP)
        since = self.hold(run, fault, t)
        run.signal("engine", signal.SIGCONT)
        self.wait_engine(run, fault, since)

    def hold(self, run, fault, t):
        if run.over.wait(HOLD):
            raise Ended
        since = now_ns()
        fault["down_ms"] = (since - t) / 1e6
        fault["step"] = "recovering"
        return since

    def wait_engine(self, run, fault, since):
        """Back means answering again, and answering from what is arriving now."""

        def back():
            seen = run.tool("view", 5)
            return seen and seen["ready"] and seen["engine_age_ms"] < 50 and self.behind(run, seen) < 60

        self.wait(run, back)
        fault["recovered_ms"] = (now_ns() - since) / 1e6

    def burst(self, run, fault):
        self.set_rate(run, RATES[fault["to"]])
        fault["fastest"], fault["worst_ms"] = 0, 0.0
        end = time.monotonic() + BURST
        while time.monotonic() < end:
            if run.over.wait(0.2):
                raise Ended
            fault["fastest"] = max(fault["fastest"], *(self.state.get("saving") or [0]))
            if set(self.busy) == {"speed"}:  # A delay something else caused is not this fault's.
                fault["worst_ms"] = max(fault["worst_ms"], self.state.get("behind_ms") or 0)
        self.set_rate(run, NORMAL)

    def set_rate(self, run, rate):
        run.say(f"rate {rate}")
        self.rate = rate

    # What the page shows as true right now.

    @staticmethod
    def quiet(*logs):
        """Milliseconds since any of these logs got a real message."""
        return (now_ns() - max(log.last for log in logs)) / 1e6

    def behind(self, run, seen):
        """Age of the newest message the engine has used. Its own figure also counts the
        recorders' ticks, which go on without any messages, so ask the logs as well."""
        return max(seen["feed_age_ms"], self.quiet(*run.logs.values()))

    def recorder(self, run, name):
        fault = self.busy.get(name)
        if not run.alive(name):
            return "dead"
        if fault and fault["what"] in FEED_FAULTS:
            return fault["what"]
        if fault and fault["step"] == "recovering":
            return "returning"
        return "silent" if self.quiet(run.logs[name]) > SILENT_MS else "ok"

    def engine(self, run, seen):
        fault = self.busy.get("engine")
        if not run.alive("engine"):
            return "dead"
        if seen["engine_age_ms"] > 300:
            return "frozen"
        return "returning" if not seen["ready"] or (fault and fault["step"] == "recovering") else "ok"

    def watch(self):
        """Looks at the system five times a second and tells every page."""
        while not self.over.wait(0.2):
            try:
                self.look()
            except Ended:
                pass
            except Exception as error:
                note(f"watching: {error!r}")
                if self.run and not self.run.over.is_set():
                    self.stop_run("reader")
                self.over.wait(1)

    def look(self):
        run, now = self.run, time.monotonic()
        if not run:
            return self.renew() if self.viewers else None
        if run.over.is_set():  # finish() is at work.
            return self.tell({"phase": "starting"})
        logs = run.read()
        for name in ("exchange", "saver"):
            if not run.alive(name):
                return self.stop_run(name)
        for name in ("A", "B", "engine"):
            with self.lock:
                if not run.alive(name) and name not in self.busy:  # Nobody broke this. It must not pass unseen.
                    self.begin("crash", name, (name,), self.kill)
        idle = not self.viewers and now - self.last_viewer > IDLE
        messages = [log.messages for log in logs.values()]
        if idle or max(messages) > RUN_MESSAGES or now - run.began > RUN_SECONDS:
            self.closing = self.closing or now
        finished = self.closing and (self.settled() or now - self.closing > LAST_CALL)
        if finished or run.size() > RUN_BYTES or free() < DISK_TO_GO_ON:
            run.over.set()
            return None
        seen = run.tool("view", 5)
        if not seen:
            return None  # The page says for itself when it stops hearing from us.
        self.samples.append((now, messages))
        behind, coin = self.behind(run, seen), seen["quotes"][0]
        parts = {n: self.recorder(run, n) for n in "AB"} | {"engine": self.engine(run, seen)}
        ready = self.check and self.check["messages"] and (seen["ready"] or self.state["phase"] == "running")
        return self.tell({
            "phase": "running" if ready else "starting", "run": self.runs, "rate": self.rate, "parts": parts,
            "closing": bool(self.closing), "behind_ms": behind, "saving": self.saving(),
            "cost": coin["buy_cost"] if coin["venues"] else None, "sources": coin["venues"],
            "price_old": parts["engine"] != "ok" or behind > OLD_MS,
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
                state |= {"age_s": time.monotonic() - check["ended"], "book": check["book"]}
            state |= {"total": total, "unread": self.unread, "busy": sorted(self.busy)}
            state["faults"] = [f.copy() for f in self.faults]
            self.state, self.serial = state, self.serial + 1
            self.news.notify_all()

    # The proof.

    def prove(self):
        """Runs the check over and over. Rests three times as long as it takes, unless a fault is waiting."""
        while not self.over.is_set():
            run, took = self.run, 0.0
            if run:
                try:
                    if run.over.is_set():
                        self.finish(run)
                    else:
                        took = self.check_run(run)
                except Ended:
                    pass
                except Exception as error:
                    note(f"checking: {error!r}")
            rested = time.monotonic() + max(0.4, took * 3)
            while time.monotonic() < rested and not self.over.wait(0.1):
                if run and (run.over.is_set() or self.any_in("checking")):
                    break

    @staticmethod
    def verify(run):
        began = time.monotonic()
        seen = run.tool("verify", 60)
        if not seen:
            return None
        book = next((b for b in seen.pop("books") if b["stream"] == 0), None)
        book = book and {side: book[side][:8] for side in ("bids", "asks")}
        return seen | {"book": book, "began": began, "ended": time.monotonic()}

    def check_run(self, run):
        new = self.verify(run)
        # The two logs are still being written. If one is read a moment later than
        # the other, a message can look lost when it was only late. Late messages
        # turn up in a second look and lost ones never do, so look again before saying it.
        if not new or new["missing"] > (self.check["missing"] if self.check else 0):
            if run.over.wait(0.3):
                raise Ended
            new = self.verify(run)
        with self.lock:
            self.unread = not new
            if not new:
                return 1.0
            self.check = new
            if new["missing"] > self.told and self.settled():  # Do not leave it for the next press to be blamed.
                self.settle(self.begin("lost", ""), True)
        return new["ended"] - new["began"]

    def settled(self):
        return not self.any_in("broken", "recovering", "checking")

    def any_in(self, *steps):
        with self.lock:
            return any(f["step"] in steps for f in self.faults)

    # Starting and ending runs.

    def renew(self):
        with self.lock:
            if self.over.is_set():
                return
            if free() < DISK_TO_START:
                return self.tell({"phase": "full"})
            self.runs += 1
            self.rate, self.closing = NORMAL, None
            self.samples.clear()
            self.run = Run(self.build, seed=self.runs)
            self.tell({"phase": "starting"})

    def stop_run(self, why):
        """Something no restart can mend. Say so, and let finish() start again from nothing."""
        self.begin("ended", why)
        self.run.over.set()

    def finish(self, run):
        """Ends a run with one last full check, and keeps its totals."""
        run.end()
        last = self.verify(run)
        run.close()
        with self.lock:
            self.check = last or self.check
            for f in reversed(self.faults):
                if f["step"] in ("broken", "recovering"):
                    f["cut_short"] = True
                self.settle(f, bool(last))
            if self.check:
                for ours, theirs in COUNTED.items():
                    self.past[ours] += self.check[theirs]
            self.past["unread"] += not last
            self.run, self.check, self.unread, self.told = None, None, False, 0
            self.tell({"phase": "starting"})

    def close(self):
        with self.lock:
            self.over.set()
            self.news.notify_all()
            run = self.run
        if run:
            run.close()
        for t in self.threads:
            t.join(10)
