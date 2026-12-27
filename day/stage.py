"""The page of a market day: plays it, lets a visitor break the exchange, and shows what is certain.

    make day                                      then open http://127.0.0.1:8610
    python3 day/stage.py day/scenarios/two-kills.txt     another day, with its faults planned

run.py does all the work. This file looks in while it runs, and tells the page:

  confirmed orders lost   answers from half a second ago against the log of the copy that leads now
  trading stopped         from the judge, who is asked again and again while the day goes on
  checked                 how far the judge has compared, and what

Nothing is shown that was not checked: a dash until then. A number is green only if the check
covers time after the last fault, and grey when it is older than 5 seconds, or when the day no
longer runs and has no verdict. Answers, prices and the two logs are checked up to different
moments: the log of a dead copy ends where it died. With real Nasdaq orders nothing is judged
before the end, because the log of such a day is long.

A press becomes a line of the scenario. So the text at the bottom of the page is always the
run you are looking at, and playing it again breaks the same things at the same times.
"""

import argparse
import bisect
import collections
import signal
import sys
import threading
import time
import webbrowser
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEMO, WEB = HERE.parent / "demo", HERE.parent / "web"
sys.path.insert(0, str(HERE))
import notes  # noqa: E402
import run as runs  # noqa: E402
import scenario  # noqa: E402

sys.path[:] = [str(DEMO), *(p for p in sys.path if Path(p).resolve() != HERE)]  # server.py wants the stage.py beside it.
import server as web  # noqa: E402

Refused = web.Refused

FILES = {
    "/": (HERE / "page.html", "text/html; charset=utf-8"),
    "/page.css": (HERE / "page.css", "text/css; charset=utf-8"),
    "/page.js": (HERE / "page.js", "text/javascript; charset=utf-8"),
    "/flux.svg": (WEB / "flux.svg", "image/svg+xml"),
    "/fonts/geist.woff2": (WEB / "fonts/geist.woff2", "font/woff2"),
    "/fonts/mono.woff2": (WEB / "fonts/mono.woff2", "font/woff2"),
}
MS, SECOND = runs.MS, runs.SECOND
PLANNED_AT = 25  # Seconds into the day. If nobody has pressed anything by then, the leader is killed anyway.
SETTLED = SECOND // 2  # An answer this old must be in the log. A younger one may still be on its way there.
FRESH = 5 * SECOND  # A check older than this says nothing about now.
MOST_BARS = 120
PRESSES = {
    "kill": lambda: [scenario.Fault("kill", scenario.LEADER, lasts=3 * SECOND)],
    "double": lambda: scenario.double(0),
    "freeze": lambda: [scenario.Fault("freeze", scenario.LEADER, lasts=SECOND)],
    "lose": lambda: [scenario.Fault("lose", "line A", percent=20, lasts=5 * SECOND)],
    "both": lambda: [scenario.Fault("kill", "the leader and the witness", lasts=3 * SECOND)],
}


def came(n):
    """Did this fault really come, as far as anybody can know by now?"""
    return bool(n["proof"] or (n["end"] is None and not n.get("why")))


