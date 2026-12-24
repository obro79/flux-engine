"""The break-it page. Runs the real programs and lets a visitor break them.

    make && python3 demo/server.py            then open http://127.0.0.1:8600

It only listens on this machine. It reads the system the way any outsider
could: "tool view" for the live state, "tool verify" for the proof. It breaks
things with signals and with the fake exchange's own typed commands. A visitor
picks from fixed lists, so nothing they send ever becomes part of a command.

Every number on the page comes from one of those two tools or from this
program's clock. If something was not measured, the page says so.
"""

import argparse
import collections
import contextlib
import json
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
WEB = HERE.parent.parent / "web"
FILES = {  # Everything this server will ever hand out.
    "/": (HERE / "page.html", "text/html; charset=utf-8"),
    "/page.css": (HERE / "page.css", "text/css; charset=utf-8"),
    "/page.js": (HERE / "page.js", "text/javascript; charset=utf-8"),
    "/flux.svg": (WEB / "flux.svg", "image/svg+xml"),
    "/fonts/geist.woff2": (WEB / "fonts/geist.woff2", "font/woff2"),
    "/fonts/mono.woff2": (WEB / "fonts/mono.woff2", "font/woff2"),
}

NORMAL = 2_000  # Messages a second.
RATES = {"10000": 10_000, "50000": 50_000}
BURST = 10  # Seconds a faster rate lasts.
DROP = 100  # Messages lost by one press.
HOLD = 2.0  # Seconds a killed or frozen program stays that way, so it can be seen.
FEEDS = {"A": "A", "B": "B", "both": "AB"}
FEED_FAULTS = {"cut": "cut {}", "drop": f"drop {{}} {DROP}", "damage": "damage {}"}
LISTS = 48  # Price lists each recorder's copy holds.

GAP, PER_MINUTE = 0.25, 40  # Limits on presses, for everybody together.
VIEWERS = 8
RUN_MESSAGES, RUN_SECONDS = 500_000, 600  # A run ends here, so its logs stay small and checks quick.
IDLE = 30  # Seconds without a viewer before everything stops.
GIVE_UP = 15  # Seconds before a recovery is reported as failed.


class Refused(Exception):
    """A press that cannot be allowed right now. The text is shown to the visitor."""


