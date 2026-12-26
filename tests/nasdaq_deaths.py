"""Attacks on the exchange behind Nasdaq's formats: the real programs, and clients who are not nice.

    python3 tests/nasdaq_deaths.py               everything below, about six minutes
    python3 tests/nasdaq_deaths.py steps twins   only these

    steps    one short story of 29 messages, told again and again. Each time `venue` dies at another command: before
             it is in the log, after that, or after the answers. Or nasdaq_gate dies after another message. Every
             client and the public must hear the story that is told when nothing dies, only at other times.
    takeover the same story on two machines. The one that leads dies after each message, and in half of the runs its
             disk is lost too. Then the other one tells the story, and the first one when it is back
    numbers  logins that ask for every number there is and for some beyond the end, with each way to name the session
    twins    two programs with one login throw each other out all the time and send the same orders
    again    a client who sends the whole day again, five times over, and hears nothing new
    mute     one who sends and never reads, first orders and then nonsense. Nobody else notices
    ending   the session ends while everybody goes on asking for something
    frozen   nasdaq_trade.py on two machines, where the leading exchange, its gateway or both stand still for a while
"""

import argparse
import random
import shutil
import signal
import socket
import struct
import subprocess
import threading
import time

import nasdaq_trade as trade
from nasdaq_reference import decode, encode
from nasdaq_trade import USERS, Exchange, ask_all, log_in, raw


class One(Exchange):
    """One exchange. It can be told to kill itself at an exact point."""

    def __init__(self, die_at="", die_on=0, **more):
        self.die = [] if not die_at else ["--die-at", die_at, "--die-on", str(die_on)]
        super().__init__(False, 1, **more)

    def start(self, i, *_):
        self.up[i] = subprocess.Popen(
            [str(x) for x in [trade.BUILD / "venue", "--file-mb", 1, "--dir", self.dir / "0", "--port", self.native[0], "--repair-port", self.repair[0], "--feed-port-a", self.old_lines[0],
                              "--feed-port-b", self.old_lines[1], *self.die]], stderr=self.errors[0], stdout=subprocess.DEVNULL)  # fmt: skip
        self.die = []

    def tend(self):
        """Whatever is dead comes back."""
        if self.up[0].poll() is not None:
            self.was_killed(self.up, 0)
            self.start(0)
        if self.gate[0].poll() is not None:
            self.was_killed(self.gate, 0)
            self.start_gate(0)


def plain(stream):
    """What was said, without when."""
    return [(name, {k: v for k, v in f.items() if k != "timestamp"}) for name, f in stream]


def heard(exchange, user):
    return plain(decode("ouch_out", m) for m in raw(exchange, user))


