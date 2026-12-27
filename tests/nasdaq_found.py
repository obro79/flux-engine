"""What was once found in the gateway for Nasdaq's formats, on the real programs. Each of these failed before.

    python3 tests/nasdaq_found.py                 all, under a minute
    python3 tests/nasdaq_found.py poison clock    only these

    poison    two machines. Records that no gateway writes get into the log, and both gateways go on, also from the start
    one_firm  the setup changes, and a firm would have a second account. Its orders could trade with each other
    next_day  the day is over, and everything starts again in the same folders. The gateway has to say why nobody can trade
    clock     a machine whose clock is an hour ahead leads for a moment. Time stands still for that hour, and the gateway says so
"""

import itertools
import socket
import struct
import sys
import time

import nasdaq_trade as trade

COMMAND = struct.Struct("<qQQ8sIIHBBHH")  # Command in match.hpp: t id target wish price quantity trader act side stock magic
GATE, DAY, ACCOUNT, ENTER, OUTSIDE = 8, 9, 11, 14, 0x3245


def command(act, text, id=0, trader=0, stock=0, price=0, quantity=0, side=0):
    """A command with its text behind it, as a gateway writes it (with_text in venue_proto.hpp)."""
    text = struct.pack("<H", len(text)) + text
    pieces = [text[i : i + 46].ljust(46, b"\0") + struct.pack("<H", 0x3254) for i in range(0, len(text), 46)]
    return COMMAND.pack(0, id, 0, bytes([len(pieces)]) + bytes(7), price, quantity, trader, act, side, stock, OUTSIDE) + b"".join(pieces)


def stamp(name, n, ahead=0):
    return struct.pack("<qqQ", time.time_ns() + ahead * 10**9, name, n)


def as_gateway(x, i, *make):
    """Says it is the gateway of machine i, sends what the functions in `make` give, and is gone. The real one then comes back."""
    clock = getattr(time, "CLOCK_BOOTTIME", None) or time.CLOCK_MONOTONIC_RAW  # As now_ns() does. The highest name wins.
    name = time.clock_gettime_ns(clock)
    with socket.create_connection(("127.0.0.1", x.native[i])) as s:
        s.sendall(COMMAND.pack(0, name, 0, bytes(8), 0, 0, 0, GATE, 0, 0, OUTSIDE))
        s.settimeout(5)
        assert len(s.recv(88, socket.MSG_WAITALL)) == 88  # The welcome.
        s.sendall(b"".join(f(name, n + 1) for n, f in enumerate(make)))
        time.sleep(0.3)


numbers = itertools.count(1)


def accepted(x, session, side="B", price=5000):
    """Sends an order with a new number, and gives the time of its answer in seconds."""
    number, end = next(numbers), time.monotonic() + 10
    session.last_ref[0] = number - 1
    session.enter(side, 100, "AAPL", price)
    while True:
        for _, name, f in session.poll(0.1):
            if name == "Order Accepted" and f["user_ref_num"] == number:
                return f["timestamp"] / 1e9
        assert time.monotonic() < end, f"no answer: {x.log()}"


def poison(x):
    trade.log_in(x, x.session("ALPHA"))
    x.whole()
    named = b"O" + struct.pack(">I", 1) + b"B" + struct.pack(">I", 5) + b"AAPL    " + struct.pack(">Q", 1000) + b"0APNN" + b" " * 14 + b"\0\0"
    as_gateway(
        x, x.led(),
        lambda name, n: command(ACCOUNT, stamp(name, n) + b"short", trader=50),
        lambda name, n: command(ENTER, stamp(name, n) + named, id=1, trader=50, stock=1, price=1000, quantity=5),
        lambda name, n: command(ACCOUNT, b"", trader=51),
        lambda name, n: command(DAY, struct.pack("<qqQ", -(2**63), name, n) + bytes(24)),
    )  # fmt: skip
    for _ in range(2):  # With the log as it is now, and then from its first record.
        for i in x.machines:
            assert x.gate[i].poll() is None, f"the gateway of machine {i} died of a record: {x.log()}"
        session = x.session("ALPHA")
        trade.log_in(x, session)
        accepted(x, session)
        for i in x.machines:
            x.kill(x.gate, i)
            for state in (x.dir / str(i) / "streams").glob("state-*"):
                state.unlink()
            x.start_gate(i)
        time.sleep(1)


def one_firm(x):
    alpha = x.session("ALPHA")
    trade.log_in(x, alpha)
    accepted(x, alpha, "S")
    was = dict(trade.USERS)
    try:
        del trade.USERS["ALPHA"]
        trade.USERS["ECHO"] = 60, "echo", "FRMA"
        x.new_setup()
        x.wait("the gateway to say why", lambda: "can not be ECHO of FRMA" in x.log(2000))
        time.sleep(0.5)
        echo = x.session("ECHO")
        try:
            echo.login()
            raise AssertionError("FRMA has two accounts")
        except (ConnectionError, PermissionError):
            pass
        # Whoever has the setup can still cancel what ALPHA has in the book.
        assert "ALPHA is not in the setup any more, and has 1 orders" in x.log(2000)
        trade.USERS.pop("ECHO")
        trade.USERS["ALPHA"] = was["ALPHA"][0], "other", "FRMA"
        x.new_setup()
        time.sleep(0.3)
        again = x.session("ALPHA")
        again.login()
        again.send("Mass Cancel Request", user_ref_num=1000, firm="FRMA", symbol="")
        while not again.messages or again.messages[-1][1] != "Order Canceled":
            again.poll(0.1)
    finally:
        trade.USERS.clear()
        trade.USERS.update(was)


def next_day(x):
    trade.log_in(x, x.session("ALPHA"))
    x.ended = True
    x.new_setup()
    time.sleep(1.5)  # Longer than the session lasts after the day.
    x.ended = False
    x.write_setup()
    x.kill(x.gate, 0), x.kill(x.up, 0)
    x.start(0), x.start_gate(0)
    x.wait("the gateway to say why", lambda: "The next day needs new folders" in x.log(2000))


def clock(x):
    def time_of_an_answer():
        session = x.session("ALPHA")
        trade.log_in(x, session)
        return accepted(x, session)

    before, began = time_of_an_answer(), time.monotonic()
    as_gateway(x, 0, lambda name, n: command(DAY, stamp(name, n, ahead=3600)))
    after = time_of_an_answer()
    assert after >= before + 3600, "that clock was not believed"
    if after < 24 * 3600:  # Shortly before midnight it is another day.
        x.wait("the gateway to say so", lambda: "All messages have that time" in x.log(2000))
    time.sleep(1)
    assert after <= time_of_an_answer() < before + 3600 + time.monotonic() - began + 1, "the time went back, or on"


WHAT = {"poison": True, "one_firm": False, "next_day": False, "clock": False}


def main():
    for which in sys.argv[1:] or WHAT:
        x = trade.Exchange(WHAT[which], 1, linger=300 if which == "next_day" else 10_000)
        fine = False
        try:
            globals()[which](x)
            x.alive()
            print(f"ok   {which}", flush=True)
            fine = True
        finally:
            x.close(keep=not fine)


if __name__ == "__main__":
    main()
