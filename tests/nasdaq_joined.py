"""Where the gateway and an exchange that forgets are joined: one promise at a time, with the real programs. A few seconds each.

    python3 tests/nasdaq_joined.py                    everything below
    python3 tests/nasdaq_joined.py --seed 7 saves     only this

    saves     the copy of the gateway that saves gets stuck. Orders have their answers meanwhile, and no second copy begins. The
              gateway is killed: clients and the other gateway notice at once, and the next gateway waits until the copy is gone
    unsaved   a log file is full, and can not be forced onto the disk. No state may say then that it goes on from there
    asked     the other gateway needs a newer state than there is. It is made once, and has all of the log
    spoiled   a byte of the messages changes on the disk of the only gateway. It makes them again from the log, and tells the right ones
    gap       the gateway stands still until the log has lost what it reads next. It says so and begins again, and does not end
    hole      two machines. A gateway is away, and a record that it has not read yet is damaged in its log. Its own state only leads
              there, again and again. So it has to get a newer one from the other gateway
    another   the log is taken away and another one is there, that begins later. The gateway goes on with that one
    rested    nobody trades for a while after a state was saved, and then the log grows by more than --keep-mb. The gateway has to
              save meanwhile: whether it may does not depend on how long it was quiet before. Then it is killed, and must go on
    room      the exchange keeps the last --keep-mb of old log for a gateway that is away, not less and not more
    room_two  the same on two machines

nasdaq_forgets.py has the long way through all of this. Here each thing is made to happen, not waited for.
"""

import argparse
import contextlib
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time
import traceback
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import nasdaq_trade
from nasdaq_forgets import OFTEN, TRADERS, World, same_story, trade
from nasdaq_reference import encode
from nasdaq_trade import Bot, ask_all, raw, settle

KEEP = 3  # MB of old log, in files of 1 MB.
FORGETS = ("--file-mb", 1, "--keep-mb", KEEP, "--snapshot-ms", 0, "--keep-reports", 1000, "--keep-changes", 1024)
ONE, TWO = (*FORGETS, "--delete-logs", "yes"), (*FORGETS, "--max-mb", 16, "--behind-mb", 2)
FILE = 6000  # So many commands of the load are more than one file of the log. They trade in AAPL too, so compare() is not for these tests.
GIVE = 0x31305649474E4600  # What a question of one gateway to the other begins with.


@contextlib.contextmanager
def world(*args, **more):
    w, fine = World(*args, **more), False
    w.stuck = []
    try:
        yield w
        fine = True
    finally:
        stuck = [pid for gate in w.gate.values() if gate.poll() is None for pid in copies(gate)] + w.stuck
        w.close(keep=not fine)
        for pid in stuck:  # A copy that is stuck in a pipe would stay for ever.
            with contextlib.suppress(ProcessLookupError):
                os.kill(pid, signal.SIGKILL)


def within(seconds, what, true, *said):
    end = time.monotonic() + seconds
    while not (is_so := true()):
        assert time.monotonic() < end, " ".join([what, *(s() for s in said)])
        time.sleep(0.01)
    return is_so


def copies(gate):
    """The copies of this gateway that save its state."""
    out = subprocess.run(["pgrep", "-P", str(gate.pid)], capture_output=True, text=True).stdout
    return [int(x) for x in out.split()]


def sockets(pid):
    """What sockets a program has opened. The first three it was given."""
    if Path("/proc/self/fd").exists():
        names = []
        for fd in Path(f"/proc/{pid}/fd").iterdir():
            with contextlib.suppress(FileNotFoundError):
                names += [os.readlink(fd)] if int(fd.name) > 2 else []
        return [n for n in names if n.startswith("socket:")]
    out = subprocess.run(["lsof", "-a", "-p", str(pid), "-i", "-Fn"], capture_output=True, text=True).stdout
    return [x[1:] for x in out.splitlines() if x.startswith("n")]


def refused(port):
    try:
        socket.create_connection(("127.0.0.1", port), 1).close()
    except ConnectionRefusedError:
        return True
    return False