def public(exchange, i=0):
    """All that ITCH said so far, asked for at machine i. Its last answer says where the end is."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(0.1)
    session = exchange.listener.session
    while session is None:
        exchange.listener.poll(0.05)
        session = exchange.listener.session
    n, quiet = 1, 0
    while quiet < 3:
        exchange.tend()
        s.sendto(encode("mold", "Request Packet", dict(session=session, sequence_number=n, requested_message_count=1000)), ("127.0.0.1", exchange.asks[i]))
        try:
            n += len(decode("mold", s.recv(65536), "Downstream Packet")[1]["messages"])
            quiet = 0
        except TimeoutError:  # There is no such message, or a program is only now coming back.
            quiet += 1
    return plain(decode("itch", m) for m in ask_all(exchange, i, session, n - 1))


# Who sends what. A piece is sent in one go, and the next one waits for all its answers.
ORDER = dict(time_in_force="0", display="Y", capacity="P", intermarket_sweep_eligibility="N", cross_type="N", cl_ord_id="x", symbol="AAPL")
CHANGE = dict(time_in_force="0", display="Y", intermarket_sweep_eligibility="N", cl_ord_id="y")


def enter(ref, side, quantity, price, **more):
    return "Enter Order", ORDER | dict(user_ref_num=ref, side=side, quantity=quantity, price=price) | more


def replace(old, ref, quantity, price, **more):
    return "Replace Order Request", CHANGE | dict(orig_user_ref_num=old, user_ref_num=ref, quantity=quantity, price=price) | more


STORY = [
    ("ALPHA", [enter(1, "B", 100, 1000), enter(2, "B", 100, 1000), enter(5, "B", 70, 990), replace(1, 6, 90, 1000), enter(7, "S", 10, 1010, symbol="MSFT")]),
    ("BRAVO", [enter(1, "S", 130, 1000), enter(2, "S", 40, 1020, display="A"), replace(2, 3, 50, 1015), ("Cancel Order Request", dict(user_ref_num=3, quantity=20))]),
    ("ALPHA", [enter(8, "B", 30, 1015, time_in_force="3"), enter(9, "B", 5, 1015, symbol="NOSUCH"), ("Cancel Order Request", dict(user_ref_num=5, quantity=30)), enter(10, "B", 9, 1005, appendage=[["PostOnly", "P"]])]),
    ("BRAVO", [enter(4, "S", 200, 990), replace(4, 5, 220, 1003), replace(5, 6, 210, 1005), ("Modify Order Request", dict(user_ref_num=6, side="T", quantity=200))]),
    ("ALPHA", [enter(1, "B", 3, 1100, appendage=[["UserRefIdx", 3]]), enter(2, "B", 4, 1100, appendage=[["UserRefIdx", 3], ["GroupID", 7]], symbol="MSFT"),
               ("Disable Order Entry Request", dict(user_ref_num=20, firm="FRMA")), enter(21, "B", 1, 1000), ("Enable Order Entry Request", dict(user_ref_num=22, firm="FRMA")), enter(23, "B", 1, 1000)]),
    ("BRAVO", [enter(7, "S", 8, 2000), enter(8, "B", 8, 500), ("Mass Cancel Request", dict(user_ref_num=9, firm="FRMB", symbol="AAPL")), enter(10, "S", 1, 1000)]),
    ("ALPHA", [enter(24, "B", 2, 1001), enter(25, "S", 1, 1001)]),
]  # fmt: skip


def tell(exchange, trouble=lambda sent: None):
    """The story, whatever happens to the programs. Returns what everybody heard."""
    who = {user: exchange.session(user) for user in ("ALPHA", "BRAVO")}
    for s in who.values():
        exchange_log_in(exchange, s)
    sent, end = 0, time.monotonic() + 30
    for user, messages in STORY:
        s, first = who[user], True
        while first or s.pending:
            try:
                if first:
                    first = False
                    for name, fields in messages:
                        sent += 1
                        s.pending[name, dict(fields.get("appendage", [])).get("UserRefIdx", 0), fields["user_ref_num"]] = fields
                    for n, (name, fields) in enumerate(messages, sent - len(messages) + 1):
                        s._send(name, fields)
                        trouble(n)
                s.poll(0.02)
            except ConnectionError:
                exchange_log_in(exchange, s)
            assert time.monotonic() < end, f"no answer to {s.pending}: {exchange.log()}"
    # Everybody asks for everything a second time. Nothing more may come than there should be.
    out = {}
    for user, s in who.items():
        fresh = exchange.session(user)
        exchange_log_in(exchange, fresh)
        quiet = 0
        while quiet < 3:
            quiet += 1
            for x in fresh, s:
                try:
                    if x is fresh or x.next < fresh.next:
                        quiet = 0 if x.poll(0.02) else quiet
                except ConnectionError:
                    exchange_log_in(exchange, x)
                    quiet = 0
            if s.next < fresh.next:
                quiet = 0
        out[user] = plain((n, f) for _, n, f in fresh.messages)
        assert plain((n, f) for _, n, f in s.messages) == out[user] and not s.problems, f"{user} heard something else at first: {s.problems[:3]}"
        fresh.close()
    return out | {"everybody": public(exchange, next((i for i, p in exchange.gate.items() if p.poll() is None), 0))}


def exchange_log_in(exchange, s):
    end = time.monotonic() + 20
    while True:
        exchange.tend()
        try:
            return s.login(1)
        except ConnectionError as error:
            assert time.monotonic() < end, f"can not log in: {error}: {exchange.log()}"
            time.sleep(0.01)


def steps(rnd, seconds):
    def once(name, trouble=None, **die):
        exchange, fine = One(**die), False
        try:
            got = tell(exchange, (lambda n: trouble(exchange, n)) if trouble else lambda n: None)
            if name:
                for who, said in truth.items():
                    different = next((i for i, (a, b) in enumerate(zip(said, got[who])) if a != b), min(len(said), len(got[who])))
                    assert said == got[who], f"{name}: message {different + 1} for {who} is {got[who][different:][:1]} and not {said[different:][:1]}"
            fine = True
            return got, exchange.dir
        finally:
            exchange.close(keep=not fine)

    truth, _ = once("")
    messages = sum(len(m) for _, m in STORY)
    # The start of the session, the setup of the day, OpenDay, the 29 messages.
    commands = 1 + 1 + len(trade.STOCKS) + len(USERS) + 1 + messages
    for point in ("before-log", "after-log", "after-send"):
        for n in range(1, commands):
            once(f"venue dies {point} {n}", die_at=point, die_on=n)

    def gone(at, wait):
        def f(exchange, n):
            if n == at:
                time.sleep(wait)
                exchange.kill(exchange.gate, 0)

        return f

    for n in range(1, messages + 1):
        for wait in (0, rnd.uniform(0, 0.003)):
            once(f"nasdaq_gate dies after message {n} and {wait:.4f} s", gone(n, wait))
    print(f"ok   steps: {len(truth['ALPHA'])} + {len(truth['BRAVO'])} answers and {len(truth['everybody'])} public messages, the same after a death at each of {3 * (commands - 1) + 2 * messages} points")


def takeover(rnd, seconds):
    def once(at, wait, blank):
        exchange, fine = Exchange(True, 1), False
        dead = []

        def dies(n):
            if n == at:
                time.sleep(wait)
                dead.append(exchange.led())
                exchange.kill(exchange.up, dead[0])
                exchange.kill(exchange.gate, dead[0])

        try:
            exchange.whole()
            got = tell(exchange, dies)
            for i in dead:
                if blank:
                    shutil.rmtree(exchange.dir / str(i))
                exchange.start(i, *["--rejoin", "yes"] * blank)
                exchange.start_gate(i)
                exchange.whole()
                end = time.monotonic() + 10
                while len(back := public(exchange, i)) < len(got["everybody"]) and time.monotonic() < end:
                    pass
                assert back == got["everybody"], f"machine {i} is back and tells another story: {len(back)} messages"
                exchange.kill(exchange.up, 1 - i)
                exchange.kill(exchange.gate, 1 - i)
                for user in ("ALPHA", "BRAVO"):
                    assert heard(exchange, user) == got[user], f"machine {i} is back and tells {user} another story"
            fine = True
            return got
        finally:
            exchange.close(keep=not fine)

    truth, messages = once(0, 0, False), sum(len(m) for _, m in STORY)
    for n in range(1, messages + 1):
        got = once(n, rnd.choice([0, rnd.uniform(0, 0.03)]), n % 2 == 0)
        for who in truth:
            assert got[who] == truth[who], f"the leader dies after message {n}, and {who} hears another story: {got[who]}"
    print(f"ok   takeover: the same story after the death of the leader at each of {messages} points, on both machines")


def ask(exchange, i, session, number, user="ALPHA", wait=0.1):
    """One login by hand. What came back: (kind of answer, session, number, messages), or None for nothing at all."""
    with socket.create_connection(("127.0.0.1", exchange.soup[i]), 2) as s:
        s.sendall(encode("soup", "Login Request Packet", dict(username=user, password=USERS[user][1], requested_session=session, requested_sequence_number=number)))
        s.settimeout(wait)
        data = b""
        try:
            while more := s.recv(1 << 16):
                data += more
        except (TimeoutError, ConnectionError):
            pass
    packets = []
    while len(data) >= 2:
        n = struct.unpack(">H", data[:2])[0]
        packets.append(data[2 : 2 + n])
        data = data[2 + n :]
    if not packets:
        return None
    first = packets[0]
    said = [p[1:] for p in packets if p[:1] == b"S"]
    return first[:1].decode(), first[1:11].decode().strip(), int(first[11:31]) if first[:1] == b"A" else first[1:].decode(), said


def numbers(rnd, seconds):
    for two in (False, True):
        exchange, fine = Exchange(two, 1), False
        try:
            bots = [trade.Bot(exchange, user, 1) for user in USERS]
            end = time.monotonic() + 3
            while time.monotonic() < end:
                for b in bots:
                    b.step()
                exchange.listener.poll()
            trade.settle(exchange, bots)
            for b in bots:
                b.session.close()
            for _ in range(2 if two else 1):  # Both machines, one after the other.
                i = exchange.leader() if two else 0
                all_of_it, name = raw(exchange, "ALPHA"), bots[0].session.session
                last = len(all_of_it)
                asked = sorted({*range(0, 12), *range(last - 12, last + 5), *rnd.sample(range(1, last), 20), 2**40, 10**19, 10**20 - 1})
                results = {}

                def look(some, results=results, i=i):
                    for number, session in some:
                        results[number, session] = ask(exchange, i, session, number)

                todo = [(n, s) for n in asked for s in ("", name, "OTHER")]
                # One at a time for each account, or they would throw each other out.
                look(todo)
                for (number, session), got in results.items():
                    where = f"machine {i}, number {number} of session {session!r}: {str(got)[:200]}"
                    if session == "OTHER":
                        assert got == ("J", "S", "S", []), where
                    elif number > last + 1 and session and two:
                        assert got is None, where  # Another machine can know more.
                    else:
                        begins = max(last, 1) if number == 0 else min(number, last + 1)
                        assert got[:3] == ("A", name, begins) and got[3] == all_of_it[begins - 1 :], where
                if two and _ == 0:
                    exchange.kill(exchange.up, i)
                    exchange.kill(exchange.gate, i)
                    exchange.wait("the other machine to lead", lambda: exchange.gate[1 - i].poll() is None and raw(exchange, "ALPHA") == all_of_it)
                    exchange.leader = lambda i=i: 1 - i
            print(f"ok   numbers: {len(todo)} logins to {'each of two machines' if two else 'one exchange'}, {last} messages")
            fine = True
        finally:
            exchange.close(keep=not fine)


def twins(rnd, seconds):
    """Both send the same orders, so whichever is heard, each is done once."""
    exchange, fine = Exchange(False, 1, cut=5000), False
    count, problems, skipped = 300, [], []
    try:
        log_in(exchange, first := exchange.session("ALPHA"))
        log_in(exchange, other := exchange.session("BRAVO"))
        orders = [enter(n, rnd.choice("BS"), rnd.randint(1, 50), 1000 + rnd.randint(-3, 3)) for n in range(1, count + 1)]
        first.close()

        def twin(me):
            s, r = exchange.session("ALPHA"), random.Random(me)
            end = time.monotonic() + 60
            try:
                while True:
                    try:
                        s.login(1)
                        # Two or three, then it waits a moment. The other one comes in and throws this one out.
                        for ref in range(s.last_ref.get(0, 0) + 1, count + 1):
                            if ref <= s.last_ref.get(0, 0):
                                skipped.append(ref)
                                continue  # The other one's, and its answer has come meanwhile. A repeat gets none.
                            s.pending["Enter Order", 0, ref] = orders[ref - 1][1]
                            s._send(*orders[ref - 1])
                            s.poll(r.uniform(0, 0.004))
                        while s.pending:
                            s.poll(0.02)
                            assert time.monotonic() < end, f"no answer to {s.pending}"
                        return problems.extend(s.problems[:3])
                    except ConnectionError:
                        s.pending.clear()
                        time.sleep(r.uniform(0, 0.02))
                    assert time.monotonic() < end, "the twins never get through"
            except Exception as error:  # noqa: BLE001  The main thread says it.
                problems.append(repr(error))

        both = [threading.Thread(target=twin, args=(i,)) for i in range(2)]
        for t in both:
            t.start()
        n = 0
        while any(t.is_alive() for t in both):  # Somebody trades with them.
            try:
                if len(other.pending) < 5:
                    n += 1
                    other.enter(rnd.choice("BS"), rnd.randint(1, 50), "AAPL", 1000 + rnd.randint(-3, 3))
                other.poll(0.005)
            except ConnectionError:
                log_in(exchange, other)
            exchange.listener.poll()
        assert not problems, problems
        while other.pending:
            try:
                other.poll(0.02)
            except ConnectionError:
                log_in(exchange, other)
        said = heard(exchange, "ALPHA")
        accepted = [f for n, f in said if n == "Order Accepted"]
        assert [f["user_ref_num"] for f in accepted] == list(range(1, count + 1)), "an order was skipped or done twice"
        for f, (_, asked) in zip(accepted, orders):
            assert (f["side"], f["quantity"], f["price"]) == (asked["side"], asked["quantity"], asked["price"]), f"{f} is not {asked}"
        last = exchange.session("ALPHA")
        log_in(exchange, last)
        while last.next <= len(said):
            try:
                last.poll(0.02)
            except ConnectionError:
                log_in(exchange, last)

        class Both:
            def __init__(self, session):
                self.session = session

            def step(self, quiet=True):
                try:
                    self.session.poll()
                except ConnectionError:
                    log_in(exchange, self.session)

        trade.settle(exchange, [Both(last), Both(other)])
        trade.compare(exchange, [Both(last), Both(other)])
        print(f"ok   twins: {count} orders from two programs with one login, each done once, against {n} from somebody else. {len(skipped)} times the answer was there before the order was sent")
        fine = True
    finally:
        exchange.close(keep=not fine)


def again(rnd, seconds):
    exchange, fine = Exchange(False, 1), False
    try:
        bots, wrote = [trade.Bot(exchange, user, 3) for user in USERS], []
        me = bots[0].session
        send = me._send
        me._send = lambda name, fields: (wrote.append((name, fields)), send(name, fields))
        end = time.monotonic() + 4
        while time.monotonic() < end:
            for b in bots:
                b.step()
            exchange.listener.poll()
        trade.settle(exchange, bots)
        before, prices = heard(exchange, "ALPHA"), exchange.listener.next
        # These have no number, so they can not be told from new ones. The first is a question, and
        # the second can be done as often as one likes.
        wrote = [(n, f) for n, f in wrote if n not in ("Account Query Request", "Modify Order Request")]
        exchange.tend()
        for _ in range(5):
            log_in(exchange, me)
            for name, fields in wrote:
                send(name, fields)
                me.poll()
        me.send("Account Query Request")
        while me.pending:
            me.poll(0.02)
        assert heard(exchange, "ALPHA")[:-1] == before, "something was done a second time"
        exchange.listener.poll(0.3)
        assert exchange.listener.next == prices, "the public heard of something new"
        print(f"ok   again: {len(wrote)} requests, sent five more times, and nothing happened")
        fine = True
    finally:
        exchange.close(keep=not fine)


def memory(p):
    return int(subprocess.run(["ps", "-o", "rss=", "-p", str(p.pid)], capture_output=True, text=True).stdout) << 10


def mute(rnd, seconds):
    exchange, fine = Exchange(False, 1), False
    try:
        other = exchange.session("BRAVO", direct=True)
        log_in(exchange, other)
        login = encode("soup", "Login Request Packet", dict(username="ALPHA", password=USERS["ALPHA"][1], requested_session="", requested_sequence_number=1))

        def pack(name, fields):
            return encode("soup", "Unsequenced Data Packet", dict(message=encode("ouch_in", name, fields).hex()))

        s = socket.create_connection(("127.0.0.1", exchange.soup[0]), 5)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        s.sendall(login)
        count = 20_000
        slowest, sent = 0.0, 0
        s.setblocking(False)
        waiting, before = b"", 0
        for kind in ("orders", "nonsense"):
            before = memory(exchange.gate[0])
            end = time.monotonic() + 40
            total = count if kind == "orders" else 60_000_000
            sent = 0
            while sent < total or waiting:
                if not waiting and kind == "orders":
                    waiting = b"".join(pack(*enter(n, "B", 1, 900 + n % 90)) for n in range(sent + 1, sent + 501))
                    sent += 500
                elif not waiting:
                    waiting = b"\0\1U" * 20_000
                    sent += len(waiting)
                try:
                    waiting = waiting[s.send(waiting) :]
                except BlockingIOError:
                    time.sleep(0.001)
                if rnd.random() < 0.05:
                    at = time.monotonic()
                    other.enter("B", 1, "MSFT", 1000)
                    while other.pending:
                        other.poll(0.5)
                    slowest = max(slowest, time.monotonic() - at)
                assert time.monotonic() < end, f"he can not send {kind} any more"
            grown = memory(exchange.gate[0]) - before
            assert grown < 60 << 20 or kind == "orders", f"{kind} from somebody who never reads take {grown >> 20} MB"
        s.close()
        said = []
        while len(said) < count + 1:
            said = heard(exchange, "ALPHA")
        assert [f["user_ref_num"] for n, f in said if n == "Order Accepted"] == list(range(1, count + 1))
        assert slowest < 2, f"somebody else waited {slowest:.1f} s"
        exchange.alive()
        print(f"ok   mute: {count} orders and 60 MB of nonsense from somebody who never reads")
        fine = True
    finally:
        exchange.close(keep=not fine)


def ending(rnd, seconds):
    """The session ends while everybody goes on asking. Each gateway ends it by its own clock."""
    for two in (False, True):
        exchange, fine = Exchange(two, 1, linger=700), False
        try:
            exchange.whole()
            all_of_them = {user: exchange.session(user) for user in USERS}
            for s in all_of_them.values():
                log_in(exchange, s)
            exchange.ended = True
            exchange.new_setup()
            late, end = 0, time.monotonic() + 20
            while not all(s.ended for s in all_of_them.values()):
                for user, s in all_of_them.items():
                    if s.ended:
                        continue
                    try:
                        s.send("Account Query Request")
                        s.enter("B", 1, "AAPL", 1000)
                        s.poll()
                        late += 1
                    except ConnectionError:
                        assert s.ended or not s.problems, s.problems
                        try:
                            s.login(1)
                        except PermissionError as error:  # It ended before he could hear it.
                            assert "S" in str(error), error
                            s.ended = True
                        except ConnectionError:
                            pass
                assert time.monotonic() < end, f"the session does not end: {exchange.log()}"
            time.sleep(1.5)  # The other machine still gets what was sent last.
            exchange.alive()
            print(f"ok   ending: {'two machines' if two else 'one exchange'}, {late} times somebody asked for something until the last moment")
            fine = True
        finally:
            exchange.close(keep=not fine)


def frozen(rnd, seconds):
    asleep, lock = [], threading.Lock()

    def wake():
        with lock:
            while asleep:
                asleep.pop(rnd.randrange(len(asleep))).send_signal(signal.SIGCONT)
                time.sleep(rnd.choice([0, 0.05]))

    def freeze(exchange, r):
        wake()
        if exchange.alone():
            return 0
        i = exchange.led()
        with lock:
            asleep.extend(r.choice([[exchange.up[i]], [exchange.gate[i]], [exchange.up[i], exchange.gate[i]]]))
            for p in asleep:
                p.send_signal(signal.SIGSTOP)
        # By another thread, because the clients may have to wait for it.
        timer = threading.Timer(r.choice([0.02, 0.1, 0.25, 0.4, 1.5]), wake)
        timer.daemon = True
        timer.start()
        return 1

    was = Exchange.back
    Exchange.back = lambda self: (wake(), was(self))
    try:
        trade.run("two machines that stand still", True, rnd.randrange(1000), seconds, freeze, cut=20_000, loss=0.05)
    finally:
        Exchange.back = was
        wake()


TESTS = [steps, takeover, numbers, twins, again, mute, ending, frozen]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("which", nargs="*", default=[t.__name__ for t in TESTS])
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--seconds", type=float, default=20)
    a = parser.parse_args()
    for which in a.which:
        next(t for t in TESTS if t.__name__ == which)(random.Random(a.seed), a.seconds)


if __name__ == "__main__":
    main()
