"""Tests what stands around a market day: the scenario, the runner, its verdict and the page.

    python3 tests/day_stage.py              every test
    python3 tests/day_stage.py nothing bug  the ones you name
    python3 tests/day_stage.py --short      what CI runs, about 7 minutes

The exchange has its own tests. Here the question is whether this can be fooled: whether a
fault that never came, a player that slept or a lying exchange could still end in KEPT.
"""

import argparse
import collections
import contextlib
import dataclasses
import http.client
import importlib.util
import itertools
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import types
import urllib.request
import zlib
from pathlib import Path

ENGINE = Path(__file__).resolve().parent.parent
sys.path[:0] = [str(ENGINE / "day"), str(ENGINE / "tests")]
import busy_open  # noqa: E402
import many_kills  # noqa: E402
import notes  # noqa: E402
import run as runs  # noqa: E402
import safe_bugs  # noqa: E402
import scenario  # noqa: E402
import tape as tapes  # noqa: E402

BUILD = ENGINE / "build"
HEAD = "tape made-up, seed 3, 14 s\nsetup two copies, memory\nspeed 1\nallow trading stops for 3 s\n"
SECOND = runs.SECOND


def play(text, build=BUILD, head=HEAD, **more):
    lines = []
    result = runs.once(scenario.parse(head + text), build, say=lines.append, **more)
    return result, "\n".join(lines)


class Busy(Exception):
    """This computer was too slow to play the day on time. That is no word about the exchange, so the test runs again."""


def expect(word, result):
    why = result["why"]
    slow = [w for w in why if w.startswith("the player itself was")]
    rest = [w for w in why if w not in slow and not w.startswith(("trading stopped for", "no answer came for"))]
    if result["word"] == runs.NOT_KNOWN and slow and not rest:
        raise Busy(slow[0])
    assert result["word"] == word, (result["word"], why)


def refused(text):
    try:
        scenario.parse(text)
    except scenario.Wrong as why:
        return str(why)
    raise AssertionError(f"this was taken for a scenario: {text}")


def words():
    """The scenario: nothing misspelled gets through, and what is written out reads back the same."""
    line = "09:30:00 kill the leader, back after 3 s"
    wrong = [
        "09:30:00 kil the leader", "09:30:00 kill leader", "09:30:00 kill the leader for 3 s", "09:30:00 kill the leader, back after 3",
        "09:30:00 freeze the follower", "09:30:00 lose 200% of prices on line A, for 1 s", "09:30:00 lose 20% of prices on line C, for 1 s",
        "9:30 kill the leader", "24:00:00 kill the leader", "50 ms later kill the leader", "speed 2\nspeed 3", "speed fast", "tape nasdaq",
        "random 3 faults, between 09:30:01 and 09:30:02", "random 3 faults, seed 1, between 09:30:02 and 09:30:01",
        "random 3 faults, seed 1, between 09:30:01 and 09:30:02, only kill disk", "faults none", "allow anything", "setup one copy, memory",
    ]  # fmt: skip
    for text in wrong:
        rest = "" if text.split()[0] in ("speed", "tape", "allow", "setup") else HEAD
        base = "\n".join(x for x in HEAD.splitlines() if x.split()[0] != text.split()[0]) if not rest else HEAD
        assert "line" in refused(f"{base}\n{text}"), text
    assert "which" in refused(line)
    for path in sorted((ENGINE / "day/scenarios").glob("*.txt")):
        plan = scenario.read(path)
        assert scenario.parse(plan.text()) == plan and "random" not in plan.text(), path
    a, b, c = (scenario.parse(f"{HEAD}random 9 faults, seed {n}, between 09:30:00 and 09:30:50") for n in (5, 5, 6))
    assert a.text() == b.text() != c.text() and len(scenario.groups(a.faults)) == 9
    pressed = scenario.parse(HEAD + line).with_fault(*scenario.double(scenario.when("09:29:59")))
    assert [f.after is not None for f in pressed.faults] == [False, True, False], pressed.text()
    try:
        pressed.check_against(scenario.when("09:29:50"), scenario.when("09:29:59"))
        raise AssertionError("a fault after the end of the day was taken")
    except scenario.Wrong:
        pass
    assert abs(many_kills.limit(20) - 0.139) < 0.001 and abs(many_kills.limit(1000) - 0.003) < 0.0001 and many_kills.limit(0) == 1
    return {"wrong": len(wrong)}


