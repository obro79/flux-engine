"""Attacks on the live page. Each one fails while the bug it shows is there.

    python3 tests/attack4_live.py            all of them
    python3 tests/attack4_live.py slow       the ones you name
"""

import json
import sys
import time

import live
from live import CONT, ENGINE, KILL, STOP, Visitor


def slow(build):
    """The engine stands still for 0.4 s, again and again. The page's 99% has to be a slow one then.

    notes/live.md: "What does your 99% leave out? Nothing slow." look.cpp: "A slow
    answer still counts, however late it comes." The same look.cpp also reports each
    answer that it does not measure, with both times, so those say how slow it really was.
    """
    v = Visitor(build)
    try:
        run = v.run
        run.delays, everything, seen = [], [], 0
        end = time.monotonic() + 20
        while time.monotonic() < end:
            run.signal("engine", STOP)
            time.sleep(0.4)
            run.signal("engine", CONT)
            time.sleep(0.4)
            new = [a for a in run.answers if a[1] > seen]
            seen = max((a[1] for a in new), default=seen)
            everything += [(a[1] - a[0]) / 1e6 for a in new]
        everything.sort()
        measured = sorted(d / 1000 for d in run.delays)
        over = lambda all_: round(100 * sum(d > 100 for d in all_) / len(all_), 1)  # noqa: E731
        most = lambda all_: round(all_[len(all_) * 99 // 100])  # noqa: E731
        found = {"all": len(everything), "measured": len(measured), "over_100ms_%": [over(everything), over(measured)],
                 "99%_ms": [most(everything), most(measured)], "slowest_ms": [round(everything[-1]), round(measured[-1])]}  # fmt: skip
        assert most(measured) > most(everything) / 2, f"really against measured: {found}"
        return found
    finally:
        v.close()


def lost_later(build):
    """After a kill is over, messages are lost on both sides. The page must not go on saying that none is."""
    v = Visitor(build)
    try:
        v.kill("recorder")
        assert v.over("recorder")["tone"] == "good"
        v.run.say("drop A 200\ndrop B 200")
        time.sleep(4)
        found = v.run.tool("verify", 60)
        assert found["missing"] > 0, "nothing was lost, so this shows nothing"
        time.sleep(20)
        m = v.state["moments"]["recorder"]
        assert m["tone"] != "good", f"{found['missing']} are in neither log, and after 24 s the page says: {m['text']}"
        return {}
    finally:
        v.close()


def dead_later(build):
    """After both kills are over, a part dies from outside. The green line must not go on saying that it is back."""
    v = Visitor(build)
    try:
        for side in ("recorder", "leader"):
            v.kill(side)
        for side in ("recorder", "leader"):
            assert v.over(side)["tone"] == "good"
        back = next(n for n in ("Machine 1", "Machine 2") if n in v.state["moments"]["leader"]["text"])
        v.run.signal("A", KILL)
        v.run.signal(live.PARTS[back], KILL)
        time.sleep(3)
        s = v.state
        states = {p["name"]: p["state"] for side in s["parts"].values() for p in side}
        assert states["Recorder A"] == states[back] == "Stopped", states
        said = [s["moments"][k]["text"] for k in ("recorder", "leader") if s["moments"][k]["tone"] == "good"]
        assert not said, f"{states}, and in green: {said}"
        return {}
    finally:
        v.close()


def witness(build):
    """The witness dies. Without it nobody can take over, so the page has to say something before the button is pressed."""
    v = Visitor(build)
    try:
        v.run.signal("witness", KILL)
        time.sleep(4)
        assert v.state["phase"] == "running"
        before = {"parts": v.state["parts"]["leader"], "words": v.state["moments"]["leader"]["text"]}
        code, body = v.press("kill", "leader")
        if code == 409:
            return {"refused": json.loads(body)}
        v.until("the press to show", lambda s: s["moments"]["leader"]["busy"])
        m = v.over("leader")
        time.sleep(3)
        again = v.press("kill", "leader")
        assert m["tone"] == "good", (
            f"before: {before}. After: {m}, {v.state['parts']['leader']}, "
            f"orders are answered: {v.state['venue'] is not None}, the button: {again}"
        )
        return {}
    finally:
        v.close()


def hiccup(build):
    """The machine that follows stands still for a moment while the leader is killed. The exchange has to come back."""
    v = Visitor(build)
    try:
        run = v.run
        other = live.show.OTHER[run.leader()]
        run.signal(other, STOP)
        time.sleep(0.35)
        code, body = v.press("kill", "leader")
        time.sleep(0.5)
        run.signal(other, CONT)
        if code == 409:
            return {"refused": json.loads(body)}
        v.until("the press to show", lambda s: s["moments"]["leader"]["busy"])
        m = v.over("leader")
        time.sleep(10)
        shown = v.state["parts"]["leader"]
        assert v.state["venue"], f"10 s later nobody trades: {m}, {shown}, the button: {v.press('kill', 'leader')}"
        return {"said": m, "parts": shown}
    finally:
        v.close()


def old_prices(build):
    """The exchange stops sending. show.py: "A number that is more than a second old is not shown." """
    v = Visitor(build)
    try:
        v.run.signal("exchange", STOP)
        began = time.monotonic()
        v.until("the prices to go", lambda s: s["market"] is None, 20)
        took = time.monotonic() - began
        assert took < 1.5, f"the prices stayed for {took:.1f} s after the last message"
        return {"seconds": round(took, 1)}
    finally:
        v.close()


def engine_stalls(build):
    """The engine is frozen for 17 s while recorder A is killed. When it goes on, recorder A has to come back."""
    v = Visitor(build)
    try:
        v.run.signal("engine", STOP)
        v.kill("recorder")
        time.sleep(17)
        v.run.signal("engine", CONT)
        v.over("recorder")
        time.sleep(10)
        state = v.state["parts"]["recorder"][0]["state"]
        assert state == "Working", f"recorder A is {state} for good, the button: {v.press('kill', 'recorder')}"
        return {}
    finally:
        v.close()


TESTS = {t.__name__: t for t in (slow, lost_later, dead_later, witness, hiccup, engine_stalls, old_prices)}

if __name__ == "__main__":
    failed = False
    for name in sys.argv[1:] or TESTS:
        try:
            result = {"passed": True, **TESTS[name](ENGINE / "build")}
        except Exception as error:
            failed, result = True, {"passed": False, "why": f"{type(error).__name__}: {error}"}
        print(json.dumps({"test": name, **result}), flush=True)
    sys.exit(failed)