def saves(a):
    # A state is written to state.new first. Here that is a pipe that nobody reads, so whoever saves is stuck in the middle of it.
    with world(False, a.seed, options=ONE, gate_options=(*OFTEN, "--give-port", 0)) as w:
        give = w.gives[0]
        w.kill(w.gate, 0)
        w.start_gate(0, "--give-port", give)
        bots = [Bot(w, user, a.seed) for user in TRADERS if user != "ALPHA"]
        trade(w, bots, 60)
        settle(w, bots)
        # Connected to the gateway before it makes a copy of itself: a client, and the gateway of another machine.
        client, other = (socket.create_connection(("127.0.0.1", port), 10) for port in (w.soup[0], give))
        client.sendall(encode("soup", "Login Request Packet", dict(username="ALPHA", password=nasdaq_trade.USERS["ALPHA"][1], requested_session="", requested_sequence_number=1)))
        assert client.recv(3)[2:] == b"A", "the client is not logged in"
        other.sendall(question(0, 0))
        assert other.recv(1), "the gateway does not answer another one"
        unnamed = w.streams(0) / "state.new"
        unnamed.unlink(missing_ok=True)
        os.mkfifo(unnamed)
        within(30, "no copy ever saves", lambda: w.native_flood(FILE) or copies(w.gate[0]))
        copy = w.stuck = copies(w.gate[0])
        newest = w.newest_state(0)
        for _ in range(3):  # Three more files of the log are full now.
            w.native_flood(FILE)
            trade(w, bots, 20)
            client.sendall(b"\0\1R")  # It lives.
        settle(w, bots)
        assert copies(w.gate[0]) == copy and w.newest_state(0) == newest, "it did not wait for its first copy with the next one"
        before = {user: raw(w, user) for user in ("BRAVO", "DELTA")}
        left = sockets(copy[0])
        assert not left, f"the copy that saves holds sockets: {left}"
        old = w.gate[0]
        w.kill(w.gate, 0)
        os.kill(copy[0], 0)  # The copy lives on.
        for s, who in (client, "a client"), (other, "the other gateway"):
            s.settimeout(2)
            with contextlib.suppress(ConnectionResetError):
                try:
                    while s.recv(65536):
                        pass
                except TimeoutError:
                    raise AssertionError(f"{who} does not notice that the gateway was killed, because its copy still saves") from None
        assert refused(w.soup[0]) and refused(give), "somebody can still connect to a gateway that was killed"

        w.start_gate(0)
        time.sleep(1)
        assert w.gate[0].poll() is None, f"the new gateway did not wait for the copy that still saves: {w.said(0)[-200:]}"
        assert refused(w.soup[0]), "the new gateway began while the copy of the old one still saves"
        unnamed.unlink()
        os.kill(copy[0], signal.SIGKILL)
        w.stuck = []  # Somebody else can get its number now.
        assert old.poll() is not None
        settle(w, bots)
        same_story(w, before, 0)
        within(30, "after a copy was killed it never saves again", lambda: w.native_flood(FILE) or w.newest_state(0) > newest)
        return "a stuck copy stops nobody but the next gateway, and holds no line"


def reads(w, i):
    """In which file of the log the gateway of machine i is. It has the next one open too."""
    if Path("/proc/self/fd").exists():
        with open(f"/proc/{w.gate[i].pid}/maps") as f:
            names = f.read().splitlines()
    else:
        names = subprocess.run(["lsof", "-p", str(w.gate[i].pid), "-Fn"], capture_output=True, text=True).stdout.splitlines()
    return min(int(x.rsplit("-", 1)[1][:8]) for x in names if x.endswith(".log"))


def unsaved(a):
    # Without snapshots: the exchange looks at a full file for them too, and ends if somebody takes that away.
    with world(False, a.seed, options=("--file-mb", 1, "--snapshots", "no"), gate_options=OFTEN) as w:
        settle(w, [Bot(w, "ALPHA", a.seed)])
        file = reads(w, 0)
        w.gate[0].send_signal(signal.SIGSTOP)
        within(30, "the log does not grow", lambda: w.native_flood(FILE) or used(w, 0) > file)
        (w.dir / "0" / f"V-{file:08}.log").unlink()  # The gateway has it open, and can read on.
        w.gate[0].send_signal(signal.SIGCONT)
        within(10, "it does not notice that the full log file is not on the disk. It said", lambda: "could not save its state: the log file is gone" in w.said(0), lambda: w.said(0)[-300:])
        states = list(w.streams(0).glob("state-*"))
        assert all(file_of(p) != file for p in states), f"there is a state that goes on from file {file} of the log, and nobody knows whether that is on the disk"
        within(20, "after that it never saves again", lambda: w.native_flood(FILE) or w.newest_state(0))
        return f"file {file} was gone. There was no state for it, and one for a later one"


def whole(s, size):
    data = b""
    while len(data) < size:
        more = s.recv(size - len(data))
        assert more, "it hangs up in the middle of an answer"
        data += more
    return data


