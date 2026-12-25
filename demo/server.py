"""The break-it page. Runs the real programs and lets a visitor break them.

    make && python3 demo/server.py            then open http://127.0.0.1:8600

This file is the web part. programs.py runs the programs and reads their logs.
faults.py breaks things and times recoveries. stage.py takes presses and collects proof.

It only listens on this machine. A visitor picks from fixed lists, so nothing
they send ever becomes part of a command.
"""

import argparse
import json
import signal
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from stage import Refused, Stage

HERE = Path(__file__).resolve().parent
WEB = HERE.parent / "web"
FILES = {  # Everything this server will ever hand out.
    "/": (HERE / "page.html", "text/html; charset=utf-8"),
    "/page.css": (HERE / "page.css", "text/css; charset=utf-8"),
    "/page.js": (HERE / "page.js", "text/javascript; charset=utf-8"),
    "/flux.svg": (WEB / "flux.svg", "image/svg+xml"),
    "/fonts/geist.woff2": (WEB / "fonts/geist.woff2", "font/woff2"),
    "/fonts/mono.woff2": (WEB / "fonts/mono.woff2", "font/woff2"),
}
VIEWERS = 8


class Page(BaseHTTPRequestHandler):
    server_version, sys_version = "flux", ""
    timeout = 20
    files = FILES  # Another page (day/stage.py) has others.

    def ours(self):
        """Refuses other websites that point a visitor's browser at this server."""
        port = self.server.server_port
        homes = {f"127.0.0.1:{port}", f"localhost:{port}"}
        origin = self.headers.get("Origin")
        return self.headers.get("Host") in homes and (origin is None or origin.removeprefix("http://") in homes)

    def own_page(self):
        """Browsers say which kind of page a request comes from. Plain image requests carry no Origin, only this."""
        return self.ours() and self.headers.get("Sec-Fetch-Site", "same-origin") == "same-origin"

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
        if not self.ours() or (self.path == "/live" and not self.own_page()):
            return self.say(403, error="Not from here.")
        if self.path == "/live":
            return self.stream()
        if self.path not in self.files:
            return self.say(404, error="No such page.")
        path, kind = self.files[self.path]
        self.answer(200, path.read_bytes(), kind)

    def do_POST(self):
        if not self.own_page():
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
            while not stage.quitting.is_set():
                with stage.news:
                    new = stage.news.wait_for(lambda last=seen: stage.quitting.is_set() or stage.serial != last, 1)
                    seen, state = stage.serial, json.dumps(stage.state)
                # With nothing new, send an empty comment. It finds out whether the page
                # is still there, and never makes old numbers look fresh.
                self.wfile.write(f"data: {state}\n\n".encode() if new else b":\n\n")
                self.wfile.flush()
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
    asked = []
    # Ctrl-Z too (SIGTSTP). It would pause this server but not its programs, and then nobody watches the limits.
    for sign in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP, signal.SIGQUIT, signal.SIGTSTP):
        signal.signal(sign, lambda *_: asked.append(True))  # Only a note, so a second one cannot disturb the cleanup.
    server = serve(options.port, options.build.resolve())
    threading.Thread(target=server.serve_forever, daemon=True).start()
    print(f"open http://127.0.0.1:{server.server_port}", flush=True)
    while not asked:
        time.sleep(0.1)
    server.stage.close()


if __name__ == "__main__":
    main()