def day():
    """The made-up day: the same bytes for the same seed, and never a second without orders."""
    with tempfile.TemporaryDirectory() as folder:
        a, b, c = (tapes.made_up(Path(folder) / str(i), seed, 14) for i, seed in enumerate((3, 3, 4)))
        assert a.path.read_bytes() == b.path.read_bytes() != c.path.read_bytes()
        due = [row[0] for row in a.rows()][a.standing :]
        longest = max(y - x for x, y in zip(due, due[1:], strict=False))
        assert longest < 50 * runs.MS, "for a moment no order is due, and a stop there would not be seen"
        whole = a.path.read_bytes()
        for bad in (whole[:-1], whole + b"x", b"", b"x" * 64):
            (Path(folder) / "bad").write_bytes(bad)
            with contextlib.suppress(tapes.BadTape):
                tapes.read(Path(folder) / "bad")
                raise AssertionError("half a tape was taken for a whole one")
        return {"lines": a.lines, "trades": a.trades, "longest_gap_ms": round(longest / runs.MS, 1)}


def crowded():
    """The made-up open of many stocks: the same bytes for the same seed, with orders that more than one waiting
    order fills. And what it says of each trade is what the exchange does, with a leader that dies in the first second."""
    size = {"to": 14, "stocks": 300, "standing": 6000, "scale": 0.02}
    with tempfile.TemporaryDirectory() as folder:
        a, b, c = (busy_open.busy_open(Path(folder) / str(i), seed, **size) for i, seed in enumerate((3, 3, 4)))
        assert a.path.read_bytes() == b.path.read_bytes() != c.path.read_bytes()
        rows = list(a.rows())
        stocks, most = len({row[6] for row in rows}), max(row[5] for row in rows)
        assert stocks == 300 and most > 1 and a.standing == 6000, (stocks, most, a)
        due = [row[0] for row in rows[a.standing :]]
        assert due == sorted(due), "the orders are not in the order of their times"
        result, _ = play("09:30:00 kill the leader, back after 1 s\n", head=HEAD.replace("made-up, seed 3, 14 s", f"file {a.path}"))
    expect(runs.KEPT, result)
    assert result["lost"] == 0 and result["judge"]["lines"] == a.lines
    return {"lines": a.lines, "trades": a.trades, "most_met": most}