def question(state, newer_than, start=0):
    return struct.pack("<QQQQ", GIVE, state, newer_than, start)


def asked(a):
    with world(False, a.seed, gate_options=OFTEN) as w:
        give = w.gives[0]
        w.kill(w.gate, 0)
        w.start_gate(0, "--give-port", give)
        bots = [Bot(w, "ALPHA", a.seed)]
        trade(w, bots, 40)
        settle(w, bots)
        assert not w.newest_state(0), "there is a state already"  # The log is still in its first file.
        with socket.create_connection(("127.0.0.1", give), 5) as s:

            def answer(q):
                s.sendall(q)
                head = whole(s, 56)
                back, (state, all_of_it, size) = head[:32], struct.unpack("<QQQ", head[32:])
                assert back == q, "that is no answer to this question"
                return state, all_of_it, whole(s, size)

            state, size, data = within(10, "it never makes a state for the other gateway", lambda: (got := answer(question(0, 0)))[2] and got)
            while len(data) < size:
                data += answer(question(state, 0, len(data)))[2]
            file = w.streams(0) / f"state-{state:020}"
            assert data == file.read_bytes(), "the other gateway gets another state than there is"
            # We asked more than once while the first was made, so there can be a second of the same record. Then no more.
            seen = [(file.stat().st_ino, time.monotonic())]

            def rests():
                if (now := file.stat().st_ino) != seen[-1][0]:
                    seen.append((now, time.monotonic()))
                return time.monotonic() - seen[-1][1] > 1

            within(10, "it saves again and again although nobody asked again. Times so far:", rests, lambda: str(len(seen)))
            trade(w, bots, 40)
            settle(w, bots)
            newer = within(10, "it makes no state that is newer than the one that was of no use", lambda: (got := answer(question(0, state)))[2] and got)[0]
            assert newer > state, f"asked for a newer one than {state}, it gives {newer}"
        return f"{size} bytes at record {state}, then one at record {newer}"


def spoiled(a):
    with world(False, a.seed, gate_options=OFTEN) as w:
        give = w.gives[0]
        w.kill(w.gate, 0)
        w.start_gate(0, "--give-port", give)
        bots = [Bot(w, user, a.seed) for user in TRADERS]
        file = w.streams(0) / "messages"
        # The newest block that somebody asked for is still in memory. So there have to be more of them.
        within(60, "there are not enough messages", lambda: trade(w, bots, 20) or w.listener.next > 1200)
        with socket.create_connection(("127.0.0.1", give), 5) as s:  # So that there is a state that names the bad block.
            within(10, "it never makes a state", lambda: s.sendall(question(0, 0)) or time.sleep(0.05) or w.newest_state(0))
        settle(w, bots)
        name, count = w.listener.session, w.listener.next - 1
        before, told = ask_all(w, 0, name, count), {user: raw(w, user) for user in ("ALPHA", "DELTA")}
        data = bytearray(file.read_bytes())
        for at in range(100, len(data), 1000):
            data[at] ^= 1
        with file.open("r+b") as f:
            f.write(data)
        within(20, "it starts again and again, and never makes the bad messages new:", lambda: w.has_the_day(0), lambda: str(w.said(0).count("are damaged. It starts again")))
        assert ask_all(w, 0, name, count) == before, "the public hears something else than before"
        same_story(w, told, 0)
        assert "messages on the disk are damaged. It starts again" in w.said(0), "nobody noticed the bad bytes, so this test looked at nothing"
        settle(w, bots)
        return f"{len(data) // 1000} bad bytes, and {count} messages are the same as before"


def gap(a):
    with world(False, a.seed, options=ONE, gate_options=OFTEN) as w:
        bots = [Bot(w, user, a.seed) for user in TRADERS]
        trade(w, bots, 40)
        settle(w, bots)
        file = reads(w, 0)
        w.gate[0].send_signal(signal.SIGSTOP)
        within(60, "the log forgets nothing", lambda: w.native_flood(FILE) or w.log_begins(0) > file + 1)
        assert "starts again" not in w.said(0)
        w.gate[0].send_signal(signal.SIGCONT)
        within(10, "it does not say that the log has lost what comes next, but", lambda: "the log can not be read on from here. It starts again" in w.said(0) or w.gate[0].poll() is not None, lambda: w.said(0)[-300:])
        within(10, "it does not say why it stays closed, but", lambda: "It stays closed" in w.said(0) or w.gate[0].poll() is not None, lambda: w.said(0)[-300:])
        time.sleep(0.2)
        assert w.gate[0].poll() is None, f"it ended by itself with {w.gate[0].poll()}: {w.said(0)[-300:]}"
        assert refused(w.soup[0]), "it lets clients in without the day"
        return f"it was in file {file}, and the log began with {w.log_begins(0)}. It began again, and said why it stays closed"