class Look:
    """What can be seen of one run while it goes on."""

    def __init__(self, run):
        self.run, self.heard = run, notes.Heard(run.dir / "heard")
        self.logs = [notes.Log(run.dir / str(i)) for i in range(2)]
        self.told = collections.deque()  # (when, what every trader had been told by then)
        self.lost = None  # {"orders", "of", "covers"}
        self.judged = None  # The judge's numbers, and "covers".
        self.suspect = None  # What the judge called broken last time. Said twice, it counts.
        self.broken = None
        self.names = notes.Names(run.tape)

    def read(self):
        """Quick, several times a second."""
        self.heard.read()
        now = runs.now_ns()
        self.told.append((now, self.heard.when[-1] if self.heard.when else 0, dict(self.heard.told)))
        ready = None
        while self.told and self.told[0][0] < now - SETTLED:
            ready = self.told.popleft()
        machines = self.run.machines
        leader = machines and machines.leader()
        if ready and ready[2] and leader is not None and machines.alive(leader):
            self.logs[leader].read()
            gone = notes.lost(ready[2], self.logs[leader].taken)
            self.lost = {"orders": gone, "of": sum(ready[2].values()), "covers": ready[1]}

    def ask_judge(self):
        """Slow. The judge reads files that still grow, so what looks broken has to look so twice.

        And somebody has to lead. An order is in both copies before it is answered, but it gets into
        the log that others can read a moment later. If the leader dies in between, only the next
        leader writes it there. Until there is one, that order looks lost, and nobody can say."""
        leader = self.run.machines.leader()
        if leader is None:
            self.suspect = None
            return
        n, covers = len(self.heard.when), self.heard.when[-1]
        said, _ = self.run.ask_judge("so-far")
        if self.run.machines.leader() != leader or not self.run.machines.alive(leader):
            return
        if said["word"] == runs.BROKEN:
            # Both times under one leader. The last order before a leader died is missing just before that,
            # and once more for a moment when the next one begins.
            if self.suspect == (leader, said["why"]):
                self.broken = said
            self.suspect = leader, said["why"]
            return
        if not (said["reports"] and said["seen"] and said["copied"]):
            print("day: the judge compared nothing:", said["word"], said["unknown"], flush=True)
            return  # It gave up before it had compared anything. Then its zeros say nothing.
        self.suspect = self.broken = None  # Each time it reads everything from the start. What is really lost stays so.
        self.judged = said | {"covers": covers} | self.how_far(said, n)

    def how_far(self, said, n):
        """Up to which answer the two logs were compared with each other, and the prices with the log.
        A copy that is dead or behind has a shorter log, and then the rest was compared with nothing."""
        both = said["copied"] - 3 * said["sessions"]  # Each session begins with itself and two logins.
        prices = n - said["unseen"] * n // max(1, said["changes"])  # So many the slower of the two followers does not have.
        return {name: self.heard.when[min(k, n) - 1] if k > 0 else 0 for name, k in (("logs_at", both), ("prices_at", prices))}

    def bars(self):
        """Answers for each few milliseconds around the last fault, or just now if there was none."""
        when, now = self.heard.when, runs.now_ns()
        faults = [n for n in list(self.run.breaker.done) if n["what"] != "lose" and came(n)] if self.run.breaker else []
        if not faults:
            begin, span, marks = now - SECOND, SECOND, []
            step = 10 * MS
        else:
            last = faults[-1]
            same = [n for n in faults if last["begin"] - n["begin"] < 200 * MS]  # Both halves of a double fault.
            zero = same[0]["begin"]
            again = self.heard.next_after(last["begin"]) if any(n["led"] for n in same) else None
            if again and again - last["begin"] > 10 * SECOND:
                again = None
            begin = zero - 300 * MS
            ends = max(zero + 700 * MS, (again or min(now, zero + 5 * SECOND)) + 300 * MS)
            span = ends - begin
            step = next(s * MS for s in (10, 20, 50, 100, 200) if span / (s * MS) <= MOST_BARS or s == 200)
            marks = [{"at_ms": (n["begin"] - begin) / MS, "what": n["what"], "to": n["to"]} for n in same]
            if again:
                marks.append({"at_ms": (again - begin) / MS, "what": "again", "to": ""})
        counts = [0] * -(-span // step)
        for t in when[bisect.bisect_left(when, begin) : bisect.bisect_left(when, begin + span)]:
            counts[(t - begin) // step] += 1
        seen = [i for i in range(len(counts)) if begin + (i + 1) * step <= now]
        return {"step_ms": step // MS, "counts": counts[: len(seen)], "of": len(counts), "marks": marks}


class Stage:
    def __init__(self, build, plan, planned=True):
        self.build, self.first_plan, self.planned = build, plan, planned
        self.lock = threading.RLock()
        self.news = threading.Condition(self.lock)
        self.quitting, self.wanted = threading.Event(), threading.Event()
        self.viewers, self.last_viewer = 0, time.monotonic()
        self.state, self.serial = {"phase": "starting"}, 0
        self.run = self.look = self.result = None
        self.plan = plan
        self.presses, self.last = 0, {}  # The last thing seen of a day that is over.
        self.losing_until = 0  # The last press of "lose prices" lasts until then.
        self.threads = [threading.Thread(target=t, daemon=True) for t in (self.play, self.watch, self.prove)]
        for t in self.threads:
            t.start()

    def press(self, what, to):
        with self.lock:
            if what == "again":
                if self.wanted.is_set():
                    raise Refused("Somebody has just started a day.")
                if self.state["phase"] not in ("over", "failed"):
                    raise Refused("This day is still being played.")
                # Read again from its text, so what was pressed is planned now.
                self.plan = scenario.parse(self.plan.text()) if to == "same" else self.first_plan
                self.wanted.set()
                return 0
            if what not in PRESSES:
                raise ValueError("no such action")
            run = self.run
            if not run or run.phase != "playing" or not run.breaker:
                raise Refused("Nothing is being played right now.")
            if runs.now_ns() > run.due(run.tape.last) - 2 * SECOND:
                raise Refused("The day is almost over. Play it again to break more.")
            if what == "lose" and (runs.now_ns() < self.losing_until or any(f["what"] == what for f in run.breaker.done if f["end"] is None)):
                raise Refused("Prices are already being lost.")
            if what != "lose" and (run.breaker.waiting or run.breaker.open or not run.machines.the_same()):
                raise Refused("The exchange is still recovering from the last one. Try again in a moment.")
            self.presses += 1
            group = PRESSES[what]()
            if what == "lose":
                self.losing_until = runs.now_ns() + group[0].lasts
            run.press(*group)
            return self.presses

    # One day after another, each when somebody wants it.

    def play(self):
        while not self.quitting.is_set():
            if not (self.wanted.is_set() or (self.result is None and self.viewers)):
                self.quitting.wait(0.1)
                continue
            with self.lock:
                self.wanted.clear()
                self.result, self.presses, self.losing_until = None, 0, 0
                self.state = {"phase": "starting"}
            self.tell()
            result = self.play_one()
            with self.lock:
                self.run, self.result = None, result
            self.tell()

    def play_one(self):
        run = None
        try:
            run = runs.Run(self.plan, self.build, say=lambda _: None, changed=self.tell)
            look = Look(run)
            with self.lock:
                self.look, self.run = look, run
                if self.quitting.is_set():  # Somebody ended us while the day was being written.
                    run.stopping.set()
            run.go()
            self.tell()
            result = run.result()
        except (runs.Refused, runs.Cannot, scenario.Wrong) as why:
            result = {"word": runs.NOT_KNOWN, "why": [str(why)], "refused": isinstance(why, runs.Refused)}
        except Exception as error:  # A bug here must show on the page, and not vanish.
            result = {"word": runs.NOT_KNOWN, "why": [f"this page failed: {error!r}"]}
        finally:
            if run:
                with self.lock:  # Nobody may be reading the notes when they go.
                    self.plan = run.plan
                    self.last = self.seen(run)
                    self.run = None
                run.close()
        self.keep()
        return result

    def keep(self):
        last = HERE.parent / "build/last_day.txt"
        last.parent.mkdir(parents=True, exist_ok=True)
        last.write_text(self.plan.text())

    def watch(self):
        while not self.quitting.wait(0.1):
            with self.lock:
                run, look = self.run, self.look
                if not run or run.phase != "playing":
                    continue
                look.read()
                into = (run.market(runs.now_ns()) - run.tape.first) / SECOND
                if self.planned and not self.presses and not run.plan.faults and into > PLANNED_AT:
                    run.press(*PRESSES["kill"](), planned=True)
            self.tell()

    def prove(self):
        """Asks the judge over and over, and rests twice as long as that took."""
        while not self.quitting.is_set():
            run, look, began = self.run, self.look, time.monotonic()
            if run and run.phase == "playing" and not run.tape.real and look.heard.when:
                try:
                    look.ask_judge()
                except (runs.Cannot, OSError, ValueError) as error:
                    if self.run is run and run.phase == "playing":
                        print(f"day: checking: {error!r}", flush=True)
            self.quitting.wait(max(0.5, 2 * (time.monotonic() - began)))

    # What the page is told.

    def seen(self, run):
        """Everything that is true of this run at this moment."""
        look, now = self.look, runs.now_ns()
        begun = run.start_ is not None
        done = [dict(n) for n in run.breaker.done] if run.breaker else []
        said = {
            "day": f"Made-up day, seed {run.plan.seed}" if run.plan.seed is not None else run.tape.path.name,
            "real": run.tape.real,
            "speed": run.plan.speed,
            "allow_ms": run.plan.allow // MS,
            "scenario": run.plan.text(),
            "parts": self.parts(run, done),
            "clock": scenario.clock(min(run.market(now), run.tape.last))[:8] if begun else None,
            "from": scenario.clock(run.tape.first)[:8],
            "to": scenario.clock(run.tape.last)[:8],
            "part": min(1, max(0, (now - run.start_) / (run.due(run.tape.last) - run.start_))) if begun else 0,
            "busy": bool(run.breaker and (run.breaker.waiting or run.breaker.open)),
        }
        if not begun:
            return said
        said["bars"] = look.bars()
        said["silent_ms"] = round((now - look.heard.when[-1]) / MS) if look.heard.when else None
        said["reached"] = self.reached(run, look, now)
        upto = lambda t: scenario.clock(run.market(t))[:8]  # noqa: E731
        if look.lost:
            said["lost"] = {"orders": look.lost["orders"], "of": look.lost["of"], "upto": upto(look.lost["covers"])}
            said["lost"]["sure"] = self.sure(run, done, look.lost["covers"], now)
        if j := look.judged:
            sure = self.sure(run, done, j["covers"], now)
            said["stops"] = {"longest_ms": round(j["longest_stop_ns"] / MS), "count": len(j["stops"]), "sure": sure}
            said["checked"] = {"answers": j["reports"], "prices": j["seen"], "logs": j["copied"], "upto": upto(j["covers"]), "sure": sure}
            behind = {}
            for what in ("logs", "prices"):
                at = j[f"{what}_at"]
                if j["covers"] - at > SETTLED or self.sure(run, done, at, now) != sure:
                    behind[what] = upto(max(at, run.start_))
            said["checked"]["behind"] = behind
            if behind and sure == "good":
                said["checked"]["sure"] = "part"
        if look.broken:
            said["broken"] = look.broken["why"]
        said["faults"] = [self.fault(run, look, n) for n in reversed(done)]
        return said

    @staticmethod
    def sure(run, done, covers, now):
        """old, or before the last fault, or good. Only the last one may be green."""
        if now - covers > FRESH or run.phase != "playing":  # When it has stopped nobody looks any more. The verdict comes next.
            return "old"
        for n in done:
            # Answers from the first moments after a kill were already on their way when it came.
            after = (n["end"] or now) if n["what"] == "lose" else n["begin"] + run.machines.quiet
            if covers <= after:
                return "before"
        return "good"

    @staticmethod
    def reached(run, look, now):
        """How fast the day really went: the market time of the newest answered order, by the time it took."""
        took, line = now - run.start_, sum(look.heard.told.values())
        if took < SECOND or line <= run.tape.standing:
            return None
        return round((look.names.due[line - 1] - run.tape.first) / took, 2)

    def fault(self, run, look, n):
        begin = n["begin"]
        out = {k: n.get(k) for k in ("what", "to", "planned", "proof", "why")}
        out |= {"line": n["line"], "clock": scenario.clock(run.market(begin))[:8], "over": n["end"] is not None, "came": came(n)}
        if n["what"] == "kill" and n["led"] and (again := look.heard.next_after(begin)):
            out["again_ms"] = round((again - begin) / MS)
        return out

    @staticmethod
    def parts(run, done):
        if not run.machines or len(run.machines.up) < 3:
            return ["starting"] * 3
        broken = {n["to"]: n["what"] for n in done if n["end"] is None}
        leader, out = run.machines.leader(), []
        for i, name in enumerate(runs.NAMES):
            if not run.machines.alive(i):
                out.append("dead")
            elif broken.get(name) == "freeze":
                out.append("frozen")
            elif i == runs.WITNESS:
                out.append("working")
            elif i == leader:
                out.append("leading" if not run.machines.alone() else "alone")
            else:
                out.append("waiting" if leader is None else "returning" if run.machines.alone() else "following")
        return out

    def tell(self):
        with self.news:
            run, result = self.run, self.result
            if run:
                try:
                    state = {"phase": run.phase} | self.seen(run)
                except (AssertionError, OSError):  # Some part of it is just coming or going.
                    return
                state["phase"] = "judging" if run.phase == "ending" else run.phase
            elif result:
                state = self.last if not result.get("refused") else {}
                state = state | {"phase": "failed" if "judge" not in result else "over", "verdict": self.verdict(result)}
            else:
                state = {"phase": "starting"}
            self.state, self.serial = state, self.serial + 1
            self.news.notify_all()

    @staticmethod
    def verdict(result):
        out = {"word": result["word"], "why": result["why"][:4], "began": not result.get("refused")}
        if j := result.get("judge"):
            out |= {"lost": result["lost"], "of": result["answered"], "stops": len(j["stops"])}
            out |= {"longest_ms": round(j["longest_stop_ns"] / MS), "fingerprint": j["fingerprint"]}
            out |= {"answers": j["reports"], "prices": j["seen"], "logs": j["copied"]}
        return out

    def close(self):
        with self.lock:
            self.quitting.set()
            self.news.notify_all()
            run = self.run
        if run:
            run.stopping.set()
        for t in self.threads:
            t.join(30)


class Page(web.Page):
    files = FILES


def serve(port, build, plan, planned):
    server = web.Server(("127.0.0.1", port), Page)  # Never reachable from outside this machine.
    server.stage = Stage(build, plan, planned)
    return server


def main():
    parser = argparse.ArgumentParser(description="Plays a market day on a page, and lets you break the exchange.")
    parser.add_argument("scenario", nargs="?", help="a scenario file. Without one: the made-up day, seed 7")
    parser.add_argument("--port", type=int, default=8610)
    parser.add_argument("--build", type=Path, default=HERE.parent / "build")
    parser.add_argument("--open", action="store_true", help="open it in the browser")
    options = parser.parse_args()
    try:
        plan = scenario.read(options.scenario) if options.scenario else scenario.Scenario()
    except scenario.Wrong as why:
        parser.error(str(why))
    missing = [p for p in runs.Run.PROGRAMS if not (options.build / p).exists()]
    if missing:
        parser.error(f"run make first, {', '.join(missing)} not built")
    asked = []
    for sign in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT, signal.SIGTSTP):
        signal.signal(sign, lambda *_: asked.append(True))  # Only a note, so a second one cannot disturb the cleanup.
    server = serve(options.port, options.build.resolve(), plan, planned=not options.scenario)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    address = f"http://127.0.0.1:{server.server_port}"
    print(f"open {address}", flush=True)
    if options.open:
        webbrowser.open(address)
    while not asked:
        time.sleep(0.1)
    print("stopping", flush=True)
    server.stage.close()


if __name__ == "__main__":
    main()