class Run:
    """One set of the real programs in a temporary folder."""

    def __init__(self, build, seed):
        self.build, self.began = build, time.time()
        self.dir = Path(tempfile.mkdtemp(prefix="flux-demo-"))
        self.errors = open(self.dir / "stderr", "w")  # noqa: SIM115
        self.up = {}
        self.typing = threading.Lock()
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = str(s.getsockname()[1])
        try:
            self.exchange = subprocess.Popen(
                [build / "exchange", "--port", self.port, "--seed", str(seed), "--rate", str(NORMAL)],
                stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=self.errors, text=True,
            )  # fmt: skip
            self.up["exchange"] = self.exchange
            for name in ("A", "B", "engine", "saver"):
                self.start(name)
        except BaseException:
            self.close()
            raise

    def start(self, name):
        command = {
            "A": ["recorder", "--name", "A", "--port", self.port, "--file-mb", "32"],
            "B": ["recorder", "--name", "B", "--port", self.port, "--file-mb", "32"],
            "engine": ["engine", "--audit-every", "20"],
            "saver": ["tool", "checkpoint"],
        }[name]
        self.up[name] = subprocess.Popen(
            [self.build / command[0], *command[1:], "--dir", self.dir], stdin=subprocess.DEVNULL, stderr=self.errors
        )

    def say(self, text):
        with self.typing, contextlib.suppress(BrokenPipeError):
            self.exchange.stdin.write(text + "\n")
            self.exchange.stdin.flush()

    def tool(self, what, folder=None):
        out = subprocess.run(
            [self.build / "tool", what, "--dir", folder or self.dir], capture_output=True, text=True, timeout=60
        )
        try:  # "verify" also exits with 1 when it finds a loss, so read what it said instead.
            return json.loads(out.stdout)
        except ValueError:
            return None

    def view(self):
        return self.tool("view")

    def good_lists(self, name):
        """How many of one recorder's price lists pass their checks, using that copy alone."""
        with tempfile.TemporaryDirectory(prefix="flux-demo-one-") as alone:
            for log in self.dir.glob(f"{name}-*.log"):
                (Path(alone) / log.name).symlink_to(log)
            seen = self.tool("verify", alone)
        return len(seen["books"]) if seen else 0

    def stop_feed(self):
        """Ends the run for good. The logs stay for one last check."""
        for name in ("exchange", "A", "B", "engine", "saver"):
            if p := self.up.get(name):
                p.send_signal(signal.SIGCONT)
                p.kill() if name in "AB" else p.terminate()
                try:
                    p.wait(5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()

    def close(self):
        for p in self.up.values():
            if p.poll() is None:
                p.kill()
                p.wait()
        self.errors.close()
        shutil.rmtree(self.dir, ignore_errors=True)


class Stage:
    """Keeps a run going, applies faults, measures recovery and collects proof."""

    def __init__(self, build):
        self.build = build
        self.lock = threading.RLock()
        self.news = threading.Condition(self.lock)
        self.over = threading.Event()
        self.viewers, self.last_viewer = 0, time.monotonic()
        self.run, self.runs = None, 0
        self.state, self.serial = {"phase": "starting"}, 0
        self.past = dict.fromkeys(("sent", "lost", "answers", "wrong"), 0)  # From finished runs.
        self.busy = {}  # What is broken now: part -> the fault that broke it.
        self.faults = collections.deque(maxlen=30)
        self.made = 0
        self.presses = collections.deque(maxlen=PER_MINUTE)
        self.check = None  # The newest proof of this run.
        self.rate, self.rate_until = NORMAL, 0.0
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
            if self.presses and now - self.presses[-1] < GAP:
                raise Refused("That was very quick. Try again.")
            if len(self.presses) == PER_MINUTE and now - self.presses[0] < 60:
                raise Refused("That is a lot of breaking. Wait a minute, then carry on.")
            if what in FEED_FAULTS and to in FEEDS:
                parts, job = tuple(FEEDS[to]), self.feed_fault
                if "engine" in self.busy:
                    raise Refused("The engine is down. Wait for it to come back.")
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
            return self.begin(what, to, parts, job)

    def begin(self, what, to, parts, job):
        self.made += 1
        fault = {"id": self.made, "what": what, "to": to, "at": time.time(), "step": "broken", "parts": parts}
        fault["run"], fault["lost_before"] = self.runs, self.check["missing"] if self.check else 0
        self.faults.appendleft(fault)
        for p in parts:
            self.busy[p] = fault
        threading.Thread(target=self.carry_out, args=(job, fault, self.run), daemon=True).start()
        return fault["id"]

    def carry_out(self, job, fault, run):
        try:
            job(run, fault)
        except TimeoutError:
            fault["failed"] = True
        except Exception as error:  # A bug here must show on the page, not vanish.
            fault["failed"] = True
            print(f"demo: {fault['what']} {fault['to']}: {error!r}", flush=True)
        fault["step"] = "checking"
        # A loss only shows once the same market speaks again. The quietest
        # markets speak about ten times a second.
        time.sleep(1)
        with self.news:
            for p in fault["parts"]:
                self.busy.pop(p, None)
            asked = time.monotonic()
            self.news.wait_for(lambda: self.over.is_set() or (self.check and self.check["began"] > asked), 60)
            check = self.check  # Of the same run: a run never ends while a fault is waiting for its proof.
            if check and check["began"] > asked:
                shown = ("messages", "missing", "answers_checked", "answers_wrong", "only_a", "only_b")
                fault["proof"] = {k: check[k] for k in shown}
                fault["proof"]["lost_here"] = check["missing"] - fault["lost_before"]
            fault["step"] = "done"

    # The faults. Each one returns when the system has recovered.

    def feed_fault(self, run, fault):
        before = run.view()
        t = time.monotonic()
        run.say("\n".join(FEED_FAULTS[fault["what"]].format(name) for name in fault["parts"]))
        if fault["what"] == "drop":
            self.wait_drop(run, fault, before, t)
        else:
            self.wait_reconnect(run, fault, t)

    def wait_drop(self, run, fault, before, t):
        sides = ["AB".index(p) for p in fault["parts"]]
        while time.monotonic() - t < 2:
            seen = run.view()
            if seen and any(seen["broken"][s] > before["broken"][s] for s in sides):
                fault["noticed_ms"] = (time.monotonic() - t) * 1000
                break
            time.sleep(0.003)
        fault["step"] = "recovering"
        # The live view cannot show whether a spare copy is whole again. Replaying
        # that copy alone can. This gives a "within", not an exact moment, and much
        # of it is the time the replay itself takes.
        while not all(run.good_lists(p) == LISTS for p in fault["parts"]):
            self.not_forever(t)
            time.sleep(0.05)
        fault["within_ms"] = (time.monotonic() - t) * 1000

    def wait_reconnect(self, run, fault, t):
        """A cut shows as silence in that recorder's count, then a jump: 48 fresh lists on reconnecting.

        Silence counts only while the other recorder keeps going. Otherwise a pause
        of the whole computer would look like a cut.
        """
        both = len(fault["parts"]) == 2
        left = {"AB".index(p): None for p in fault["parts"]}  # side -> (its count, the other's, since when)
        quiet = {}  # side -> its count when it went silent
        while left and time.monotonic() - t < (3 if quiet else 0.5):
            seen, now = run.view(), time.monotonic()
            for s in list(left) if seen and seen["engine_age_ms"] < 20 else ():
                n, other = seen["seq"][s], seen["seq"][1 - s]
                if s in quiet:
                    if n >= quiet[s] + LISTS:
                        fault["recovered_ms"] = (now - t) * 1000  # The later one, if both were hit.
                        del left[s]
                elif not left[s] or n > left[s][0] + 2:
                    left[s] = (n, other, now)
                elif now - left[s][2] > 0.01 and (both or other > left[s][1] + 8):
                    quiet[s] = left[s][0]
            time.sleep(0.001)
        if left:  # Missed it. Say so rather than guess, but still make sure it came back.
            fault.pop("recovered_ms", None)
            while not all(run.good_lists(p) == LISTS for p in fault["parts"]):
                self.not_forever(t)
            fault["within_ms"] = (time.monotonic() - t) * 1000

    def kill(self, run, fault):
        name = fault["to"]
        t = time.monotonic()
        if run.up[name].poll() is None:
            run.up[name].send_signal(signal.SIGKILL)
            run.up[name].wait()
        time.sleep(HOLD)
        seen = run.view()
        fault["down_ms"] = (time.monotonic() - t) * 1000
        fault["step"] = "recovering"
        t = time.monotonic()
        run.start(name)
        if name == "engine":
            return self.wait_engine(run, fault, t)
        # Counts come from the engine. If it is down too, start counting when it is
        # back. The time is then only an upper limit, and is shown as one.
        side, start, blind = "AB".index(name), None, False
        while True:
            if seen and seen["ready"] and seen["engine_age_ms"] < 100:
                n = seen["seq"][side]
                # One "connected" note and 48 fresh lists come first. Past those, it is recording news.
                if start is None:
                    start = n
                elif n >= start + LISTS + 12:
                    break
            else:
                blind = True
            self.not_forever(t)
            time.sleep(0.003)
            seen = run.view()
        fault["within_ms" if blind else "recovered_ms"] = (time.monotonic() - t) * 1000

    def freeze(self, run, fault):
        t = time.monotonic()
        run.up["engine"].send_signal(signal.SIGSTOP)
        time.sleep(HOLD)
        fault["down_ms"] = (time.monotonic() - t) * 1000
        fault["step"] = "recovering"
        t = time.monotonic()
        run.up["engine"].send_signal(signal.SIGCONT)
        self.wait_engine(run, fault, t)

    def wait_engine(self, run, fault, t):
        """Back means answering again, and answering from what is arriving now."""
        while True:
            seen = run.view()
            if seen and seen["ready"] and seen["engine_age_ms"] < 50 and seen["feed_age_ms"] < 60:
                fault["recovered_ms"] = (time.monotonic() - t) * 1000
                return
            self.not_forever(t)
            time.sleep(0.003)

    def burst(self, run, fault):
        self.set_rate(run, RATES[fault["to"]])
        fault["fastest"], fault["worst_ms"] = 0, 0.0
        end = time.monotonic() + BURST
        while time.monotonic() < end and not self.over.is_set():
            time.sleep(0.2)
            if self.state.get("saving"):
                fault["fastest"] = max(fault["fastest"], *self.state["saving"])
            if "engine" not in self.busy:  # A delay somebody else caused is not this fault's.
                fault["worst_ms"] = max(fault["worst_ms"], self.state.get("behind_ms") or 0)
        self.set_rate(run, NORMAL)

    def set_rate(self, run, rate):
        run.say(f"rate {rate}")
        self.rate = rate

    @staticmethod
    def not_forever(since):
        if time.monotonic() - since > GIVE_UP:
            raise TimeoutError

    def settled(self):
        return all(f["step"] == "done" for f in self.faults)

    # The two loops behind the page.

    def watch(self):
        """Looks at the system five times a second and tells every page."""
        while not self.over.is_set():
            began = time.monotonic()
            try:
                self.look(began)
            except Exception as error:
                print(f"demo: watching: {error!r}", flush=True)
                time.sleep(1)
            self.over.wait(max(0.0, began + 0.2 - time.monotonic()))

    def look(self, now):
        run = self.run
        idle = not self.viewers and now - self.last_viewer > IDLE
        if not run:
            if self.viewers:
                self.renew()
            return
        sent = self.check["messages"] if self.check else 0
        if self.settled() and (idle or sent > RUN_MESSAGES or time.time() - run.began > RUN_SECONDS):
            self.finish()
            return
        for name, p in run.up.items():
            if p.poll() is None:
                continue
            if name in ("exchange", "saver"):
                print(f"demo: {name} stopped by itself", flush=True)
                self.finish()
                return
            with self.lock:
                if name not in self.busy:  # Nobody broke this. It must not pass unseen.
                    self.begin("crash", name, (name,), self.kill)
        seen = run.view()
        state = {"phase": "running" if seen and self.check else "starting", "rate": self.rate, "run": self.runs}
        if seen:
            # The recorders' counts reach us through the engine. While it is down or
            # behind they are old, which would look like slow recorders. Show nothing then.
            if seen["engine_age_ms"] < 100 and seen["feed_age_ms"] < 100:
                self.samples.append((now, seen["seq"]))
            else:
                self.samples.clear()
            coin = seen["quotes"][0]
            state |= {
                "behind_ms": seen["feed_age_ms"],
                "engine_age_ms": seen["engine_age_ms"],
                "saving": self.saving(),
                "cost": coin["buy_cost"] if coin["venues"] else None,
                "sources": coin["venues"],
            }
        self.tell(state)

    def saving(self):
        """Records a second at each recorder, over the last second or two."""
        if len(self.samples) < 2:
            return None
        (t0, a), (t1, b) = self.samples[0], self.samples[-1]
        return [max(0, round((b[i] - a[i]) / (t1 - t0))) for i in (0, 1)]

    def tell(self, state):
        with self.news:
            run, check = self.run, self.check
            engine = "ok"
            if run:
                alive = {n: p.poll() is None for n, p in run.up.items()}
                if not alive["engine"]:
                    engine = "dead"
                elif state.get("engine_age_ms", 0) > 300:
                    engine = "frozen"
                state["parts"] = {n: self.part(n, alive[n]) for n in "AB"} | {"engine": engine}
            if check:
                state["check"] = {k: check[k] for k in ("messages", "missing", "answers_checked", "answers_wrong")}
                state["check"]["age_s"] = time.monotonic() - check["ended"]
                state["book"] = check["book"]
                state["total"] = {
                    "sent": self.past["sent"] + check["messages"],
                    "lost": self.past["lost"] + check["missing"],
                    "answers": self.past["answers"] + check["answers_checked"],
                    "wrong": self.past["wrong"] + check["answers_wrong"],
                }
            else:
                state["total"] = self.past
            state["busy"] = sorted(self.busy)
            state["faults"] = [{k: v for k, v in f.copy().items() if k != "lost_before"} for f in self.faults]
            self.state, self.serial = state, self.serial + 1
            self.news.notify_all()

    def part(self, name, alive):
        fault = self.busy.get(name)
        if not alive:
            return "dead"
        if fault and fault["step"] in ("broken", "recovering"):
            return fault["what"] if fault["what"] in FEED_FAULTS else "returning"
        return "ok"

    def prove(self):
        """Runs the proof over and over. Rests three times as long as it takes, unless a fault is waiting."""
        while not self.over.is_set():
            run, took = self.run, 0.0
            if run:
                with contextlib.suppress(Exception):
                    took = self.check_run(run)
            rested = time.monotonic() + max(0.4, took * 3)
            while time.monotonic() < rested and not self.over.wait(0.1):
                if took and any(f["step"] == "checking" for f in self.faults):
                    break

    def check_run(self, run):
        before = self.check
        began = time.monotonic()
        seen = run.tool("verify")
        # The two logs are still being written. If one is read a moment later than
        # the other, a message can look lost when it was only late. Late messages
        # turn up in a second look and lost ones never do, so look again before saying it.
        if seen and seen["missing"] > (before["missing"] if before else 0):
            time.sleep(0.3)
            began = time.monotonic()
            seen = run.tool("verify")
        if not seen:
            return 1.0
        ended = time.monotonic()
        book = next((b for b in seen.pop("books") if b["stream"] == 0), None)
        with self.news:
            if run is self.run:
                self.check = {**seen, "began": began, "ended": ended}
                self.check["book"] = book and {s: book[s][:8] for s in ("bids", "asks")}
                self.news.notify_all()
        return ended - began

    def renew(self):
        if shutil.disk_usage(tempfile.gettempdir()).free < 3 << 30:
            self.tell({"phase": "full"})
            return
        with self.lock:
            self.runs += 1
            self.check = None
            self.samples.clear()
            self.rate = NORMAL
            self.run = Run(self.build, seed=self.runs)
        self.tell({"phase": "starting"})

    def finish(self):
        """Ends a run with one last full check, and keeps its totals."""
        with self.lock:
            if not self.settled():
                return
            run, self.run, check = self.run, None, self.check
            self.state = {**self.state, "phase": "starting"}  # No presses from here.
        run.stop_feed()
        last = run.tool("verify") or check
        with self.lock:
            if last:
                self.past["sent"] += last["messages"]
                self.past["lost"] += last["missing"]
                self.past["answers"] += last["answers_checked"]
                self.past["wrong"] += last["answers_wrong"]
            self.check = None
        run.close()
        self.tell({"phase": "starting"})

    def close(self):
        with self.news:
            self.over.set()
            self.news.notify_all()
        for t in self.threads:
            t.join(10)
        if self.run:
            self.run.close()


class Page(BaseHTTPRequestHandler):
    server_version, sys_version = "flux", ""
    timeout = 20

    def ours(self):
        """Refuses other websites that point a visitor's browser at this server."""
        port = self.server.server_port
        homes = {f"127.0.0.1:{port}", f"localhost:{port}"}
        origin = self.headers.get("Origin")
        return self.headers.get("Host") in homes and (origin is None or origin.removeprefix("http://") in homes)

    def answer(self, code, body, kind="application/json"):
        self.send_response(code)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy", "default-src 'self'; frame-ancestors 'none'")
        self.end_headers()
        self.wfile.write(body)

    def say(self, code, **fields):
        self.answer(code, json.dumps(fields).encode())

    def do_GET(self):
        if not self.ours():
            return self.say(403, error="Not from here.")
        if self.path == "/live":
            return self.stream()
        if self.path not in FILES:
            return self.say(404, error="No such page.")
        path, kind = FILES[self.path]
        self.answer(200, path.read_bytes(), kind)

    def do_POST(self):
        if not self.ours():
            return self.say(403, error="Not from here.")
        if self.path != "/break" or self.headers.get("Content-Type") != "application/json":
            return self.say(400, error="No such action.")
        try:
            size = int(self.headers.get("Content-Length", ""))
            if not 0 < size <= 200:
                raise ValueError
            asked = json.loads(self.rfile.read(size))
            what, to = asked["what"], asked["to"]
            if not isinstance(what, str) or not isinstance(to, str):
                raise ValueError
            self.say(200, id=self.server.stage.press(what, to))
        except Refused as why:
            self.say(409, error=str(why))
        except (ValueError, KeyError, TypeError, RecursionError):
            self.say(400, error="No such action.")

    def stream(self):
        stage = self.server.stage
        with stage.lock:
            full = stage.viewers >= VIEWERS
            if not full:
                stage.viewers += 1
        if full:
            return self.say(503, error="Too many people are watching.")
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            seen = -1
            while not stage.over.is_set():
                with stage.news:
                    stage.news.wait_for(lambda last=seen: stage.over.is_set() or stage.serial != last, 5)
                    seen, state = stage.serial, json.dumps(stage.state)
                self.wfile.write(f"data: {state}\n\n".encode())
        except OSError:
            pass  # The page was closed.
        finally:
            with stage.lock:
                stage.viewers -= 1
                stage.last_viewer = time.monotonic()

    def log_message(self, *args):
        pass


class Server(ThreadingHTTPServer):
    daemon_threads = True
    stage: Stage


def serve(port, build):
    server = Server(("127.0.0.1", port), Page)  # Never reachable from outside this machine.
    server.stage = Stage(build)
    return server


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=8600)
    parser.add_argument("--build", type=Path, default=HERE.parent / "build")
    options = parser.parse_args()
    missing = [p for p in ("exchange", "recorder", "engine", "tool") if not (options.build / p).exists()]
    if missing:
        parser.error(f"run make first, {', '.join(missing)} not built")
    server = serve(options.port, options.build.resolve())

    def stop(*_):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, stop)
    print(f"open http://127.0.0.1:{server.server_port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.stage.close()
        server.server_close()


if __name__ == "__main__":
    main()