def whole_day():
    """The whole made-up day, very thin, with the kills of day/scenarios/busy-day.txt. The rush, the quiet afternoon and the
    last minutes have to be in it, and nobody may want to wait after the close."""
    with tempfile.TemporaryDirectory() as folder:
        tape = busy_open.busy_open(Path(folder) / "day", 3, to=23420, stocks=300, standing=6000, scale=0.0005)
        rows = itertools.islice(tape.rows(), tape.standing, None)
        hours, late, acts = collections.Counter(), collections.Counter(), collections.Counter()
        for due, *_, act, _ in rows:
            hours[due // (1800 * SECOND)] += 1
            late[due // (60 * SECOND)] += 1
            acts[due >= busy_open.END, act] += 1
        assert set(hours) == set(range(19, 33)) and hours[19] > 1.5 * hours[29], hours  # Half hours, from 9:30 to 16:00.
        assert late[15 * 60 + 59] > 3 * late[15 * 60], (late[15 * 60 + 59], late[15 * 60])
        assert acts[True, tapes.CANCEL] and all(act == tapes.CANCEL for after, act in acts if after), acts
        plan = scenario.read(ENGINE / "day/scenarios/busy-day.txt")
        result = runs.once(dataclasses.replace(plan, tape=str(tape.path), allow=3 * SECOND), BUILD, say=lambda _: None)
    expect(runs.KEPT, result)
    assert result["lost"] == 0 and result["judge"]["lines"] == tape.lines
    return {"lines": tape.lines, "trades": tape.trades, "faults": len(plan.faults)}


def misfit():
    """A tape for another exchange than ours: with a price or a stock that it can not hold. Then
    the day does not begin. It must not play it and call the exchange broken, because that refused the orders."""
    said = {}
    with tempfile.TemporaryDirectory() as folder:
        whole = tapes.made_up(Path(folder) / "right", 3, 14).path.read_bytes()
        for what, at, value in (("price", 2, 1 << 30), ("stock", 6, 1 << 14)):
            data = bytearray(whole)
            row = list(tapes.LINE.unpack_from(data, tapes.HEAD.size))
            row[at] = value
            tapes.LINE.pack_into(data, tapes.HEAD.size, *row)
            head = list(tapes.HEAD.unpack_from(data))
            head[8] = zlib.crc32(data[tapes.HEAD.size :])
            tapes.HEAD.pack_into(data, 0, *head)
            (Path(folder) / what).write_bytes(data)
            plan = scenario.parse(HEAD.replace("made-up, seed 3, 14 s", f"file {folder}/{what}"))
            result = runs.once(plan, BUILD, say=lambda _: None)
            assert result["word"] == runs.NOT_KNOWN and "line 1 of the tape" in result["why"][0], (what, result)
            said[what] = result["why"][0]
    return said


def wide():
    """A day whose books have thousands of prices, as real ones do. At its end each price follower prints its book, and
    that is more than a pipe holds. Nobody read it, so the follower waited for ever and the run ended in a traceback."""
    prices = 8000
    with tempfile.TemporaryDirectory() as folder:
        path = tapes.made_up(Path(folder) / "wide", 3, 14).path
        data = path.read_bytes()
        head, more = list(tapes.HEAD.unpack_from(data)), bytearray()
        body = tapes.HEAD.size + head[1] * tapes.LINE.size
        for price in range(1, prices + 1):  # All in the last moment, in a stock of their own.
            more += tapes.LINE.pack(head[5], 0, price, 1, 0, 0, 2, 1, tapes.WAIT, 0)
        rest = data[tapes.HEAD.size : body] + more + data[body:]
        head[1], head[8] = head[1] + prices, zlib.crc32(rest)
        path.write_bytes(tapes.HEAD.pack(*head) + rest)
        result, _ = play("", head=HEAD.replace("made-up, seed 3, 14 s", f"file {path}"))
    expect(runs.KEPT, result)
    assert result["judge"]["waiting"] >= prices and result["lost"] == 0
    return {"waiting": result["judge"]["waiting"]}


def told_too_little(kept):
    """A price follower whose notes end early. The judge has to say so. It used to crash."""
    whole = (kept / "seen0").read_bytes()
    for part in (0.1, 0.5, 0.9):
        (kept / "short").write_bytes(whole[: int(len(whole) / 48 * part) * 48])
        command = [BUILD / "judge", "--tape", kept / "tape", "--sent", kept / "sent", "--ready", kept / "ready", "--heard", kept / "heard", "--seen", kept / "short"]
        command += ["--seen", kept / "seen1", "--log", kept / "0", "--log", kept / "1", "--faults", kept / "verdict.faults"]
        command += ["--speed", "1", "--allow-ms", "3000", "--json", kept / "short.json"]
        code = subprocess.run([str(x) for x in command], capture_output=True, check=False).returncode
        assert code == 2, f"the judge ended with {code} when a price follower stopped early"
        said = json.loads((kept / "short.json").read_text())
        assert abs(said["unseen"] / said["changes"] - (1 - part)) < 0.1, "the judge does not say how much it missed"


def twice():
    """The same scenario twice: the same plan, the same faults with proof, the same trades. And as without any fault."""
    calm, _ = play("")
    expect(runs.KEPT, calm)
    text = "09:29:55 freeze the follower, for 300 ms\n50 ms later kill the leader, back after 1 s\n09:30:00 lose 50% of prices on both lines, for 1 s\n"
    seen = []
    for _ in range(2):
        with tempfile.TemporaryDirectory() as folder:
            keep = Path(folder) / "kept"
            result, said = play(text, same_as=calm["judge"]["fingerprint"], keep=keep)
            expect(runs.KEPT, result)
            assert result["lost"] == 0 and result["answered"] == result["judge"]["lines"]
            need = runs.room_for(tapes.read(keep / "tape"))
            used = sum(f.stat().st_blocks * 512 for f in keep.rglob("*") if f.is_file())
            assert need / 4 < used < need, f"the run used {used} bytes, and {need} were worked out"
            told_too_little(keep)
        faults = [(n["line"], n["what"], n["planned"]) for n in result["faults"]]
        assert len(faults) == 3 and all(n["proof"] and n["orders_due"] for n in result["faults"]), result["faults"]
        kill = next(n for n in result["faults"] if n["what"] == "kill")
        assert 200 < kill["answers_again_ms"] < 3000 and "95% limit" in said, kill
        seen.append((result["scenario"], faults, result["judge"]["fingerprint"]))
    assert seen[0] == seen[1], seen
    return {"answers_again_ms": kill["answers_again_ms"], "disk_mb": round(used / 1e6), "worked_out_mb": round(need / 1e6)}


def mixed():
    """What the notes say about each fault when several go on. The end of the witness stops nobody, so no later
    answer belongs to it. A loss of prices goes on when another one ends. And a part that stays dead does not
    hold up the end of the day: that used to wait for ever."""
    text = """
        09:29:52 lose 100% of prices on line A, for 1 s
        500 ms later lose 100% of prices on line A, for 3 s
        09:29:53 kill the witness, back after 1 s
        09:29:56 freeze the leader, for 1 s
        09:29:59 kill the leader
    """
    result, _ = play(text)
    expect(runs.KEPT, result)
    short, long, witness, frozen, last = result["faults"]
    assert [short["what"], long["what"], witness["to"], frozen["what"]] == ["lose", "lose", "the witness", "freeze"], result["faults"]
    assert long["packets"] > 1.5 * short["packets"] > 0, "the second loss ended with the first"
    assert "answers_again_ms" not in witness, "an answer after the leader froze was put down to the end of the witness"
    assert last["answers_again_ms"] < 3000 and last["proof"]
    began = time.monotonic()
    result, _ = play("09:29:55 kill the follower\n09:29:57 kill the leader, back after 1 s")
    assert result["word"] == runs.NOT_KNOWN and "never held the same log" in " ".join(result["why"]), result["why"]
    assert result["lost"] == 0 and result["faults"][1]["to"] == "nobody"
    assert not [w for w in result["why"] if "can not be read" in w], result["why"]
    return {"packets": [short["packets"], long["packets"]], "seconds_with_one_copy": round(time.monotonic() - began)}


def nothing():
    """A kill that hits somebody else, a freeze that does, and a loss that loses nothing. None may end in KEPT."""
    hit, lose, seen = runs.Machines.hit, runs.Follower.lose, {}
    bystanders = []

    def miss(_, __, sign):
        bystanders.append(subprocess.Popen(["sleep", "60"]))
        bystanders[-1].send_signal(sign)

    cases = {
        "kill": ("09:29:55 kill the leader, back after 1 s", "lives on"),
        "freeze": ("09:29:55 freeze the leader, for 300 ms", "nothing shows"),
        "lose": ("09:29:55 lose 50% of prices on line A, for 300 ms", "no packet was thrown away"),
    }
    try:
        for what, (text, why) in cases.items():
            runs.Machines.hit = miss
            runs.Follower.lose = lambda self, lines, _: lose(self, lines, 0)
            result, _ = play(text)
            assert result["word"] == runs.NOT_KNOWN and why in " ".join(result["why"]), (what, result["word"], result["why"])
            assert result["judge"]["word"] == runs.NOT_KNOWN, "the judge was told that it happened"
            seen[what] = result["why"][0]
    finally:
        runs.Machines.hit, runs.Follower.lose = hit, lose
        for p in bystanders:
            p.kill()
            p.wait()
    return seen


def asleep():
    """The player itself stands still for two seconds. Then the run says nothing about the exchange."""
    def nap():
        found = wait_for("the player", lambda: [p for p in processes() if "build/player " in p and folder in p])
        time.sleep(5)
        os.kill(int(found[0].split()[0]), signal.SIGSTOP)
        time.sleep(2)
        os.kill(int(found[0].split()[0]), signal.SIGCONT)

    with tempfile.TemporaryDirectory(prefix="flux-stage-") as folder:
        thread = threading.Thread(target=nap, daemon=True)  # If the day never begins, this must not keep the test alive.
        thread.start()
        result, _ = play("", keep=Path(folder) / "kept")
        thread.join()
    assert result["word"] == runs.NOT_KNOWN and "the player itself" in " ".join(result["why"]), result["why"]
    return {"why": result["why"][0]}


def stopped():
    """The leader and the witness die together. Trading has to stop, and nothing may be lost."""
    result, _ = play("09:29:56 kill the leader and the witness, back after 4 s")
    expect(runs.STOPPED, result)
    assert result["lost"] == 0
    assert len(result["faults"]) == 2 and all(n["proof"] for n in result["faults"])
    return {"longest_ms": round(result["judge"]["longest_stop_ns"] / runs.MS)}


def stuck():
    """The leader and the witness die and stay dead. Nobody is ever answered again, so the run has to end by itself."""
    began = time.monotonic()
    result, _ = play("09:29:56 kill the leader and the witness")
    assert result["word"] == runs.NOT_KNOWN and "nobody was answered for 10 s" in " ".join(result["why"]), result["why"]
    assert result["lost"] == 0
    return {"seconds": round(time.monotonic() - began)}


def slow():
    """More orders at once than the exchange can take. It may take as long as it needs, also after the last one was
    due, and then the runner says how fast the day really went and which program was busy. It used to break off.
    That shows only if the day goes on for longer after its last order was due than the runner is patient. How long
    that takes depends on the computer, so a day that was over too soon is played again with more orders."""
    healed, length, asked, patience = runs.HEALED, 600, 1000, 1  # A scenario can not ask for more than 1000.
    try:
        runs.HEALED = 0  # So a second of patience is left.
        with tempfile.TemporaryDirectory() as folder:
            # Ten minutes in 0.6 s, with 2.3 million orders, and then with more.
            for scale in (0.2, 0.4, 0.8):
                many = busy_open.busy_open(Path(folder) / f"many-{scale}", 3, to=length, stocks=300, standing=6000, scale=scale)
                result, said = play("", head=HEAD.replace("made-up, seed 3, 14 s", f"file {many.path}").replace("speed 1", f"speed {asked}"))
                speed, used, enough = result["speed"], result["used"], length / asked + patience
                # The runner may have more to say, such as that its own player was late with some orders. That is no reason to
                # stop here: the day was then still too short to show anything.
                assert "still waits" not in " ".join(result["why"]) and result["answered"] == result["judge"]["lines"], result["why"]
                assert result["lost"] == 0 and result["judge"]["word"] in (runs.KEPT, runs.STOPPED), result["judge"]
                if speed["seconds"] > enough:
                    break
    finally:
        runs.HEALED = healed
    assert speed["asked"] == asked and speed["seconds"] > enough, (length, speed, result["why"])
    assert abs(speed["reached"] - length / speed["seconds"]) < 0.1 * speed["reached"], speed  # It says how fast the day really went.
    need = float(said.split("may need ")[1].split()[0]) * 1000
    assert "reached" in said and need / 4 < used["disk_mb"] < need, f"{used['disk_mb']} MB, and {need} were worked out"
    busiest = max((p["busy_most"] or 0, name) for name, p in used["programs"].items())
    if sys.platform in ("darwin", "linux"):
        assert busiest[0] > 0.05 and all(p["memory_mb"] for n, p in used["programs"].items() if n.startswith("copy")), used
    return {"reached": speed["reached"], "of_a_day_of_s": length, "busiest": busiest[1]}


def bug():
    """An exchange that answers before the other copy has the order. After a double fault the machine that did
    so is asked to replace what it had told. It has to stop. And if it does not mind that either, the
    judge has to notice."""
    box = safe_bugs.plant(*safe_bugs.BUGS[0], "safe")
    stops = "asked to replace a released record"
    try:
        for program in ("pair", "player", "judge", "venue_client"):
            shutil.copy(BUILD / program, box / "build")

        def until(good):
            for seed in range(1, 6):
                result = runs.once(many_kills.plan("double", 6, seed), box / "build", say=lambda _: None)
                if good(result):
                    return seed, result
            raise AssertionError(f"five days with six double faults each, and it was not found: {result['why']}")

        alone, result = until(lambda r: r["word"] != runs.KEPT and stops in str(r["why"]))
        (mind,) = [b for b in safe_bugs.REAL if b[0] == "the program does not say what it had released"]
        safe_bugs.plant(*mind[:4], "safe", box=box)
        seed, result = until(lambda r: r["word"] == runs.BROKEN)
        return {"stopped_with_seed": alone, "seed": seed, "lost": result["lost"], "why": result["why"][0][:160]}
    finally:
        shutil.rmtree(box)


def disk():
    """Without room nothing starts, and a run stops when the room goes away."""
    free = runs.free
    try:
        with tempfile.TemporaryDirectory(prefix="flux-stage-") as folder:
            os.environ["TMPDIR"], before = folder, os.environ.get("TMPDIR")
            tempfile.tempdir = None
            runs.free = lambda _: runs.KEEP_FREE + 1000
            try:
                play("")
                raise AssertionError("it started without room")
            except runs.Refused as why:
                assert "2 GB" in str(why)
            asked = []
            runs.free = lambda _: asked.append(1) or (10**12 if len(asked) < 50 else 1000)
            result, _ = play("")
            assert result["word"] == runs.NOT_KNOWN and "filling up" in result["why"][0], result
            assert not os.listdir(folder), "something was left behind"
            os.environ.pop("TMPDIR") if before is None else os.environ.update(TMPDIR=before)
    finally:
        runs.free, tempfile.tempdir = free, None
    return {}


def processes():
    """Each as "pid group command"."""
    out = subprocess.run(["ps", "-A", "-ww", "-o", "pid=,pgid=,command="], capture_output=True, text=True, check=True)
    return out.stdout.splitlines()


def starts():
    """The page as `make day` starts it: it says where it is, answers there, and ends when asked to."""
    command = [sys.executable, ENGINE / "day/stage.py", "--port", "0", "--build", BUILD]
    p = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        said = p.stdout.readline()
        assert said.startswith("open http://127.0.0.1:"), said + p.stdout.read()
        with urllib.request.urlopen(said.split()[1], timeout=10) as page:
            assert page.status == 200 and b"<html" in page.read()
        p.send_signal(signal.SIGINT)
        assert p.wait(30) == 0, p.stdout.read()
    finally:
        p.kill()
        p.wait()
        p.stdout.close()
    return {}


def leaves():
    """Ctrl-C and kill -9 in the middle of a kill and a freeze, of the runner and of the page. Nothing is left."""
    text = HEAD + "09:29:53 freeze the follower, for 9 s\n50 ms later kill the leader, back after 9 s\n"
    seen = {}
    for program in ("run.py", "stage.py"):
        for sign in (signal.SIGINT, signal.SIGKILL):
            with tempfile.TemporaryDirectory(prefix="flux-stage-") as folder, tempfile.TemporaryDirectory() as other:
                (Path(other) / "s.txt").write_text(text)
                command = [sys.executable, ENGINE / "day" / program, Path(other) / "s.txt", "--build", BUILD]
                command += ["--port", "0"] if program == "stage.py" else []
                p = subprocess.Popen(
                    command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=os.environ | {"TMPDIR": folder}
                )
                try:
                    if program == "stage.py":
                        Visitor(int(p.stdout.readline().rsplit(":", 1)[1])).wait("the day", lambda s: s.get("clock"))
                    wait_for("the player", lambda: any("/player " in x for x in processes() if folder in x))
                    time.sleep(5)
                    group = {x.split()[1] for x in processes() if folder in x and x.split()[0] != str(p.pid)}
                    p.send_signal(sign)
                    code, began = p.wait(30), time.monotonic()
                    wanted = -9 if sign == signal.SIGKILL else 130 if program == "run.py" else 0
                    assert code == wanted, f"{program} ended with {code}: {p.stdout.read()}"
                    left = lambda: [x for x in processes() if folder in x or x.split()[1] in group] + os.listdir(folder)  # noqa: E731
                    wait_for(f"nothing to be left of {program}", lambda: not left(), 10)
                    seen[f"{program} {sign.name}"] = round(time.monotonic() - began, 1)
                finally:
                    p.kill()
                    p.wait()
                    p.stdout.close()
    seen |= early_and_late()
    return seen


def early_and_late():
    """kill -9 before anything runs, while the day is written, and after all has run, while the judge works."""
    seen = {}
    with tempfile.TemporaryDirectory() as other:
        slow = Path(other) / "build"
        slow.mkdir()
        for program in ("safe", "pair", "player", "venue_client"):
            (slow / program).symlink_to(BUILD / program)
        (slow / "judge").write_text('#!/bin/sh\n# A judge with much to read.\nsleep 20 # $*\n')
        (slow / "judge").chmod(0o755)
        for what, length, there in (("the day is written", "600 s", "/tape"), ("the judge works", "14 s", "build/judge")):
            with tempfile.TemporaryDirectory(prefix="flux-stage-") as folder:
                (Path(other) / "s.txt").write_text(HEAD.replace("14 s", length))
                command = [sys.executable, ENGINE / "day/run.py", Path(other) / "s.txt", "--build", slow]
                p = subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=os.environ | {"TMPDIR": folder})
                began = lambda: any(Path(folder).glob("*/tape")) if there == "/tape" else any(there in x for x in processes() if folder in x)  # noqa: B023, E731
                try:
                    wait_for(what, began, 60)
                    p.kill()
                    p.wait()
                    began = time.monotonic()
                    wait_for(f"nothing to be left when {what}", lambda: not [x for x in processes() if folder in x] + os.listdir(folder), 10)  # noqa: B023
                    seen[what] = round(time.monotonic() - began, 1)
                finally:
                    p.kill()
                    p.wait()
    return seen


def wait_for(what, test, seconds=30):
    end = time.monotonic() + seconds
    while not (found := test()):
        assert time.monotonic() < end, f"timed out waiting for {what}"
        time.sleep(0.05)
    return found


class Visitor:
    """Reads the page's stream, and presses buttons as the page does."""

    def __init__(self, port):
        self.port, self.states, self.over = port, [], False
        self.link = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
        self.link.request("GET", "/live")
        self.stream = self.link.getresponse()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        with contextlib.suppress(Exception):
            for line in self.stream:
                if line.startswith(b"data: "):
                    self.states.append(json.loads(line[6:]))

    def wait(self, what, test, seconds=60):
        return wait_for(what, lambda: self.states and test(self.states[-1]) and self.states[-1], seconds)

    def press(self, what, to="", **headers):
        link = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        link.request("POST", "/break", json.dumps({"what": what, "to": to}), {"Content-Type": "application/json"} | headers)
        reply = link.getresponse()
        return reply.status, json.loads(reply.read())


def load_stage():
    """demo/ has a stage.py too, so this one gets another name."""
    spec = importlib.util.spec_from_file_location("day_stage_page", ENGINE / "day/stage.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def page():
    """What the page says: a dash until something was checked, and green only for what was checked after the last fault."""
    stage = load_stage()
    server = stage.serve(0, BUILD, scenario.parse(HEAD.replace("14 s", "24 s")), planned=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        v = Visitor(server.server_port)
        v.wait("the day to begin", lambda s: s.get("clock"))
        assert v.press("kill", Origin="http://example.com")[0] == 403
        assert v.press("format the disk")[0] == 400
        first = v.wait("the first check", lambda s: s.get("checked"))
        for s in v.states[: v.states.index(first)]:
            assert "checked" not in s and "stops" not in s, "a number was shown before the judge had looked"
        green = lambda s: all(s.get(k, {}).get("sure") == "good" for k in ("lost", "checked"))  # noqa: E731
        v.wait("green", green)
        code, said = v.press("double")
        assert code == 200, said
        pressed = len(v.states)
        code, said = v.press("kill")
        assert code == 409 and "recovering" in said["error"], said
        v.wait("green again", lambda s: len(v.states) > pressed and len(s["faults"]) == 2 and green(s))
        turned = [s for s in v.states[pressed:] if s.get("faults")]
        assert turned[0]["checked"]["sure"] != "good" and turned[0]["lost"]["sure"] != "good", "green right after a fault"
        away = [s for s in turned if "dead" in s["parts"]]
        assert away and all(s["checked"]["sure"] != "good" for s in away), "green for both logs while one copy was dead"
        gone = [s for s in away if (s["silent_ms"] or 0) < 100 and s["checked"]["upto"] > s["faults"][0]["clock"]]
        assert gone and all("logs" in s["checked"]["behind"] for s in gone), "both logs, it says, while one copy was dead"
        part = [s for s in away if s["checked"]["sure"] == "part"]
        # Shown are whole seconds. So at first both can be the same one, and it must show once the copy is away for longer.
        reach = [(s["checked"]["behind"].get("logs", "~"), s["checked"]["upto"], s["faults"][0]["clock"][:8]) for s in part]
        assert part and all(logs <= min(upto, died) for logs, upto, died in reach[1:]) and reach[-1][0] < reach[-1][1], f"it does not say how far the logs were compared: {reach}"
        dark = [s for s in turned if "dead" in s["parts"] and (s["silent_ms"] or 0) > 150]
        assert dark and all(s["lost"]["sure"] != "good" for s in dark), "green while nobody was answered"
        end = v.wait("the end", lambda s: s["phase"] in ("over", "failed"), 90)
        expect(runs.KEPT, end["verdict"])
        marks = [m["what"] for m in end["bars"]["marks"]]
        assert marks == ["freeze", "kill", "again"] and 0 in end["bars"]["counts"], end["bars"]
        file = end["scenario"]
        assert "09:29:5" in file and "50 ms later" in file and len(scenario.parse(file).faults) == 2, file
        assert v.press("kill")[0] == 409
        stale = [s for s in v.states if s["phase"] == "judging" and "good" in (s["lost"]["sure"], s["checked"]["sure"], s["stops"]["sure"])]
        assert not stale, "green when nobody looked any more"
        calm = [s["checked"]["behind"] for s in v.states[:pressed] if s.get("checked")]
        assert sum(map(bool, calm)) < len(calm) / 5, f"before any fault it called something behind {sum(map(bool, calm))} times of {len(calm)}"
        assert v.press("again", "same")[0] == 200
        code, said = v.press("again", "new")
        assert code == 409, "another window took the day away from the first one"
        v.wait("the same day again", lambda s: s["phase"] == "playing" and s.get("scenario") == file)
        return {"states": len(v.states), "longest_ms": end["verdict"]["longest_ms"]}
    finally:
        server.stage.close()
        server.shutdown()
        server.server_close()


def fails():
    """A program of the day itself breaks, so there is no verdict. The last numbers must not stay green."""
    stage = load_stage()
    server = stage.serve(0, BUILD, scenario.parse(HEAD), planned=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        v = Visitor(server.server_port)
        v.wait("green", lambda s: all(s.get(k, {}).get("sure") == "good" for k in ("lost", "checked", "stops")))
        server.stage.run.followers[0].p.kill()
        end = v.wait("the end", lambda s: s["phase"] == "failed")
        assert end["verdict"]["word"] == runs.NOT_KNOWN and "a price follower ended" in end["verdict"]["why"][0], end["verdict"]
        assert "good" not in [end[k]["sure"] for k in ("lost", "checked", "stops")], "green after a day without a verdict"
        return {}
    finally:
        server.stage.close()
        server.shutdown()
        server.server_close()


def nobody():
    """Leader and witness dead, again and again. The last confirmed order is then in no log that can be read, for
    seconds. The page must not call it lost, and must not be green either. The last word is that of a day that stood still."""
    stage = load_stage()
    times = ("09:29:54", "09:30:00", "09:30:06")
    faults = "".join(f"{t} kill the leader and the witness, back after 2 s\n" for t in times)
    plan = scenario.parse(HEAD.replace("14 s", "28 s").replace("for 3 s", "for 1 s") + faults)
    server = stage.serve(0, BUILD, plan, planned=False)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        v = Visitor(server.server_port)
        end = v.wait("the end", lambda s: s["phase"] in ("over", "failed"), 120)
        expect(runs.STOPPED, end["verdict"])
        assert not (said := [s["broken"] for s in v.states if s.get("broken")]), f"a mistake was shown that was none: {said[0]}"
        still = [s for s in v.states if s["phase"] == "playing" and (s.get("silent_ms") or 0) > 1000]
        assert len(still) > 5, "it never saw the exchange stand still"
        for s in still:
            assert s["lost"]["sure"] != "good" and s["checked"]["sure"] != "good", ("green while nobody was answered", s)
        return {"longest_ms": end["verdict"]["longest_ms"], "looked": len(still)}
    finally:
        server.stage.close()
        server.shutdown()
        server.server_close()


def tells():
    """When may a number be green? And a lost order is counted."""
    sure = load_stage().Stage.sure

    class FakeRun:
        phase = "playing"

        class machines:  # noqa: N801
            quiet = 200 * runs.MS

    kill = {"what": "kill", "begin": 100 * SECOND, "end": None}
    lose = {"what": "lose", "begin": 100 * SECOND, "end": 105 * SECOND}
    at = lambda s, done, now: sure(FakeRun, done, int(s * SECOND), int(now * SECOND))  # noqa: E731
    assert at(99.9, [], 101) == "good" and at(99.9, [], 105) == "old"
    assert at(99.9, [kill], 101) == "before" and at(100.1, [kill], 101) == "before" and at(100.3, [kill], 101) == "good"
    assert at(104, [lose], 106) == "before" and at(105.1, [lose], 106) == "good"
    FakeRun.phase = "ending"
    assert at(99.9, [], 101) == "old"
    pressed_twice(), looked_twice()
    assert notes.lost({1: 10, 2: 5}, {1: 7, 2: 9}) == 3 and notes.lost({1: 10}, {}) == 10
    return {}


def pressed_twice():
    """Two windows press "lose prices" before the first loss has begun. The second one is refused."""
    module, pressed = load_stage(), []
    stage = object.__new__(module.Stage)
    stage.lock, stage.presses, stage.losing_until = threading.RLock(), 0, 0
    breaker = types.SimpleNamespace(done=[], waiting=0, open=[])
    tape = types.SimpleNamespace(last=0)
    stage.run = types.SimpleNamespace(
        phase="playing", breaker=breaker, tape=tape, due=lambda _: runs.now_ns() + 60 * SECOND, press=lambda *group: pressed.append(group)
    )
    stage.press("lose", "A")
    try:
        stage.press("lose", "A")
        raise AssertionError("prices were lost twice at the same time")
    except module.Refused:
        assert len(pressed) == 1


def looked_twice():
    """What the judge calls broken in the middle of a day counts if it says so twice, under one leader."""
    look = object.__new__(load_stage().Look)
    now = {}
    machines = types.SimpleNamespace(leader=lambda: now["leader"], alive=lambda _: True)
    look.run = types.SimpleNamespace(machines=machines, ask_judge=lambda _: ({"word": runs.BROKEN, "why": now["why"]}, ""))
    look.heard = types.SimpleNamespace(when=[1])
    for shown, *said in (
        (True, (0, "row 5"), (0, "row 5")),
        (False, (0, "row 5"), (0, "row 9")),
        (False, (0, "row 5"), (None, ""), (0, "row 5")),  # It died and began again, or another one did.
        (False, (0, "row 5"), (1, "row 5")),
    ):
        look.suspect = look.broken = None
        for leader, why in said:
            now |= {"leader": leader, "why": why}
            look.ask_judge()
        assert bool(look.broken) == shown, said


TESTS = {t.__name__: t for t in (words, tells, day, crowded, whole_day, misfit, wide, twice, mixed, nothing, asleep, stopped, stuck, slow, bug, disk, starts, leaves, page, fails, nobody)}
SHORT = ("words", "tells", "day", "crowded", "whole_day", "misfit", "wide", "nothing", "slow", "bug", "starts", "twice", "mixed", "page", "fails")

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--short", action="store_true", help=f"only {', '.join(SHORT)}")
    options = parser.parse_args()
    failed = False
    for name in options.tests or (SHORT if options.short else TESTS):
        began, late = time.monotonic(), []
        try:
            while True:
                try:
                    result = {"passed": True, **TESTS[name]()}
                    break
                except Busy as why:
                    late.append(str(why))
                    if len(late) == 3:
                        raise
        except Exception as error:
            failed, result = True, {"passed": False, "why": f"{type(error).__name__}: {error}"}
        print(json.dumps({"test": name, "seconds": round(time.monotonic() - began), **result, **({"too_slow": late} if late else {})}), flush=True)
    sys.exit(failed)