def hole(a):
    with world(True, a.seed, options=TWO, gate_options=OFTEN) as w:
        bots = [Bot(w, user, a.seed) for user in TRADERS]
        trade(w, bots, 40)
        w.whole()
        i = 1 - w.led()  # The clients need the gateway of the other one meanwhile.
        within(60, "no state", lambda: w.newest_state(i) or w.native_flood(FILE // 2))
        w.away[i] = float("inf")  # Nobody starts it again before we do.
        w.kill(w.gate, i)
        file = w.file_of_state(i) + 1  # Its state goes on from there or from just before it.
        within(60, "the other gateway has no state from after that file", lambda: w.file_of_state(1 - i) > file or w.native_flood(FILE // 2))
        w.whole()
        trade(w, bots, 40)  # The load is in a stock that is not in ITCH here. So these are the messages from after the bad record.
        settle(w, bots)
        assert w.log_begins(i) < file, "the log has forgotten where its state goes on, so this test looks at nothing"
        with (w.dir / str(i) / f"R-{file:08}.log").open("r+b") as f:
            f.seek(1 << 18)
            some = f.read(1000)
            f.seek(1 << 18)
            f.write(bytes(b ^ 1 for b in some))
        w.start_gate(i)
        name, count = w.listener.session, w.listener.next - 1
        within(20, "it comes to the same bad record again and again:", lambda: w.has_the_day(i, count), lambda: f"{w.said(i).count('It starts again')} times")
        assert "the log can not be read on from here. It starts again" in w.said(i), "it never came to the bad record, so this test looked at nothing"
        settle(w, bots)
        assert ask_all(w, i, name, count) == ask_all(w, 1 - i, name, count), "the two machines tell the public different things"
        return f"file {file} is damaged, and the gateway went on after it with a state of the other one"


def another(a):
    """Two machines with one exchange each. The log of the second begins as that of the first and is longer. Then the first gets it."""
    with world(False, a.seed, options=ONE, gate_options=OFTEN) as w:
        bots = [Bot(w, user, a.seed) for user in TRADERS]
        trade(w, bots, 60)
        settle(w, bots)
        before = {user: raw(w, user) for user in ("ALPHA", "DELTA")}
        w.kill(w.gate, 0)
        w.kill(w.up, 0)
        shutil.copytree(w.dir / "0", w.dir / "1")
        w.start_gate(0, "--give-port", w.gives[0], "--other", w.gives[1])
        within(10, "the first gateway does not read its log", lambda: w.has_the_day(0))
        file = reads(w, 0)
        # The second goes on alone, with the ports of the first exchange.
        w.start(1)
        w.start_gate(1, "--give-port", w.gives[1], "--other", w.gives[0])
        w.native[0], w.repair[0], was = w.native[1], w.repair[1], (w.native[0], w.repair[0])
        within(60, "the log of the second forgets nothing", lambda: w.native_flood(FILE) or w.log_begins(1) > file + 1)
        w.native[0], w.repair[0] = was
        within(20, "the second gateway saves nothing", lambda: w.newest_state(1) >= first_number(w, 1) or w.native_flood(0))
        w.kill(w.up, 1)
        # The first has read all of its log, and waits for more. All of that goes, and nothing says that it goes on elsewhere.
        for old in (*(w.dir / "0").glob("V-*.log"), *(w.dir / "0").glob("V-*.snapshot")):
            old.unlink()
        for new in sorted((*(w.dir / "1").glob("V-*.snapshot"), *(w.dir / "1").glob("V-*.log")), reverse=True):
            shutil.copy(new, w.dir / "0" / "new")
            (w.dir / "0" / "new").rename(w.dir / "0" / new.name)
        within(10, "it waits for ever at the end of a log that is gone. It said", lambda: "It starts again" in w.said(0), lambda: w.said(0)[-300:])
        w.start(0)
        w.machines = range(1)
        w.wait("the gateway to have the day of the new log", lambda: w.has_the_day(0), 20)
        same_story(w, before, 0)
        settle(w, bots)
        assert "blocks of messages from the other gateway" in w.said(0)
        return f"it was at the end of file {file}, and the new log begins with {w.log_begins(0)}"



def rested(a, quiet=20):
    with world(False, a.seed, options=ONE) as w:
        bots = [Bot(w, user, a.seed) for user in TRADERS]
        trade(w, bots, 40)
        settle(w, bots)
        within(30, "it never saves", lambda: w.native_flood(FILE) or w.newest_state(0))
        settle(w, bots)
        before, state, file = {user: raw(w, user) for user in TRADERS}, w.newest_state(0), used(w, 0)
        time.sleep(quiet)
        began = time.monotonic()
        while used(w, 0) < file + KEEP + 4:
            w.native_flood(FILE)
            within(20, "the gateway does not keep up", lambda: reads(w, 0) >= used(w, 0) - 1)
            time.sleep(0.5)  # A state is saved in a small part of this.
        took, saved, files = time.monotonic() - began, w.newest_state(0) > state, used(w, 0) - file
        settle(w, bots)
        w.kill(w.gate, 0)
        w.start_gate(0)
        opens = lambda: w.has_the_day(0)  # noqa: E731
        try:
            within(20, "", opens)
        except AssertionError:
            raise AssertionError(f"after {quiet} s of quiet {files} files of the log were full in {took:.0f} s, {'a' if saved else 'and no'} state was saved, and the gateway never opens again: {w.said(0)[-120:]}") from None
        assert saved, f"after {quiet} s of quiet {files} files of the log were full in {took:.0f} s, and no state was saved"
        same_story(w, before, 0)
        return f"{files} files of the log were full in {took:.0f} s, and there was a state to go on from"


def used(w, i):
    """The newest file of the log with something in it."""
    newest = 0
    for p in (w.dir / str(i)).glob("[VR]-????????.log"):
        with contextlib.suppress(FileNotFoundError), p.open("rb") as f:  # An old one can go while we look.
            if f.read(8) != bytes(8):
                newest = max(newest, int(p.name[2:10]))
    return newest


def file_of(state):
    return int.from_bytes(state.read_bytes()[12:20], "little")


def first_number(w, i):
    """Of the first record that the log of machine i has."""
    while True:
        try:
            with min((w.dir / str(i)).glob("[VR]-????????.log")).open("rb") as f:
                return int.from_bytes(f.read(16)[8:], "little")
        except FileNotFoundError:  # It was deleted while we looked, so another one is the first now.
            pass


def bounds(w, i):
    """The first file of the log, and the one that the older snapshot goes on from. What is before that is for others."""
    folder = w.dir / str(i)
    first = min(int(p.name[2:10]) for p in folder.glob("[VR]-????????.log"))
    with contextlib.suppress(FileNotFoundError):
        found = sorted(folder.glob("*.snapshot"))
        if len(found) == 2:
            return first, int.from_bytes(found[0].read_bytes()[12:20], "little")
    return first, None


def keeps_so_much(w):
    for i in w.machines:
        w.kill(w.gate, i)  # They are away. The log knows nothing of that.

    def right():
        """Each file is 1 MB. A file goes only if more than KEEP of them are left before the one that a start needs."""
        w.native_flood(FILE)
        time.sleep(0.2)
        for i in w.machines:
            first, needed = bounds(w, i)
            if needed is None or first == 1:
                return False
            assert needed - first >= KEEP, f"machine {i} has only {needed - first} MB of old log for a gateway, and not {KEEP}"
            if needed - first > KEEP:  # Perhaps somebody was reading. It goes with the next one then.
                return False
        return True

    within(60, "a machine keeps more old log than it should. The first file and the first that it needs:", right, lambda: str([bounds(w, i) for i in w.machines]))
    return f"{[bounds(w, i) for i in w.machines]}: the first file of the log, and the first that a start needs"


def room(a):
    with world(False, a.seed, options=ONE) as w:
        return keeps_so_much(w)


def room_two(a):
    with world(True, a.seed, options=TWO) as w:
        w.whole()
        return keeps_so_much(w)


TESTS = {t.__name__: t for t in (saves, unsaved, asked, spoiled, gap, hole, another, rested, room, room_two)}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("which", nargs="*", default=list(TESTS))
    parser.add_argument("--seed", type=int, default=1)
    a = parser.parse_args()
    failed = []
    for which in a.which:
        began = time.monotonic()
        try:
            said = TESTS[which](a)
            print(f"ok   {which}: {said} ({time.monotonic() - began:.1f} s)", flush=True)
        except Exception:  # The others are still worth knowing.
            traceback.print_exc()
            print(f"FAIL {which}", flush=True)
            failed.append(which)
    sys.exit(len(failed) > 0)


if __name__ == "__main__":
    main()
