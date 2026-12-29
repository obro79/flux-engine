"""Destroys machines of the exchange that runs on two, while traders trade at full speed.

    python3 tests/safe.py                       every test
    python3 tests/safe.py kill --kills 100      the ones you name
    python3 tests/safe.py --store memory        the same without disk syncs
    python3 tests/safe.py chaos --small         with machines that keep little, so they forget all the time
    python3 tests/safe.py speed --rounds 5      against the exchange on one machine, in turn

Three traders and a price follower stand outside. They are written from the message
layout alone (see venue.py) and share no code with the C++ ones. What they check:
  each report a trader was told is in the final log, with the same number and content;
  each command is in the final log once, as it was sent;
  both machines end with the same log, and a change of prices has one number and one
  content, whichever machine sent it, before and after any takeover;
  an old leader does not call its prices fresh once another one leads.
The two machines are really this one computer.
"""

import argparse
import concurrent.futures
import contextlib
import ctypes
import json
import random
import re
import resource
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

import pair
import reference
import venue
from safe_rig import CONT, KILL, STOP, Archive, Rig, Trader

GATE, OUTSIDE = 8, 0x3245  # What nasdaq_gate says first, and what marks its commands (match.hpp).


def now():
    """Taken before anything is broken: a large program takes longer to die than the other one to take over."""
    return time.monotonic(), set(Trader.heard)


def first_answer(rig, before, seconds=20):
    """How long after that moment a trader heard of something that a new leader did."""
    since, sessions = before

    def new():
        rig.look()
        return set(Trader.heard) - sessions

    rig.wait("an answer from a new leader", new, seconds)
    return (Trader.heard[min(new())] - since) * 1000


def manners(rig):
    """The leader lets a new program in on its first connection, and answers about prices. The
    other machine does not answer, says no to a trader at once, and hangs up."""
    i = rig.led()
    s = venue.call(rig.ports[i])
    s.sendall(venue.command(venue.LOGIN, 0, 77, program=5))
    assert venue.hear(s).what == venue.WELCOME
    assert rig.follower.asked_of([rig.repair[i]]), "the leader does not answer about prices"
    # Somebody who says he is nasdaq_gate is told each time that something new is in the log. Without that the gateway
    # only looks now and then, and every answer is a little later.
    s = venue.call(rig.ports[i])
    s.sendall(venue.COMMAND.pack(0, 1, 0, 0, 0, 0, 0, GATE, 0, 0, OUTSIDE))
    assert venue.hear(s).what == venue.WELCOME
    s.settimeout(2)
    try:
        told = [venue.hear(s).what for _ in range(3)]
    except TimeoutError:
        told = []
    assert told == [venue.WELCOME] * 3, f"the gateway is not told that something is in the log: {told}"
    s.close()
    i = 1 - i
    s = venue.call(rig.ports[i])
    s.settimeout(2)  # It closes silent connections after five.
    s.sendall(venue.command(venue.LOGIN, 0, 77))
    assert venue.hear(s).why == venue.NOT_LOGGED_IN and venue.gone(s)
    before = rig.follower.asked_of([rig.repair[i]])
    assert before is None, f"the machine that follows answered a question about prices: {before}"


