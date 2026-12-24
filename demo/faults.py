"""The faults a visitor can cause. Each one returns when a direct fact says it is over.

  a recorder is back       a new connection, then a real message, in its own log
  a drop was noticed       a fresh list for a market whose numbers had a hole
  the engine is back       "tool view": ready, beating, and using new messages

Times come from the records themselves where there is one, so how often we look
does not matter.
"""

import contextlib
import signal
import time

from programs import Ended, now_ns

DROP = 100  # Messages lost by one press.
HOLD = 2.0  # Seconds a killed or frozen program stays that way, so it can be seen.
GIVE_UP = 15  # Seconds before a recovery is reported as failed.
FEED_FAULTS = {"cut": "cut {}", "drop": f"drop {{}} {DROP}", "damage": "damage {}"}


def wait(run, test, seconds=GIVE_UP, every=0.002):
    end = time.monotonic() + seconds
    while not (found := test()):
        if time.monotonic() > end:
            raise TimeoutError
        if run.ended.wait(every):
            raise Ended
    return found


def cut(run, fault):
    since = now_ns()
    shout(run, fault)
    wait_feeds(run, fault, since)


def shout(run, fault):
    run.say("\n".join(FEED_FAULTS[fault["what"]].format(name) for name in fault["parts"]))


def wait_feeds(run, fault, since):
    """A recorder is back when its own log has a new connection and then a real message."""

    def back():
        logs = [log for name, log in run.read().items() if name in fault["parts"]]
        return all(log.opened > since and log.spoke for log in logs) and max(log.spoke for log in logs)

    fault["recovered_ms"] = (wait(run, back) - since) / 1e6


def drop(run, fault):
    logs = [log for name, log in run.read().items() if name in fault["parts"]]
    before, since = [log.skipped for log in logs], now_ns()
    shout(run, fault)

    def noticed():
        """Nobody sends a fresh list for a market with a hole unless the engine asked for it."""
        fresh = [t for log in logs for gap, t in tuple(log.mended) if gap > since]
        return fresh and min(fresh)

    def all_missed():
        run.read()
        return all(log.skipped >= n + DROP for log, n in zip(logs, before, strict=True))

    wait(run, all_missed)
    with contextlib.suppress(TimeoutError):  # Not noticed is worth saying, but it is not a failed recovery.
        fault["noticed_ms"] = (wait(run, lambda: run.read() and noticed(), 3) - since) / 1e6


def kill(run, fault):
    name, t = fault["to"], now_ns()
    run.signal(name, signal.SIGKILL)
    run.up[name].wait()
    since = hold(run, fault, t)
    run.start(name)
    if name == "engine":
        wait_engine(run, fault, since)
    else:
        wait_feeds(run, fault, since)


def freeze(run, fault):
    t = now_ns()
    run.signal("engine", signal.SIGSTOP)
    since = hold(run, fault, t)
    run.signal("engine", signal.SIGCONT)
    wait_engine(run, fault, since)


def hold(run, fault, t):
    if run.ended.wait(HOLD):
        raise Ended
    since = now_ns()
    fault["down_ms"] = (since - t) / 1e6
    fault["step"] = "recovering"
    return since


def wait_engine(run, fault, since):
    """Back means answering again, and answering from what is arriving now."""

    def back():
        seen = run.view()
        late = behind(run, seen)
        return late is not None and late < 60 and seen["ready"] and seen["engine_age_ms"] < 50

    wait(run, back)
    fault["recovered_ms"] = (now_ns() - since) / 1e6


def catch_up(run):
    """Waits until each recorder is as far as the other is now, in every market. A feed never goes
    back, so what neither has by then will never come. A dead recorder has nothing more to give."""
    a, b = run.read().values()
    newest = [max(pair) for pair in zip(a.number, b.number, strict=True)]

    def level():
        logs = [log for name, log in run.read().items() if run.alive(name)]
        return all(n >= top for log in logs for n, top in zip(log.number, newest, strict=True))

    wait(run, level, 5, 0.01)


def quiet(*logs):
    """Milliseconds since any of these logs got a real message."""
    return (now_ns() - max(log.last for log in logs)) / 1e6


def behind(run, seen):
    """Age of the newest message the engine has used, or None if we do not know. Its own figure
    also counts the recorders' ticks, which go on without any messages, so ask the logs as well."""
    if not seen or seen["feed_age_ms"] is None:
        return None
    return max(seen["feed_age_ms"], quiet(*run.read().values()))