def kill(rig, rnd, times=100):
    """kill -9 the whole leading machine, again and again. Every fifth time more is lost than the program.
    Without syncs a quiet computer writes up to a million records for each kill, so 10 at a time are enough."""
    rig.trade(rnd)
    gaps = []
    for n in range(1, times + 1):
        rig.rest(rnd.uniform(0.05, 0.6))
        old = rig.led_agreed()
        before = now()
        rig.signal(old, KILL)
        gaps.append(first_answer(rig, before))
        rig.rest(rnd.uniform(0, 0.3))
        rig.start(old, *(rig.lose(old, rnd) if n % 5 == 0 else []))
        rig.whole()
    return {"kills": times, "machines_lost": times // 5, "first_answer_ms": pair.summary(gaps), **rig.finish()}


def stocks(rig, rnd, times=5):
    """10,000 stocks. The leader dies again and again, at times with its disk. At the end the books of all stocks
    are the same on both machines, for the C++ follower, and in Python."""
    rig.trade(rnd, stocks=range(1, 10_001), load_stocks=10_000, most=5000)
    for n in range(times):
        rig.rest(rnd.uniform(0.3, 1))
        old, before = rig.led_agreed(), now()
        rig.signal(old, KILL)
        first_answer(rig, before)
        rig.rest(rnd.uniform(0, 0.3))
        rig.start(old, *(rig.lose(old, rnd) if n % 2 else []))
        rig.whole()
    result = rig.finish(by_reference=True)
    assert result["stocks_with_orders"] > 5000, result
    return {"kills": times, **result}


def version_1(rig, rnd):
    """Both machines are started again with journals from before there were stocks. They say so and stop, and do
    not go on as if the old commands meant something else."""
    said = lambda i: (rig.dir / f"stderr{i}").read_text()  # noqa: E731
    rig.trade(rnd, 1)
    rig.rest(0.5)
    for i in range(3):
        rig.signal(i, signal.SIGTERM)
    for i in range(3):
        assert rig.up[i].wait(20) == 0, rig.log()
    for i in range(2):
        path = rig.dir / str(i) / "journal"
        old, at, made = path.read_bytes(), 0, bytearray()
        while at < len(old):  # Each piece: its size, its checksum, what it is, and the bytes.
            size, _, what = struct.unpack_from("<IIQ", old, at)
            body = old[at + 16 : at + 16 + size]
            if size == 24 + 48 + venue.COMMAND.size:  # A record: two heads and a command.
                body = body[:-48] + venue.old_command(body[-48:])
            made += struct.pack("<IIQ", size, zlib.crc32(body, zlib.crc32(what.to_bytes(8, "little"))), what) + body
            at += 16 + size
        path.write_bytes(made)
        rig.start(i)
        assert rig.up[i].wait(10) == 1 and "this log is from before there were stocks" in said(i), rig.log()
        assert path.read_bytes() == made, "it changed a journal that it can not read"
    # Without syncs, and the computer was restarted. Such a journal is put aside and a blank one begun, so
    # nobody would ever read it. The released log says it as well.
    rig.store = "memory"
    for i in range(2):
        folder = rig.dir / str(i)
        records = [reference.record(venue.old_command(r[-1]), *r[:7]) for r in reference.records(folder, "R")]
        for f in folder.glob("R-*.log"):
            f.unlink()
        (folder / "R-00000001.log").write_bytes(b"".join(records) + bytes(1 << 20))
        (folder / "not-synced").write_text("1")
        rig.computer_restarted(i)
        everything = lambda: {f.name: f.read_bytes() for f in folder.iterdir() if f.is_file() and f.name != "boot"}  # noqa: E731, B023
        before = everything()
        rig.errors[i].truncate(0)
        rig.start(i)
        assert rig.up[i].wait(10) == 1 and "this log is from before there were stocks" in said(i), rig.log()
        assert everything() == before, "it changed what it can not read"
    return {"journal_bytes": len(made)}


def login(rig, who, program, has=0, session=0, patience=0.05):
    """A connection to the machine that leads. Like TraderNode, it hangs up after 50 ms and tries the other."""
    end = time.monotonic() + 10
    while time.monotonic() < end:
        for port in rig.ports:
            try:
                s = socket.create_connection(("127.0.0.1", port), patience)
                s.settimeout(patience)
                s.sendall(venue.command(venue.LOGIN, has, who, target=session, program=program))
                if venue.hear(s).what == venue.WELCOME:
                    return s
            except (OSError, AssertionError):
                pass
            time.sleep(0.01)
    raise AssertionError(f"trader {who} was not let in")


def crowd(rig, rnd, traders=200):
    """The leader dies, and 200 traders want to be let in by the other one. None of them waits for long."""
    rig.trade(rnd)
    everybody = range(20, 20 + traders)

    def come(who):
        login(rig, who, 1000 + who).close()
        return time.monotonic()

    with concurrent.futures.ThreadPoolExecutor(traders) as threads:
        list(threads.map(come, everybody))
        rig.rest(0.3)
        old, killed = rig.led_agreed(), time.monotonic()  # Before, because dying takes a while too.
        rig.signal(old, KILL)
        waited = sorted((t - killed) * 1000 for t in threads.map(come, everybody))
    assert waited[-1] < 3000, f"the first trader was let in after {waited[0]:.0f} ms, the last after {waited[-1]:.0f}"
    return {"traders": traders, "first_in_ms": round(waited[0]), "last_in_ms": round(waited[-1]), **rig.finish()}


def full(rig, rnd):
    """The log is full, so no orders are taken. Reports of old ones are still handed over, by a new leader too."""
    rig.trade(rnd, 1)
    rig.wait("the log to be full", lambda: "does not fit in memory" in rig.log())
    for p in rig.loads:
        p.kill()
    for t in rig.crowd:
        t.count = 0
        t.join(10)

    def missed_ten(t):
        s = login(rig, t.who, t.program, len(t.told) - 10, t.told[-11].session)
        assert [venue.hear(s) for _ in range(10)] == t.told[-10:], "it was sent other reports than before"

    for _ in range(2):
        old = rig.led()
        for t in rig.crowd:
            missed_ten(t)
        rig.signal(old, KILL)
        rig.wait("a takeover", lambda old=old: rig.leader() == 1 - old)
        for t in rig.crowd:
            missed_ten(t)
        rig.start(old)
        rig.whole()
    return {"takeovers_when_full": 2}


def narrow(rig, rnd):
    """The memory for the log is full long before a file of the log is. The exchange once stood still for good
    then: no room without a snapshot, no snapshot before the file is full, no full file without orders."""
    rig.trade(rnd)
    count = lambda: sum(len(t.told) for t in rig.crowd)  # noqa: E731
    for _ in range(10):
        before = count()
        rig.rest(1)
        assert count() > before, "nobody got an answer for a second"
    newest = [max((int(p.stem[2:]) for p in (rig.dir / str(i)).glob("R-*.snapshot")), default=0) for i in range(2)]
    assert min(newest) > 0, "a machine took no snapshot"
    rig.signal(rig.led_agreed(), KILL)  # And both can start with what they have.
    rig.rest(1)
    before = count()
    rig.heal()
    rig.wait("an answer while the other machine comes back", lambda: count() > before)
    # The leader holds at most 28 MB for the other one, and our three traders alone fill that in some seconds. A
    # computer that takes as long to read a snapshot needs the next one then, again and again (DESIGN.md, weak
    # places). That is not the question here, so now everybody comes to an end.
    while rig.loads:
        rig.loads[-1].kill()
        rig.loads.pop().wait()
    for t in rig.crowd:
        t.count = len(t.asked) + 200
    return rig.finish()


def disk_full(rig, rnd):
    """The disk of the machine that leads gets full while everybody trades. What this checks:
      it stops, and its last words are that it could not write its journal;
      it does not say so before that, or stop with anything half done: the other one, which had all of it,
      leads and answers, and no trader was told anything that is not in the final log;
      once there is room it comes back, and both end with the same log.

    The small disk has room for the first 16 MB of journal. That is about a second of orders. So the orders begin only
    when the small one leads and the other one has all that it has. Before, they went on through both restarts, and
    without syncs the disk was often full before the two agreed. Then nobody could take over, and rightly so."""
    small = 1 - rig.led_agreed()
    rig.signal(small, KILL)
    # As much as --file-mb. A file of the released log is as large as that, and a part of the journal a little larger.
    # The tail of the journal is there from the start, so it has to fit in that too.
    rig.start(small, "--tail-mb", 8, room=16 << 20)
    rig.whole()
    rig.signal(1 - small, KILL)
    rig.wait("the small one to lead", lambda: rig.leader() == small)
    rig.start(1 - small)
    rig.whole()
    assert rig.leader() == small and rig.up[small].poll() is None, f"the small one does not lead, so this is another story: {rig.log()}"
    rig.trade(rnd)
    rig.wait("the disk to be full", lambda: rig.up[small].poll() is not None, 60)
    before = now()
    role = rig.roles()[small][1]
    assert role.startswith("leading") and "both copies agree" in role, f"it did not lead with the other one at its side when its disk was full: {role}"
    said = (rig.dir / f"stderr{small}").read_text().splitlines()[-1]
    assert rig.up[small].returncode == 1 and "write journal" in said, f"it does not say why it stopped: {said}"
    ms = first_answer(rig, before)
    rig.rest(0.5)
    rig.start(small)
    rig.whole()
    return {"it_said": said, "back_after_ms": round(ms), **rig.finish()}


def lied(rig, rnd):
    """One machine's disk confirmed more than it kept, and that one then leads alone. Nothing can bring back what
    it lacks. But the other machine still has it when it returns. It must stop and say so, and not take new
    orders under the numbers of old ones: the two would then send different prices."""
    count = {}

    def trade(who, orders):
        s = login(rig, who, who, patience=1)
        for n in range(1, orders + 1):
            s.sendall(venue.command(venue.LIMIT, n, who, price=1000 * who + n, stock=1 + n * 997 % 10_000, program=who))
            assert venue.hear(s).what == venue.ACCEPTED
        count[who] = orders

    b = 1 - rig.led_agreed()
    trade(4, 10)
    rig.whole()
    rig.signal(b, KILL)
    # Without syncs the end of the journal is in its tail, so both files make up what this disk had.
    kept = {f: f.read_bytes() for f in (rig.dir / str(b)).glob("journal*") if f.is_file()}
    rig.start(b)
    rig.whole()
    trade(5, 50)
    rig.whole()
    for i in (b, 1 - b):
        rig.signal(i, KILL)
    before = list(reference.records(rig.dir / str(1 - b), "R"))
    assert len(before) >= sum(count.values()), "the log lacks orders that were answered"
    for file, old in kept.items():
        file.write_bytes(old)
    rig.start(b)
    rig.wait("the machine that forgot to lead", lambda: rig.leader() == b)
    trade(6, 100)
    for _ in range(2):  # Whoever starts it again gets the same answer.
        rig.start(1 - b)
        assert rig.up[1 - b].wait(20) == 1, "the other machine goes on"
        said = (rig.dir / f"stderr{1 - b}").read_text().splitlines()[-1]
        assert "asked to replace a released record" in said, f"it does not say why it stopped: {said}"
        assert list(reference.records(rig.dir / str(1 - b), "R")) == before, "its released log was changed"
    trade(7, 10)
    return {"it_said": said, "lost_with_the_disk": count[5]}


def wild(rig, rnd):
    """One trader's program has gone wild. It sends orders and cancels as fast as it can, 50,000 at a time.
    The others go on trading, also when the leader dies in the middle of that."""
    rig.trade(rnd)
    rig.rest(0.5)
    command = [rig.build / "venue_client", "--role", "load", "--trader", 19, "--seed", 9, "--window", 50_000, "--stocks", 10_000]
    command += ["--count", 10**9, "--most", 200_000, *rig.client_ports()]
    rig.loads.append(subprocess.Popen([str(x) for x in command], stderr=rig.errors[3]))

    def longest_wait(seconds):
        """Of the three traders, the longest time without an answer."""
        end, had = time.monotonic() + seconds, [t.answered for t in rig.crowd]
        since, worst = [time.monotonic()] * 3, 0
        while time.monotonic() < end:
            rig.rest(0.005)
            for i, t in enumerate(rig.crowd):
                worst = max(worst, time.monotonic() - since[i])
                if t.answered != had[i]:
                    had[i], since[i] = t.answered, time.monotonic()
        return round(worst * 1000)

    waited = longest_wait(2)
    old, before = rig.led_agreed(), now()
    rig.signal(old, KILL)
    ms = first_answer(rig, before)
    rig.start(old)
    after = longest_wait(1)
    assert max(waited, after) < 1000, f"one wild trader stops all the others: they waited {waited} and {after} ms"
    facts = rig.finish()
    log = venue.COMMAND.iter_unpack((rig.dir / "truth0/truth.commands").read_bytes())
    facts["of_the_wild_one"] = sum(c[6] == 19 for c in log)
    assert facts["of_the_wild_one"] > facts["commands"] / 4, f"that was not wild: {facts}"
    return {"others_waited_ms": waited, "back_after_ms": round(ms), "then_waited_ms": after, **facts}


def synced(rig, rnd):
    """What was synced is never thrown away as if it had not been. The pair used --store memory before, and
    then somebody starts a second program with that by mistake. After that both computers restart. And before
    the journal counts as synced, everything is: the snapshots it names and its older parts too."""
    # Written by slow_sync.h. macOS may call a log file by the other name that our archive gave it.
    if sys.platform == "darwin":  # The note that this journal is not synced has to be safer than the journal. If a power
        # cut took the note alone, the machine would trust a journal without its end.
        bare = [i for i in range(2) if not (rig.dir / str(i) / "not-synced.new.synced").exists()]
        assert not bare, f"the note 'not-synced' was not forced through the drive's cache on machines {bare}"
    names = lambda f: (f, rig.archive.dir / f"{f.stem}.{f.stat().st_ino}")  # noqa: E731
    forced = lambda f: any(n.with_name(n.name + ".synced").exists() for n in old[f])  # noqa: E731
    files = lambda: [f for i in range(2) for f in (rig.dir / str(i)).iterdir() if re.fullmatch(r"journal(-\d+)?|R-\d+\.(log|snapshot)", f.name)]  # noqa: E731
    rig.trade(rnd)
    rig.rest(0.5)
    for i in range(3):
        rig.signal(i, signal.SIGTERM)
    for i in range(3):
        assert rig.up[i].wait(20) == 0, rig.log()
    # The names as they are now. The next start makes the spare files anew, and then the number is another one.
    old = {f: names(f) for f in files()}
    kinds = {f.name.split("-")[0] + f.suffix for f in old}
    assert kinds == {"journal", "R.log", "R.snapshot"} and len(old) > 10, f"too little to look at: {kinds}, {len(old)} files"
    if sys.platform == "darwin":  # On Linux a sync always empties the drive's cache.
        assert not any(map(forced, old)), "without a promise about a power cut, the drive had to empty its cache"
    rig.store, before = "disk", now()
    for i in range(3):
        rig.start(i)
    first_answer(rig, before)
    left = [f.name for f in old if f.exists() and not forced(f)]
    assert not left, f"counts as synced, and never was: {left}"
    rig.whole()
    rig.store = "memory"
    for i in range(2):
        second = subprocess.run(rig.command(i), capture_output=True, text=True, timeout=10)
        assert second.returncode == 1, "two programs run in one folder"
    rig.store = "disk"
    rig.rest(0.3)
    for i in range(3):
        rig.signal(i, KILL)
    before = now()
    for i in range(3):
        rig.computer_restarted(i)
        rig.start(i)
    first_answer(rig, before)
    return rig.finish()


def stuck(rig, rnd, times=3):
    """Without syncs, and the disk under both machines takes nothing for more than a second. Nobody is promised anything
    about the disk then, so trading goes on, and nobody takes over. And if both programs are killed in the middle of that,
    all that was told is still there. See stuck_disk.h."""
    rig.trade(rnd)
    flag, answered = rig.dir / "stuck", lambda: sum(t.answered for t in rig.crowd)
    pauses = []
    for n in range(times):
        rig.whole()
        rig.rest(rnd.uniform(0.5, 1))
        flag.touch()
        leader, began, last, count, longest = rig.leader(), time.monotonic(), time.monotonic(), answered(), 0
        while time.monotonic() < began + 1.2:
            time.sleep(0.005)
            if (more := answered()) > count or time.monotonic() > began + 1.2:
                longest, last, count = max(longest, time.monotonic() - last), time.monotonic(), more
        pauses.append(round(longest * 1000))
        assert rig.leader() == leader, f"machine {leader} lost the lead because the disk was slow, after pauses of {pauses} ms"
        if n + 1 == times:
            for i in range(2):
                rig.signal(i, KILL)
        flag.unlink()
        rig.look()
    before = now()
    for i in range(2):
        rig.start(i)
    first_answer(rig, before)
    # Without the tail of the journal each of them is as long as the disk was stuck.
    assert max(pauses) < 500, f"trading stood still for {pauses} ms while the disk did"
    return {"longest_pauses_ms": pauses, **rig.finish()}


def stuck_files(rig, rnd):
    """The same, and meanwhile the released log goes on from file to file, as it does in a second of a busy day."""
    return stuck(rig, rnd)


def second(rig, rnd):
    """Without syncs, and somebody starts `pair` in the folder of a machine that runs. By then its journal has more than
    one part. The second program is refused and changes nothing, also if it calls the disk a new one. The machine
    goes on, and after a kill it still has all that it told anybody. And the other way round: `safe` without syncs is started
    where `pair` runs, and must not even note there that the journal is not synced."""
    rig.trade(rnd)
    i = rig.led_agreed()
    folder = rig.dir / str(i)
    rig.wait("another part of its journal", lambda: pair.newest_journal(folder).name != "journal")
    tail, ports = (folder / "journal-tail").stat().st_ino, venue.free_ports(3)
    at = ["--listen", f"127.0.0.1:{ports[i]}", "--peers", ",".join(f"127.0.0.1:{p}" for p in ports)]
    for more in ([], ["--rejoin", "yes"]):
        try:
            other = subprocess.run([rig.build / "pair", "--id", str(i), "--dir", folder, *at, *more], capture_output=True, text=True, timeout=5)
        except subprocess.TimeoutExpired as e:
            raise AssertionError(f"two programs run in one folder: {e.stderr}") from None
        assert other.returncode == 1 and "another program has" in other.stderr, f"it does not say why it stopped: {other.stderr}"
    assert (folder / "journal-tail").stat().st_ino == tail, "it deleted the tail of the journal of the other program"
    rig.rest(0.5)
    before = now()
    rig.signal(i, KILL)
    first_answer(rig, before)
    rig.start(i)
    rig.whole()
    alone = rig.dir / "alone"
    runs = subprocess.Popen([rig.build / "pair", "--id", "0", "--dir", alone, "--new", "yes", *at], stderr=rig.errors[3])
    try:
        rig.wait("`pair` to start", lambda: any(alone.glob("R-*.log")))
        there = {p.name for p in alone.iterdir()}
        third = subprocess.run([rig.build / "safe", "--id", "0", "--dir", alone, "--store", "memory", *at], capture_output=True, text=True, timeout=5)
        assert third.returncode == 1 and "another program has" in third.stderr, f"it does not say why it stopped: {third.stderr}"
        new = {p.name for p in alone.iterdir()} - there
        assert not any("not-synced" in name or name.startswith("journal") for name in new), f"it was refused too late, after it had made {new}"
    finally:
        runs.kill()
        runs.wait()
    shutil.rmtree(alone)
    return {"it_said": other.stderr.strip(), **rig.finish()}


def swapped(rig, rnd):
    """Somebody mixes up the two folders. The machines refuse, and do not go on with the older log."""
    rig.trade(rnd)
    rig.rest(0.3)
    rig.signal(1 - rig.led(), KILL)
    rig.rest(1)  # What is told now is in one folder only.
    for i in (rig.led(), 2):
        rig.signal(i, KILL)

    def swap():
        a, b, c = (rig.dir / name for name in ("0", "1", "between"))
        a.rename(c), b.rename(a), c.rename(b)

    swap()
    for i in range(2):
        rig.start(i)
        assert rig.up[i].wait(10) == 1 and f"journal of node {1 - i}" in rig.log(), rig.log()
    swap()
    before = now()
    for i in range(3):
        rig.start(i)
    first_answer(rig, before)
    return rig.finish()


def freeze(rig, rnd, times=10):
    """Freeze the leader, and wake it when another one leads."""
    rig.trade(rnd)
    for _ in range(times):
        rig.rest(rnd.uniform(0.1, 0.6))
        old = rig.led_agreed()
        before = now()
        rig.signal(old, STOP)
        first_answer(rig, before)
        rig.rest(rnd.uniform(0, 0.6))
        rig.signal(old, CONT)
        rig.whole()
    # It knows, and says so. Or nobody could tell afterwards why the first answer took so long.
    said = len(rig.stalls())
    assert said >= times, f"frozen {times} times, but it says so {said} times"
    return {"frozen": times, **rig.finish()}


def slow_back(rig, rnd, times=6):
    """A machine comes back under full load, and its computer gives it no time for seconds, again and again. Each
    time the leader thinks that it is gone and goes on alone. What it has it keeps, so once it is
    left alone it catches up, and does not begin anew each time."""
    rig.trade(rnd)
    rig.rest(1)
    old = rig.led_agreed()
    rig.signal(old, KILL)
    rig.rest(3)
    rig.start(old)
    for _ in range(times):
        rig.rest(rnd.uniform(0.1, 0.4))
        rig.signal(old, STOP)
        rig.rest(rnd.uniform(1, 3))
        rig.signal(old, CONT)
    alone, began, far = rig.alone(), time.monotonic(), rig.far()
    rig.whole()
    return {"was_alone": alone, "back_after_ms": round((time.monotonic() - began) * 1000), "released_mb": far, **rig.finish()}


def cut(rig, rnd, times=10):
    """Cut the leader off from the other two. Everybody outside still reaches it."""
    rig.trade(rnd)
    rig.rest(0.3)
    manners(rig)
    for _ in range(times):
        rig.rest(rnd.uniform(0.1, 0.6))
        old, mode, before = rig.led_agreed(), rnd.choice(["hold", "close"]), now()
        for link, proxy in rig.proxy.items():
            if old in link:
                proxy.mode = mode
        first_answer(rig, before)
        rig.rest(rnd.uniform(0, 0.6))
        rig.heal()
        rig.whole()
    return {"cuts": times, **rig.finish()}


def witness(rig, rnd):
    """Without the witness trading goes on. If the leader dies too it stops, and goes on when it is back."""
    rig.trade(rnd)
    rig.rest(0.3)
    rig.signal(2, KILL)
    rig.rest(1)
    before = sum(t.answered for t in rig.crowd)
    rig.rest(1)
    assert sum(t.answered for t in rig.crowd) > before, "trading stopped when only the witness was gone"
    old = rig.led()
    rig.signal(old, KILL)
    rig.rest(1)
    heard = len(Trader.heard)
    rig.rest(1)
    assert len(Trader.heard) == heard, "it went on without a second vote"
    before = now()
    rig.start(2)
    ms = first_answer(rig, before)
    rig.start(old)
    rig.whole()
    return {"back_after_ms": round(ms), **rig.finish()}


def together(rig, rnd, times=5):
    """kill -9 all three at one moment, and start them again."""
    rig.trade(rnd)
    for _ in range(times):
        rig.rest(rnd.uniform(0.2, 0.8))
        for i in range(3):
            rig.signal(i, KILL)
        before = now()
        for i in rnd.sample(range(3), 3):
            rig.start(i)
            time.sleep(rnd.uniform(0, 0.05))
        first_answer(rig, before)
        rig.whole()
    return {"times": times, **rig.finish()}


def power(rig, rnd, times=3):
    """With syncs, and power is lost everywhere at full speed. Nobody may miss anything."""
    rig.trade(rnd)
    for _ in range(times):
        rig.rest(rnd.uniform(0.5, 1))
        for i in range(3):
            pair.power_cut(rig, i)  # Kills it, and takes away what the disk was never told to keep.
        before = now()
        for i in range(3):
            rig.start(i)
        first_answer(rig, before)
        rig.whole()
    return {"times": times, **rig.finish()}


def no_power(rig, rnd):
    """Without syncs, and power is lost everywhere. The exchange must stay down and say why.
    If somebody then starts a new one with empty disks, every trader must be told."""
    rig.trade(rnd)
    rig.rest(0.5)
    for i in range(3):
        rig.signal(i, KILL)
    for i in range(2):
        rig.start(i, *rig.lose(i, rnd))
    rig.start(2)
    heard = len(Trader.heard)
    rig.wait("both to say that they are blank", lambda: all("BLANK" in w for _, w in rig.roles().values()))
    rig.rest(2)
    assert len(Trader.heard) == heard and rig.leader() is None, "it went on after it had lost answers"
    for i in range(3):
        rig.signal(i, KILL)
        shutil.rmtree(rig.dir / str(i))
        rig.start(i, "--new", "yes")
    rig.wait("every trader to be told", lambda: all(t.error for t in rig.crowd))
    for t in rig.crowd:
        assert t.told and f"why={venue.UNKNOWN_REPORT}" in str(t.error), t.error
    return {"answers_after": 0, "told_that_the_log_is_gone": len(rig.crowd)}


def chaos(rig, rnd, seconds=30):
    """Kills, freezes and cuts of any of the three, on top of each other."""
    rig.trade(rnd)
    faults, end = {"kill": 0, "freeze": 0, "cut": 0, "heal": 0}, time.monotonic() + seconds
    while time.monotonic() < end:
        what, i = rnd.choice(list(faults)), rnd.randrange(3)
        if what == "heal":
            rig.heal()
        elif what == "cut":
            rnd.choice(list(rig.proxy.values())).mode = rnd.choice(["hold", "close"])
        elif rig.up[i].poll() is None:
            rig.signal(i, KILL if what == "kill" else STOP)
        faults[what] += 1
        rig.rest(rnd.uniform(0, 0.5))
    return {"faults": faults, **rig.finish()}


def size_of(folder):
    """Bytes on the disk in the folder of one machine. Files come and go meanwhile."""
    total = 0
    for p in folder.rglob("*"):
        try:
            total += p.stat().st_blocks * 512
        except FileNotFoundError:
            pass
    return total


TAIL_MB = 128  # What safe.cpp takes for --tail-mb if nobody says anything.


def tail_of(folder):
    """Bytes on the disk of the tail of a machine's journal, which is made whole at its start. 0 with --store disk."""
    with contextlib.suppress(FileNotFoundError):
        return (folder / "journal-tail").stat().st_blocks * 512
    return 0


MOST_AHEAD = 33  # kMostAhead in log.hpp.


def made_ahead(log):
    """The bytes of each file of this released log that is made and has nothing in it yet."""
    found = []
    for p in log.glob("R-*.log"):
        with contextlib.suppress(FileNotFoundError), open(p, "rb") as f:
            if not any(f.read(4096)):
                found.append(p.stat().st_blocks * 512)
    return found


def unused_at_the_end(old):
    """How many files at the end of a released log that was put aside have nothing in them."""
    count = 0
    for p in sorted(old.glob("R-*.log"), key=lambda p: int(p.stem[2:]), reverse=True):
        if any(p.read_bytes()):
            break
        count += 1
    return count


def in_memory(maps, wanted):
    """In KB, from the text of /proc/PID/smaps: what of the files with such a name is in memory, also when they are deleted."""
    total, ours = 0, False
    for line in maps.splitlines():
        name = line.split()[0]
        if not name.endswith(":"):  # The first line of a mapping: where it is, and of which file.
            ours = bool(re.search(rf"/{wanted}( \(deleted\))?$", line))
        elif ours and name == "Rss:":
            total += int(line.split()[1])
    return total


def memory_of(rig, i):
    """In KB, without what a machine maps because it may be behind the disk: the tail of the journal, always of the same size, and
    the files of the released log, whose number has a limit. Those are files, and a Mac does not count them. On a Mac what the system
    has packed or moved to the disk counts too. Without it a program that grows seems to stay small as soon as the computer runs out of memory."""
    pid = rig.up[i].pid
    if sys.platform == "darwin":
        found = (ctypes.c_uint64 * 12)()  # rusage_info_v0: a name of 16 bytes, and then numbers.
        assert not ctypes.CDLL(None).proc_pid_rusage(pid, 0, found), f"machine {i} is gone"
        return found[2 + 7] >> 10
    maps = Path(f"/proc/{pid}/smaps").read_text()
    files = in_memory(maps, "journal-tail")
    if files:  # Without a tail only three files are made ahead, and count.
        log, each = in_memory(maps, r"R-\d+\.log"), rig.more[rig.more.index("--file-mb") + 1]
        ahead = min(MOST_AHEAD, (TAIL_MB - 1) // each + 2)
        # As many again may wait for the disk. One is written, and one just begun or let go of.
        assert log <= (2 * ahead + 2) * each << 10, f"machine {i} keeps too much of its released log in memory: {log >> 10} MB"
        files += log
    return int(subprocess.run(["ps", "-o", "rss=", "-p", str(pid)], capture_output=True, text=True).stdout) - files


def newest_snapshot(rig, i):
    """How many records the newest snapshot of a machine covers, and how many orders wait in it. It begins with a
    checksum, a magic number, its place, three sizes, the session and two numbers. Then comes how many wait."""
    while True:
        with contextlib.suppress(FileNotFoundError):  # It may be deleted just then.
            path = max((rig.dir / str(i)).glob("R-*.snapshot"), key=lambda p: int(p.stem[2:]), default=None)
            if not path:
                return 0, 0
            with open(path, "rb") as f:
                return int(path.stem[2:]), struct.unpack("<IQ4Q3Q3Q2QQ", f.read(116))[-1]


def may_take(waiting):
    """The most MB of memory that a machine with so many orders in its books may take, with the options of MORE. Each
    order can cost 152 bytes in each of the four copies of the books (match.hpp), and there are 40 more for the
    snapshot that comes from the other machine. The rest is the same however long the day is: tables, reports,
    prices, and the log since the last snapshot. A snapshot of our own is written a piece at a time, and takes nothing.

    The 40 are too few by themselves. An order has about 64 bytes in a snapshot, 32 for each of the two books in it,
    and it is in memory once: while it comes, and again while a start reads it. (Before its two halves were left where
    they are in the file, it was 128 for a moment.) The 648 in all are enough all the same, because 152 is for an order
    with a price and a page of its own. Most orders here share both, and cost about 60 in each copy. A machine with
    570,000 orders took 299 MB, and this allows 552. What once went over it was what malloc kept of
    snapshots that were gone. See tests/takeovers.cpp."""
    return 200 + waiting * (4 * 152 + 40) / (1 << 20)


def last_file(rig, i):
    """The number of the last file of a machine's released log that has records. The ones it made ahead are empty."""
    used = []
    for p in (rig.dir / str(i)).glob("R-*.log"):
        with contextlib.suppress(FileNotFoundError), open(p, "rb") as f:
            used += [int(p.stem[2:])] if any(f.read(4096)) else []
    return max(used)


def forgets_until(rig, i, file, seconds=60):
    """Waits until the newest snapshot of machine i has all records up to the end of this file of the released log.
    The same records are in the same files on both machines. A snapshot begins with a checksum, a magic number
    and its place, and that with the number of the file."""

    def newest():
        with contextlib.suppress(FileNotFoundError):  # It may be deleted just then.
            path = max((rig.dir / str(i)).glob("R-*.snapshot"), key=lambda p: int(p.stem[2:]))
            with open(path, "rb") as f:
                return struct.unpack("<IQQ", f.read(20))[2]
        return 0

    rig.wait("new snapshots", lambda: newest() >= file, seconds)


def forget(rig, rnd, times=6):
    """The machines keep little, and one is away for longer than that, with its disk or without. While
    trading goes on it gets a snapshot and the rest, and then the other one is killed. The files of a
    machine stop growing, and its memory follows the orders that wait and nothing else. See also `steady`."""
    rig.trade(rnd)
    rig.rest(3)
    oldest = lambda i: min(int(p.stem[2:]) for p in (rig.dir / str(i)).glob("R-*.log"))  # noqa: E731
    newest = lambda i: max(int(p.stem[2:]) for p in (rig.dir / str(i)).glob("R-*.snapshot"))  # noqa: E731
    disk, memory, waiting = [], [], []
    for n in range(times):
        old = rig.led_agreed()
        rig.signal(old, KILL)
        had = last_file(rig, old)
        options = rig.lose(old, rnd) if n % 2 else []
        rig.wait("the other one to go on alone", lambda old=old: rig.leader() == 1 - old)
        # Three files are 65,000 records, and more than --behind-mb in memory. So then this machine lacks something.
        # It has to be counted from what the dead one has. Snapshots come more rarely the more orders wait, and
        # from the last one of the other machine it was sometimes too little. Then no snapshot was needed.
        forgets_until(rig, 1 - old, had + 3)
        taken = rig.snapshots_taken_over()
        rig.start(old, *options)
        rig.wait("it to take a snapshot", lambda t=taken: rig.snapshots_taken_over() > t)
        rig.whole()
        rig.rest(rnd.uniform(0, 0.5))
        tails = [tail_of(rig.dir / str(i)) for i in range(2)]
        assert max(tails) <= (TAIL_MB << 20) + (1 << 16), f"the tail of a journal grows: {tails} bytes"
        # With a tail there are files of the released log for as much, as DESIGN.md says. Their number is fixed, and one more may just have begun.
        ahead = [made_ahead(rig.dir / str(i)) if tails[i] else [] for i in range(2)]
        assert max(map(len, ahead)) <= MOST_AHEAD + 1, f"too many files of the released log are made ahead: {[len(a) for a in ahead]}"
        kept = {str(old.relative_to(rig.dir)): unused_at_the_end(old) for old in rig.dir.glob("[01]/*.old-*")}
        # One may be the next one, and in a log that nothing was written to the first one is empty too.
        assert max(kept.values(), default=0) <= 2, f"an old released log is kept with files that nobody used: {kept}"
        disk.append(max(size_of(rig.dir / str(i)) - tails[i] - sum(ahead[i]) for i in range(2)) >> 20)
        memory.append(max(memory_of(rig, i) for i in range(2)) >> 10)
        waiting.append(max(newest_snapshot(rig, i)[1] for i in range(2)))
        assert memory[-1] < may_take(waiting[-1]), f"a machine takes {memory} MB, and {waiting} orders wait"
    # At least 100 bytes each, see --max-mb below. A slow computer needs longer for so many.
    enough = 2 * (16 << 20) // 100
    rig.wait("more records than fit in memory", lambda: min(newest(i) for i in range(2)) > enough, 60)
    assert min(oldest(i) for i in range(2)) > 10, "no old file was deleted"
    assert max(disk) < 120, f"the files of a machine take {disk} MB, without the tail of its journal and what is made ahead of the released log"
    parts = [int(pair.newest_journal(rig.dir / str(i)).name[8:] or 1) for i in range(2)]
    assert min(parts) > 1 and max(parts) > 5, f"the journals go on in one file: parts {parts}"  # A new disk counts from 1 again.
    records = min(newest(i) for i in range(2))
    assert records * 100 > 2 * (16 << 20), f"{records} records would have fitted in memory"
    return {"times_away": times, "records": records, "snapshots_taken_over": rig.snapshots_taken_over(), "disk_mb": disk, "memory_mb": memory, "waiting": waiting, **rig.finish()}


def steady(rig, rnd, records=10_000_000):
    """A long day in short. Orders come and go as fast as they can, and never more than 40,000 wait. Then the memory of
    a machine may not grow with their number. In `forget` no machine lives long enough to show that."""
    # Nobody follows the prices and nobody keeps the log. That is a matter for the other tests, and would hold us up.
    rig.follower.over = rig.archive.over = True
    rig.follower.join()
    rig.archive.join()
    for i in range(2):
        load = [rig.build / "venue_client", "--role", "load", "--trader", 10 + i, "--seed", rnd.randint(1, 10**6), "--window", 500]
        load += ["--count", 10**10, "--stocks", 10_000, "--hold", 40_000, *rig.client_ports()]
        rig.loads.append(subprocess.Popen([str(x) for x in load], stderr=rig.errors[3]))

    def reach(n):
        """The most that one machine takes then, in MB, and how many records there were and how many orders waited."""

        def there():
            assert all(p.poll() is None for p in rig.loads), "a load client stopped: " + (rig.dir / "stderr3").read_text()[-500:]
            return min(newest_snapshot(rig, i)[0] for i in range(2)) >= n

        rig.wait(f"{n:,} records", there, 300)
        assert all(p.poll() is None for p in rig.up.values()), rig.log()
        seen = [newest_snapshot(rig, i) for i in range(2)]
        return max(memory_of(rig, i) for i in range(2)) >> 10, min(s[0] for s in seen), max(s[1] for s in seen)

    points = [reach(records // 5 * n) for n in range(1, 6)]
    memory, counts, waiting = zip(*points, strict=True)
    facts = {"records": counts, "waiting": waiting, "memory_mb": memory}
    assert 10_000 < max(waiting) <= 40_000, f"this tests something else: {facts}"
    assert max(memory) < may_take(max(waiting)), f"a machine takes too much: {facts}"
    # Less than 8 bytes for each record: one number kept for ever would show.
    more = (memory[-1] - memory[0] << 20) / (counts[-1] - counts[0])
    assert more < 8, f"the memory of a machine grows by {more:.0f} bytes with each record: {facts}"
    return facts


def half_way(rig, rnd, times=3):
    """A machine that was away for long is killed again and again while it takes the snapshot and starts with
    it. Once it is back, the other one is killed at once. The log is far smaller than --behind-mb, and
    the machine that is alone goes on trading all the same. Nothing half done stays on the disks."""
    rig.trade(rnd)
    rig.rest(2)
    kills = halves = 0
    for _ in range(times):
        old = rig.led_agreed()
        rig.signal(old, KILL)
        folder = rig.dir / str(old)
        # Eight files are 174,000 records. That is more than fits in memory, at 100 bytes and more for each.
        forgets_until(rig, 1 - old, last_file(rig, old) + 8)
        for n in range(8):
            rig.start(old)
            end, fuse = time.monotonic() + rnd.uniform(0.02, 0.6), rnd.uniform(0, 0.02)
            while time.monotonic() < end and n % 2:  # Every second time as soon as a snapshot is being stored.
                if any(folder.glob("*.snapshot.new")):
                    end = time.monotonic() + fuse * (n % 4 // 2)
                    break
            time.sleep(max(0, end - time.monotonic()))
            rig.archive.scan()
            rig.signal(old, KILL)
            halves += any(folder.glob("*.snapshot.new"))
            kills += 1
            rig.look()
        rig.start(old)
        rig.whole()
        before = now()
        rig.signal(1 - old, KILL)
        first_answer(rig, before)
        rig.start(1 - old)
        rig.whole()
    # A kill can come before it says that it took one. But then its released log has a hole, and is written anew.
    jumps = sum((rig.dir / f"stderr{i}").read_text().count("Wrote it again from the journal") for i in range(2))
    assert jumps >= times, "it came back without a snapshot, so this tests nothing"
    # A computer with too much to do can be late with its snapshots. Then the memory is full of what came since the last one,
    # and orders have to be refused. But never while there is anything in it that is only held for the machine that is away.
    text = "".join((rig.dir / f"stderr{i}").read_text() for i in range(2))
    full = [(int(x), int(y)) for x, y in re.findall(r"does not fit in memory\. No snapshot covers (\d+) of the (\d+) bytes", text)]
    assert len(full) == text.count("does not fit"), "it does not say what the memory is full of"
    held = [(x, y) for x, y in full if x < y * 3 // 4]
    assert not held, f"orders were refused while one machine was away, and the memory held what a snapshot covers: {held[:3]} of {len(full)}"
    facts = rig.finish()
    for i in range(2):
        left = [p.name for p in (rig.dir / str(i)).iterdir() if p.name.endswith(".snapshot.new")]
        kept = [p.name for p in (rig.dir / str(i)).glob("R.old-*")]
        assert len(left) <= 1 and len(kept) <= 2, f"machine {i} keeps {left} and {kept}"
    return {"kills": kills, "with_half_a_file": halves, "snapshots_taken_over": jumps, **facts}


def rewritten(rig, rnd):
    """Two of the three disks lose the last orders, although they had said that they have them. The third
    machine has them, in its journal and in its released log. The two go on without it and put
    others in their place. Nobody can save the old ones. But when the third is back it has to stop and say so,
    also when the others are so far ahead that all it can get is a snapshot. With a new disk it may come back."""

    def orders(who, n):
        client = [rig.build / "venue_client", "--role", "load", "--trader", who, "--seed", who, "--window", 200, "--count", n]
        subprocess.run([str(x) for x in [*client, *rig.client_ports()]], check=True, stdout=subprocess.DEVNULL, timeout=60)

    def stop(*machines):
        for i in machines:
            rig.signal(i, KILL)

    orders(10, 20_000)
    rig.whole()
    odd = rig.led()
    others = (1 - odd, 2)
    for i in others:  # One after the other, so that `odd` goes on leading in the same term.
        stop(i)
        shutil.copytree(rig.dir / str(i), rig.dir / f"before{i}")
        rig.start(i)
        rig.rest(1)
        rig.whole()
    assert rig.led() == odd, "the lead went over, so this is another story"
    orders(11, 5_000)
    stop(0, 1, 2)
    for i in others:
        shutil.rmtree(rig.dir / str(i))
        (rig.dir / f"before{i}").rename(rig.dir / str(i))
        rig.start(i)
    rig.wait("the two to go on", lambda: rig.leader() == 1 - odd)

    def released():  # Each start also makes the next file, still empty.
        files = {f.name: f.read_bytes().rstrip(b"\0") for f in (rig.dir / str(odd)).glob("R-*.log")}
        return {name: data for name, data in files.items() if data}

    snapshots = lambda: [int(f.stem[2:]) for f in (rig.dir / str(1 - odd)).glob("R-*.snapshot")]  # noqa: E731
    before = released()
    for who, more in ((12, 10_000), (13, 300_000)):
        orders(who, more)
        time.sleep(0.5)  # For the leader to forget what is in its snapshots.
        for _ in range(2):  # Whoever starts it again gets the same answer.
            rig.start(odd)
            assert rig.up[odd].wait(20) == 1, "the third machine goes on"
            said = (rig.dir / f"stderr{odd}").read_text().splitlines()[-1]
            # The second: if both leaders were elected under one number, which it sees first then.
            why = ("asked to replace a released record", "two leaders in one term")
            assert any(w in said for w in why), f"it does not say why it stopped: {said}"
            assert released() == before, "its released log was changed"
    assert min(snapshots()) > 40_000, "the leader still had all records, so there was no snapshot"
    rig.start(odd, *rig.lose(odd, rnd))
    rig.whole()
    orders(14, 1_000)
    rig.whole()
    time.sleep(0.5)  # For the last release to get there.
    for i in range(3):
        rig.signal(i, signal.SIGTERM)
    for p in rig.up.values():
        assert p.wait(20) == 0, rig.log()
    logs = sorted(((rig.audit(i).dir / "truth.commands").read_bytes() for i in range(2)), key=len)
    assert logs[0] and logs[1].endswith(logs[0]), "the released logs of the two machines differ"
    return {"it_said": said, "commands": len(logs[1]) // venue.COMMAND.size}


ALL = (kill, stocks, version_1, crowd, freeze, slow_back, cut, witness, together, chaos, forget, steady, half_way, rewritten, power, no_power, synced, stuck, stuck_files, second, full, swapped)
ALL += (narrow, disk_full, wild, lied)
TESTS = {test.__name__: test for test in ALL}
# The others are run either way. A kill of all three at once is the harder test without syncs.
STORE = dict(power="disk", swapped="disk", rewritten="disk", together="memory", no_power="memory", synced="memory", stuck="memory", stuck_files="memory", second="memory", full="memory", steady="memory")
MORE = {  # Options for both machines.
    "stuck_files": ["--file-mb", 4],
    "full": ["--max-mb", 2, "--snapshot-ms", 3_600_000],  # One snapshot, and then it stays full.
    "narrow": ["--file-mb", 64, "--max-mb", 32],
    # 4096 changes are gone after 60 ms under this load, before our follower has asked twice. See below.
    "half_way": ["--file-mb", 1, "--keep-mb", 4, "--max-mb", 16, "--snapshot-ms", 100, "--keep-reports", 5000, "--keep-changes", 32_768],
    # With 2 MB for what the other machine lacks, a computer with two cores filled that again and again while the
    # other one took a snapshot and started. DESIGN.md has this among the weak places.
    # At full speed.
    "steady": ["--file-mb", 4, "--keep-mb", 8, "--behind-mb", 16, "--max-mb", 64, "--snapshot-ms", 100, "--keep-reports", 5000, "--keep-changes", 32_768],
    "forget": ["--file-mb", 1, "--keep-mb", 4, "--behind-mb", 4, "--max-mb", 16, "--snapshot-ms", 100, "--keep-reports", 5000, "--keep-changes", 32_768],
}

MORE["rewritten"] = MORE["synced"] = MORE["second"] = MORE["forget"]
# For --small: the same, but for --keep-changes. Our follower asks now and then and uses no snapshots of
# prices. When all machines die at once it would find that what it missed is gone.
SMALL = [x for i, x in enumerate(MORE["forget"]) if "--keep-changes" not in MORE["forget"][max(0, i - 1) : i + 1]]


def archive_keeps_all():
    """Our own archive of the released log. A spare file goes, and the file that comes in its place gets the
    same inode number, as Linux likes to do. The archive once took it for the empty one and threw it away."""
    with tempfile.TemporaryDirectory(prefix="flux-archive-") as top:
        top = Path(top)
        (top / "0").mkdir(), (top / "1").mkdir(), (top / "all").mkdir()
        archive = Archive([top / "0", top / "1"], top / "archive")
        archive.over = True  # Here we say when it looks.
        archive.join()
        file, name = top / "0" / "R-00000001.log", "R-00000001.log"
        (top / "1" / name).write_bytes(bytes(100))
        file.write_bytes(bytes(100))
        number = file.stat().st_ino
        archive.scan()
        file.unlink()
        archive.scan()
        for n in range(1000):
            file.write_bytes(b"x" * 100)
            if file.stat().st_ino == number:
                break
            file.rename(top / f"other{n}")  # Still there, so the next one gets another number.
        else:
            file.write_bytes(b"x" * 100)  # This disk never gives a number twice.
        archive.scan()
        file.unlink()
        archive.scan()
        archive.link_all(top / "all")
        assert (top / "all" / name).read_bytes() == b"x" * 100, "the archive lost a file"


def watched(build, watch="slow_sync.h" if sys.platform == "darwin" else "slow_sync_linux.h"):
    """The programs again, with slow_sync.h writing down what their disk syncs really saved. Or with another such file."""
    out, here = build / ("stuck-safe" if "stuck" in watch else "watched-safe"), Path(__file__).parent
    out.mkdir(exist_ok=True)
    for name in ("safe", "pair"):
        command = ["c++", "-std=c++20", "-O2", "-pthread", "-march=native", "-include", here / watch]
        subprocess.run([*command, here.parent / f"src/{name}.cpp", "-o", out / name], check=True)
    for name in ("venue", "venue_client"):
        shutil.copy(build / name, out)
    return out


def speed(rounds, build):
    """The exchange on one machine, and on two without and with disk syncs, taking turns."""

    def client(ports, role, *options):
        command = [build / "venue_client", "--role", role, *ports, *options]
        return subprocess.Popen([str(x) for x in command], stdout=subprocess.PIPE, text=True)

    def measure(ports, loops, orders, window):
        time.sleep(3)  # At first each program makes spare log files, and that keeps the disk busy.
        move = client(ports, "move", "--trader", 1, "--rate", 1000)
        react = json.loads(client(ports, "react", "--trader", 2, "--count", loops).communicate(timeout=300)[0])
        move.terminate()
        move.wait()
        crowd = [
            client(ports, "load", "--trader", 3 + i, "--seed", i + 1, "--window", window, "--count", orders)
            for i in range(2)
        ]
        rates = [json.loads(p.communicate(timeout=300)[0])["commands_per_second"] for p in crowd]
        answer = react["order_to_report_ns"]
        return answer["p50"] / 1000, answer["p99"] / 1000, sum(rates)

    def one(loops, orders, window):
        rig = venue.Rig(build)
        rig.ready()
        try:
            return measure(rig.ports, loops, orders, window)
        finally:
            rig.close(False)

    def two(store, *what):
        rig = Rig(build, store, proxies=False)
        try:
            return measure(rig.client_ports(), *what)
        finally:
            rig.close(False)

    ways = {
        "one machine": lambda: one(1000, 500_000, 512),
        "two, in memory": lambda: two("memory", 1000, 500_000, 512),
        "two, on disk": lambda: two("disk", 200, 100_000, 512),
        "two, on disk, 16384 orders on their way": lambda: two("disk", 100, 300_000, 8192),
    }
    found = {name: [] for name in ways}
    for n in range(rounds):
        for name in list(ways)[n % len(ways) :] + list(ways)[: n % len(ways)]:
            found[name].append(ways[name]())
            print(name, [round(x) for x in found[name][-1]], flush=True)
    for name, runs in found.items():
        print(name)
        for what, values in zip(
            ("order to report p50, us", "p99, us", "commands a second"), zip(*runs, strict=True), strict=True
        ):
            print(f"  {what}: {statistics.median(values):,.0f} [{min(values):,.0f} to {max(values):,.0f}]")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("tests", nargs="*", metavar="test", help=", ".join(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--kills", type=int, default=100)
    parser.add_argument("--store", choices=["disk", "memory"], default="disk")
    parser.add_argument("--build", type=Path, default=venue.BUILD)
    parser.add_argument("--rounds", type=int, default=5, help="for speed")
    parser.add_argument("--small", action="store_true", help="the machines forget as fast as in `forget`, in every test")
    parser.add_argument("--keep", action="store_true", help="keep each run's files")
    options = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_NOFILE, (4096, resource.getrlimit(resource.RLIMIT_NOFILE)[1]))
    if options.tests == ["speed"]:
        speed(options.rounds, options.build)
        sys.exit()
    archive_keeps_all()
    failed = False
    for name in options.tests or TESTS:
        if name == "power" and sys.platform != "darwin":
            print(json.dumps({"test": name, "skipped": "only macOS can tell what was synced"}), flush=True)
            continue
        build = watched(options.build) if name in ("power", "synced") else watched(options.build, "stuck_disk.h") if name in ("stuck", "stuck_files") else options.build
        rig = Rig(build, STORE.get(name, options.store), more=MORE.get(name, SMALL if options.small else ()))
        more = {"times": options.kills} if name == "kill" else {}
        try:
            result = TESTS[name](rig, random.Random(options.seed), **more)
            print(json.dumps({"test": name, "passed": True, **result}), flush=True)
            rig.close(options.keep)
        except Exception as error:
            failed = True
            print(json.dumps({"test": name, "passed": False, "why": f"{type(error).__name__}: {error}"}), flush=True)
            rig.close(True)
    sys.exit(failed)
