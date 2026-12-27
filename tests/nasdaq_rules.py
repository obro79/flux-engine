"""What our exchange does with each thing in Nasdaq's order document, asked one by one of the real programs.

    python3 tests/nasdaq_rules.py      about 20 seconds

Then the column "Ours" of NASDAQ-ORDERS.md is read. For each row its first words have to be what was seen here: Same,
Refused with a code, Different, or Never sent. So the table can not say more than this test shows. What only
the rest of the tests show is named at the end of main().
"""

import re
import struct
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import nasdaq_trade

TABLE = Path(__file__).parent.parent / "NASDAQ-ORDERS.md"
MARKET, MARKET_TOO = 0x7FFFFFFF, 2_000_000_000
SAME, DIFFERENT, NEVER = "Same", "Different", "Never sent"
CODES = {"reason": {}, "liquidity": set(), "canceled": set(), "rejected": set(), "event": set(), "state": set(), "types": set()}


def option(tag, value):
    return bytes([1 + len(value), tag]) + value


def appendage(*options, broken=0):
    all = b"".join(options)
    return struct.pack(">H", len(all) + broken) + all


def text(s, size):
    return s.encode().ljust(size)


def enter(ref, side="B", quantity=100, symbol="AAPL", price=1_000_000, tif="0", display="Y", capacity="P", sweep="N", cross="N", name="", *, options=()):
    return b"O" + struct.pack(">IcI", ref, side.encode(), quantity) + text(symbol, 8) + struct.pack(">Q", price) + (tif + display + capacity + sweep + cross).encode() + text(name, 14) + appendage(*options)


def replace(old, ref, quantity=100, price=1_000_000, tif="0", display="Y", sweep="N", name="", *, options=()):
    return b"U" + struct.pack(">IIIQ", old, ref, quantity, price) + (tif + display + sweep).encode() + text(name, 14) + appendage(*options)


def cancel(ref, quantity=0, more=b""):
    return b"X" + struct.pack(">II", ref, quantity) + more


def modify(ref, side, quantity, more=b""):
    return b"M" + struct.pack(">IcI", ref, side.encode(), quantity) + more


def mass(ref, firm, symbol="", *options):
    return b"C" + struct.pack(">I", ref) + text(firm, 4) + text(symbol, 8) + appendage(*options)


def switch(on, ref, firm, *options):
    return (b"E" if on else b"D") + struct.pack(">I", ref) + text(firm, 4) + appendage(*options)


class Asker:
    """One account. ask() sends bytes, and then a question that always has an answer. So whatever comes before
    that answer is all there is, and nothing means nothing."""

    def __init__(self, exchange, user):
        self.exchange, self.firm = exchange, nasdaq_trade.USERS[user][2]
        self.session = exchange.session(user, direct=True)
        nasdaq_trade.log_in(exchange, self.session)
        self.session.problems.clear()  # Nobody listened yet when it first tried.
        self.ref, self.rest = 0, []  # `rest`: came right behind the last answer, so it belongs to the next call.
        while self.session.poll(0.3):
            pass  # After a second login the old answers come again.
        self.hear()

    def next(self):
        self.ref += 1
        return self.ref

    def send(self, *messages):
        for m in messages:
            self.session._write("Unsequenced Data Packet", message=m.hex())

    def hear(self):
        self.send(b"Q")
        out, end = [], time.monotonic() + 10
        while True:
            came, self.rest = self.rest or self.session.poll(0.1), []
            for i, (_, name, f) in enumerate(came):
                if name == "Account Query Response" and not f.get("appendage"):
                    self.free, self.rest = f["next_user_ref_num"], came[i + 1 :]
                    note(out)
                    return out
                out.append((name, f))
            assert time.monotonic() < end, "no answer"

    def ask(self, *messages):
        self.send(*messages)
        return self.hear()

    def orders(self):
        return {ref: o["open"] for (_, ref), o in self.session.orders.items() if o["open"]}

    def clear(self):
        self.ask(mass(self.next(), self.firm))
        assert not self.orders()


def note(messages):
    for name, f in messages:
        CODES["types"].add(name)
        if name in ("Order Canceled", "AIQ Canceled"):
            CODES["canceled"].add(f["reason"])
        if name == "Rejected":
            CODES["rejected"].add(f["reason"])
        if name == "Order Executed":
            CODES["liquidity"].add(f["liquidity_flag"])
        if "order_state" in f:
            CODES["state"].add(f["order_state"])
        if name == "System Event":
            CODES["event"].add(f["event_code"])


def names(messages):
    return [n for n, _ in messages]


def public(exchange):
    """What the public heard since the last call, without the times."""
    out, quiet, listener, end = [], 0, exchange.listener, time.monotonic() + 15
    # Who has heard nothing yet, or knows of something that is missing, waits longer. The first packets went out before
    # there was a listener, and on a busy machine it takes a while to hear of them.
    while quiet < 3 or listener.end == 1 or listener.next < listener.end:
        assert time.monotonic() < end, "the prices do not come"
        new = listener.poll(0.05)
        out += [(n, {k: v for k, v in f.items() if k not in ("timestamp", "tracking_number", "stock_locate")}) for _, n, f in new]
        quiet = 0 if new else quiet + 1
    return out


def table():
    """{(heading, first cell): the last cell} of all the tables that have the column."""
    out, heading = {}, ""
    for line in TABLE.read_text().splitlines():
        if line.startswith("#"):
            heading = line.lstrip("# ")
        elif line.startswith("|") and not line.startswith("|---"):
            cells = [c.strip() for c in re.split(r"(?<!\\)\|", line)[1:-1]]
            if cells[-1] == "Ours":
                ours = True
            elif cells[0].startswith("What is unclear"):
                ours = False
            elif ours:
                out[heading, re.sub(r"`(.*)`", r"\1", cells[0])] = cells[-1]
    return out


def main():
    exchange, fine, seen = nasdaq_trade.Exchange(False, 1, linger=2000), False, {}

    def saw(heading, code, what):
        assert seen.setdefault((heading, code), what) == what, f"{heading} {code}: {what}, and before {seen[heading, code]}"

    try:
        a, b = Asker(exchange, "ALPHA"), Asker(exchange, "BRAVO")
        first = a.session.messages[0]
        assert first[1:2] == ("System Event",) and first[2]["event_code"] == "S"
        CODES["event"].add("S")
        opening = [(n, f.get("event_code") or f.get("stock")) for n, f in public(exchange)]
        assert opening[0] == ("System Event", "O") and opening[-2:] == [("System Event", "S"), ("System Event", "Q")]
        assert opening[1:-2] == [(n, s) for s in nasdaq_trade.STOCKS.values() for n in ("Stock Directory", "Stock Trading Action")]

        # ---- One order, and everything in the answer.
        r = a.next()
        sent = dict(name="Name 1", options=[option(24, b"\0\7"), option(25, b"Y"), option(26, b"ABCD")])
        ((kind, f),) = a.ask(enter(r, "T", 999_999, price=1_073_741_823, capacity="A", **sent))
        assert kind == "Order Accepted" and f["user_ref_num"] == r and f["side"] == "T" and f["quantity"] == 999_999 and f["symbol"] == "AAPL" and f["price"] == 1_073_741_823
        assert (f["time_in_force"], f["display"], f["capacity"], f["intermarket_sweep_eligibility"], f["cross_type"], f["order_state"], f["cl_ord_id"]) == ("0", "Y", "A", "N", "N", "L", "Name 1")
        assert f["appendage"] == [["GroupID", 7], ["SharesLocated", "Y"]], f
        ((kind, p),) = public(exchange)
        assert kind == "Add Order" and p == dict(order_reference_number=f["order_reference_number"], buy_sell_indicator="S", shares=999_999, stock="AAPL", price=1_073_741_823), p
        midnight = time.localtime(time.time())
        assert 0 <= f["timestamp"] < 86_400 * 10**9 and midnight
        for row in "Numbers on the wire", "Text on the wire", "Order quantity", "ClOrdID":
            saw("Rules", row, SAME)
        for o in "24", "27", "28":
            saw("Options", o, SAME)
        saw("Options", "25", DIFFERENT), saw("Options", "26", DIFFERENT)
        saw("Shares located, option 25", "Y", DIFFERENT)
        a.clear()
        ((kind, p),) = public(exchange)
        assert kind == "Order Delete"

        # ---- What is taken, field by field, and what is refused with which code.
        def taken(**f):
            r = a.next()
            got = a.ask(enter(r, **f))
            assert got[0][0] == "Order Accepted" and got[0][1]["order_state"] == "L", (f, got)
            a.clear()
            return got

        def refused(code, **f):
            r = a.next()
            ((kind, g),) = a.ask(enter(r, name="Bad", **f))
            assert kind == "Rejected" and g == dict(timestamp=g["timestamp"], user_ref_num=r, reason=code, cl_ord_id="Bad"), (f, g)
            assert a.free == r + 1, "the number is still free"
            return f"Refused with `0x{code:04X}`"

        for c in "BSTE":
            taken(side=c), saw("Side", c, SAME)
        refused(0x09, side="X")
        for c, code in ("0", None), ("3", None), ("5", 0x0F), ("6", 0x0F), ("E", 0x2E):
            saw("Time in force", c, refused(code, tif=c) if code else taken(tif=c) and SAME)
        saw("Rules", "Time in force 6", refused(0x0F, tif="6", options=[option(15, struct.pack(">I", 60))]))
        saw("Display", "Y", taken(display="Y") and SAME)
        saw("Display", "N", refused(0x03, display="N"))
        refused(0x03, display="Z")
        for c in "APRO":
            taken(capacity=c), saw("Capacity", c, SAME)
        refused(0x0F, capacity="x")
        saw("Intermarket sweep", "N", taken(sweep="N") and SAME), saw("Intermarket sweep", "Y", refused(0x08, sweep="Y"))
        saw("Cross type", "N", taken(cross="N") and SAME)
        for c in "OCHSEA":
            saw("Cross type", c, refused(0x14, cross=c))
        saw("Cross type", "R", refused(0x1A, cross="R"))
        for q in 0, 1_000_000, 2**32 - 1:
            refused(0x13, quantity=q)
        for p in 0, 1 << 30, 1_999_999_900, 2_000_000_001, MARKET + 1, 2**63:
            refused(0x1D, price=p)
        saw("Rules", "Price", DIFFERENT)
        for s in "NOSUCH", "", "aapl", "AAPL  X":
            refused(0x17, symbol=s)
        ((kind, g),) = a.ask(enter(a.next(), name="no-dash"))
        assert kind == "Rejected" and g["reason"] == 0x0F and g["cl_ord_id"] == ""  # Nobody may be sent a name like that.

        word = lambda n: struct.pack(">I", n)  # noqa: E731
        saw("Options", "2", taken(options=[option(2, b"FRMA")]) and refused(0x0C, options=[option(2, b"FRMB")]) and SAME)
        saw("Options", "3", refused(0x0D, options=[option(3, word(100))])), taken(options=[option(3, word(0))])
        saw("Options", "4", DIFFERENT)
        saw("Customer type, option 4", "R", refused(0x1A, options=[option(4, b"R")])), saw("Customer type, option 4", "N", taken(options=[option(4, b"N")]) and SAME)
        saw("Options", "5", refused(0x04, options=[option(5, word(100))])), saw("Options", "13", refused(0x04, options=[option(13, word(100))]))
        saw("Options", "6", DIFFERENT), saw("Price type, option 6", "L", taken(options=[option(6, b"L")]) and SAME)
        for c in "PMRQm":
            saw("Price type, option 6", c, refused(0x11, options=[option(6, c.encode())]))
        refused(0x05, options=[option(6, b"?")])
        saw("Options", "7", refused(0x11, options=[option(7, word(100))])), saw("Options", "11", refused(0x11, options=[option(11, word(100))]))
        saw("Options", "9", refused(0x0F, options=[option(9, struct.pack(">Q", 1_000_100))]))
        saw("Options", "10", DIFFERENT), saw("Discretion price type, option 10", "L", taken(options=[option(10, b"L")]) and SAME)
        for c in "PMR":
            saw("Discretion price type, option 10", c, refused(0x11, options=[option(10, c.encode())]))
        saw("Options", "12", SAME)
        for c in "PN":
            taken(options=[option(12, c.encode())]), saw("Post only, option 12", c, SAME)
        refused(0x0F, tif="3", options=[option(12, b"P")]), refused(0x0F, price=MARKET, options=[option(12, b"P")])
        saw("Options", "15", refused(0x0F, options=[option(15, word(60))]))
        saw("Options", "16", DIFFERENT), saw("Trade now, option 16", "N", taken(options=[option(16, b"N")]) and SAME)
        saw("Trade now, option 16", "Y", refused(0x0F, options=[option(16, b"Y")]))
        saw("Options", "17", DIFFERENT), saw("Rules", "Handling, option 17", DIFFERENT), taken(options=[option(17, b" ")])
        for c in "IBD":
            saw("Handling, option 17", c, refused(0x14, options=[option(17, c.encode())]))
        for c in "OTQ":
            saw("Handling, option 17", c, refused(0x1A, options=[option(17, c.encode())]))
        saw("Shares located, option 25", "N", taken(side="T", options=[option(25, b"N")]) and DIFFERENT)
        saw("Options", "29", DIFFERENT), saw("Options", "30", refused(0x40, options=[option(30, b"AB")])), taken(options=[option(30, b"**")])
        for c in "*W":
            saw("Self match prevention (AIQ), option 29", c, taken(options=[option(29, c.encode())]) and SAME)
        for c in "NYDORydowrZEPXS01245":
            saw("Self match prevention (AIQ), option 29", c, refused(0x40, options=[option(29, c.encode())]))
        for tag, size in (3, 4), (5, 4), (7, 4), (9, 8), (11, 4), (13, 4), (15, 4):
            taken(options=[option(tag, bytes(size))])  # Zero is the same as nothing.
        # Options that do not exist or do not belong there, twice the same, or one of the wrong size.
        for o in [option(8, b"x")], [option(14, b"ABCD")], [option(27, b"B")], [option(24, b"\0\1")] * 2, [option(24, b"\1")]:
            refused(0x0F, options=o)
        # Bytes that are no message are ignored, and the connection lives on.
        for m in b"?", b"O", enter(1)[:-1], enter(1) + b"x", b"O" + bytes(44), b"X" + bytes(3), b"\0" * 400, b"O" * 5000:
            assert not a.ask(m)

        # ---- UserRefNum: holes, repeats, lower ones, and channels.
        def number(ref, channel=None):
            return enter(ref, options=[option(28, bytes([channel]))] if channel is not None else [])

        r = a.ref = a.ref + 1000
        assert names(a.ask(number(r))) == ["Order Accepted"] and a.free == r + 1
        assert not a.ask(number(r), number(r - 1), number(1), mass(r, "FRMA"), switch(False, r, "FRMA"), replace(r, r), replace(r, r - 5)) and a.orders() == {r: 100}
        saw("Rules", "UserRefNum", SAME), saw("Rules", "Repeats", SAME)
        got = a.ask(number(1, 9), number(1, 9), b"Q" + appendage(option(28, b"\x09")), number(r, 0))
        assert [(n, dict(f["appendage"])) for n, f in got] == [("Order Accepted", {"UserRefIdx": 9}), ("Account Query Response", {"UserRefIdx": 9})] and got[1][1]["next_user_ref_num"] == 2
        assert not a.ask(replace(1, 2), cancel(1)), "an order was found without its channel"
        nine = option(28, b"\x09")
        got = a.ask(replace(1, 2, 50, options=[nine]), cancel(2, 0, appendage(nine)))
        assert names(got) == ["Order Replaced", "Order Canceled"] and all(dict(f["appendage"]) == {"UserRefIdx": 9} for _, f in got)
        saw("Rules", "UserRefIdx", SAME)
        a.clear()
        assert names(a.ask(*[enter(a.next(), price=1000 + i) for i in range(300)])) == ["Order Accepted"] * 300
        assert [f["user_ref_num"] for _, _, f in a.session.messages[-301:-1]] == list(range(a.ref - 299, a.ref + 1))
        saw("Rules", "Order of work", SAME)
        a.clear()
        public(exchange)

        # ---- Trading. Bravo waits, Alpha comes.
        def trade(quantity=60, waits=100, side="B", **f):
            w, r = b.next(), a.next()
            assert names(b.ask(enter(w, "S" if side == "B" else "B", waits))) == ["Order Accepted"]
            return w, r, a.ask(enter(r, side, quantity, **f)), b.hear()

        w, r, mine, other = trade()
        assert names(mine) == ["Order Accepted", "Order Executed"] and names(other) == ["Order Executed"]
        (_, m), (_, o) = mine[1], other[0]
        assert (m["quantity"], m["price"], m["liquidity_flag"], m["user_ref_num"]) == (60, 1_000_000, "R", r) and (o["quantity"], o["price"], o["liquidity_flag"], o["user_ref_num"]) == (60, 1_000_000, "A", w)
        assert m["match_number"] == o["match_number"]
        heard = public(exchange)
        assert names(heard) == ["Add Order", "Order Executed"] and heard[1][1]["match_number"] == m["match_number"] and heard[1][1]["executed_shares"] == 60, heard
        b.clear()
        for price, tif, reason in (1_000_000, "3", "I"), (MARKET, "3", "I"), (MARKET, "0", "Z"), (MARKET_TOO, "0", "Z"):
            w, r, mine, other = trade(150, price=price, tif=tif)
            assert names(mine) == ["Order Accepted", "Order Executed", "Order Canceled"] and mine[2][1]["quantity"] == 50 and mine[2][1]["reason"] == reason
        saw("Rules", "Market order", SAME)
        public(exchange)
        w, r, mine, other = trade(options=[option(12, b"P")])
        assert names(mine) == ["Order Accepted", "Order Canceled"] and mine[1][1]["reason"] == "G" and not other
        assert names(public(exchange)) == ["Add Order"]
        b.clear()
        # Its own order: what is left of the newer one goes.
        old, new = a.next(), a.next()
        got = a.ask(enter(old, "S", 30), enter(new, "B", 100))
        assert names(got) == ["Order Accepted", "Order Accepted", "AIQ Canceled"], got
        f = got[2][1]
        assert (f["user_ref_num"], f["decrement_shares"], f["reason"], f["quantity_prevented_from_trading"], f["execution_price"], f["liquidity_flag"], f["aiq_strategy"]) == (new, 100, "Q", 30, 1_000_000, "R", "W")
        assert a.orders() == {old: 30}
        a.clear()
        # Shown with the firm's name.
        public(exchange)
        r = a.next()
        assert a.ask(enter(r, display="A"))[0][1]["display"] == "A"
        heard = public(exchange)
        assert names(heard) == ["Add Order with MPID Attribution"] and heard[0][1]["attribution"] == "FRMA"
        saw("Display", "A", SAME)

        # ---- Replace.
        public(exchange)
        a.clear()
        first, second = a.next(), b.next()
        a.ask(enter(first, "S", 100)), b.ask(enter(second, "S", 100))
        r = a.next()
        ((kind, f),) = a.ask(replace(first, r, 50, name="Again"))  # Smaller, and still to the back.
        assert kind == "Order Replaced" and (f["orig_user_ref_num"], f["user_ref_num"], f["side"], f["quantity"], f["symbol"], f["price"], f["order_state"], f["cl_ord_id"], f["capacity"]) == (first, r, "S", 50, "AAPL", 1_000_000, "L", "Again", "P")
        queue = exchange.listener.books.queue
        heard = public(exchange)
        assert names(heard)[-1] == "Order Replace" and [shares for _, _, shares in queue("AAPL", "S")] == [100, 50]
        saw("Rules", "Replace: all well", SAME)
        c = Asker(exchange, "CARLO")
        c.ask(enter(c.next(), "B", 120))  # All of Bravo's, 20 of Alpha's.
        assert names(b.hear()) == ["Order Executed"] and names(a.hear()) == ["Order Executed"] and a.orders() == {r: 30}
        r2 = a.next()
        ((kind, f),) = a.ask(replace(r, r2, 70))  # 20 have traded, so 50 can.
        assert f["quantity"] == 50 and a.orders() == {r2: 50}
        r3 = a.next()
        ((kind, f),) = a.ask(replace(r2, r3, 20))  # All of that has traded.
        assert (f["quantity"], f["order_state"]) == (0, "D") and not a.orders()
        saw("Rules", "Replace: quantity", SAME), saw("Rules", "Accepted, then dead", SAME)
        assert not a.ask(replace(r3, a.ref + 1, 100), replace(4_000_000, a.ref + 1, 100)) and a.free == a.ref + 1
        saw("Rules", "Replace: old order gone, or new number used before", SAME)
        for wrong in dict(quantity=0), dict(price=0), dict(tif="5"), dict(display="N"), dict(options=[option(3, word(5))]), dict(options=[option(8, b"x")]), dict(options=[option(27, b"T")]), dict(sweep="Y"):
            r = a.next()
            a.ask(enter(r, "B"))
            ((kind, f),) = a.ask(replace(r, a.ref + 1, **wrong))
            assert kind == "Order Canceled" and (f["user_ref_num"], f["quantity"], f["reason"]) == (r, 100, "Z") and a.free == r + 1, (wrong, kind, f)
        saw("Rules", "Replace: old order alive, new details not valid", SAME)
        r = a.next()
        a.ask(enter(r, "S", options=[option(24, b"\0\7"), option(12, b"P")]), enter(a.next(), "B", 10, price=900_000))
        r2 = a.next()
        ((kind, f),) = a.ask(replace(r, r2, options=[option(27, b"T")]))
        assert f["side"] == "T"
        # The group is still there. Post only is not: this one trades.
        assert names(b.ask(enter(b.next(), "B", 10, price=990_000))) == ["Order Accepted"]
        assert names(a.ask(replace(r2, a.next(), 100, 990_000))) == ["Order Replaced", "Order Executed"]
        assert names(a.ask(mass(a.next(), "FRMA", "", option(24, b"\0\7")))) == ["Mass Cancel Response", "Order Canceled"] and len(a.orders()) == 1
        saw("Rules", "Replace: options left out", SAME)
        a.clear(), b.hear()

        # ---- Cancel and modify.
        r, s = a.next(), a.next()
        a.ask(enter(r, "S", 100), enter(s, "S", 100))
        c.ask(enter(c.next(), "B", 30))
        a.hear()
        public(exchange)
        assert names(a.ask(cancel(r, 100), cancel(r, 5000))) == [] and a.orders() == {r: 70, s: 100}
        ((kind, f),) = a.ask(cancel(r, 80))
        assert kind == "Order Canceled" and (f["quantity"], f["reason"]) == (20, "U") and a.orders()[r] == 50
        assert public(exchange)[0][1] == dict(order_reference_number=a.session.orders[0, r]["reference"], cancelled_shares=20)
        assert [shares for _, _, shares in queue("AAPL", "S")] == [50, 100]
        saw("Rules", "Cancel: quantity", SAME)
        ((kind, f),) = a.ask(modify(r, "T", 60))
        assert kind == "Order Modified" and (f["side"], f["quantity"]) == ("T", 30)
        ((kind, f),) = a.ask(modify(r, "E", 60, appendage(option(25, b"Y"), option(26, b"ABCD"))))
        assert (f["side"], f["quantity"], f["appendage"]) == ("E", 30, [["SharesLocated", "Y"], ["LocateBroker", "ABCD"]])
        assert not a.ask(modify(r, "S", 61), modify(r, "B", 10), modify(r, "X", 10), modify(77_777, "S", 1)) and a.orders()[r] == 30
        assert [shares for _, _, shares in queue("AAPL", "S")] == [30, 100] or public(exchange) and [shares for _, _, shares in queue("AAPL", "S")] == [30, 100]
        saw("Rules", "Modify", SAME)
        assert names(a.ask(cancel(r), cancel(r), cancel(r, 10), cancel(77_777))) == ["Order Canceled"]
        saw("Rules", "Cancel: nothing to do", SAME)
        assert names(a.ask(cancel(s, 100, appendage()))) == [] and names(a.ask(cancel(s, 0, appendage()))) == ["Order Canceled"]

        # ---- Many at once.
        refs = {}
        for key, more in dict(buy=dict(side="B", price=10), sell=dict(side="S"), short=dict(side="T"), other=dict(side="E", symbol="MSFT"), group=dict(side="S", options=[option(24, b"\0\3")])).items():
            refs[key] = a.next()
            a.ask(enter(refs[key], **more))

        def left(*request):
            r = a.next()
            got = a.ask(mass(r, *request))
            assert got[0][0] == "Mass Cancel Response" and got[0][1]["user_ref_num"] == r and set(names(got[1:])) <= {"Order Canceled"} and all(f["reason"] == "U" for _, f in got[1:])
            return {k for k, v in refs.items() if v in a.orders()}

        assert left("FRMA", "", option(24, b"\0\3")) == {"buy", "sell", "short", "other"}
        assert left("FRMA", "", option(27, b"T")) == {"buy", "sell", "other"}
        assert left("FRMA", "MSFT") == {"buy", "sell"}
        assert not a.ask(mass(a.ref + 1, "FRMB"), mass(a.ref + 1, "FRMA", "NOSUCH")) and a.free == a.ref + 1
        assert left("FRMA", "", option(24, b"\0\0"), option(27, b"S")) == {"buy"} and left("FRMA") == set()

        # ---- No more orders, and orders again.
        r = a.next()
        a.ask(enter(r))
        ((kind, f),) = a.ask(switch(False, a.next(), "FRMA"))
        assert kind == "Disable Order Entry Response" and f["firm"] == "FRMA"
        refused(0x0C)
        ((kind, f),) = a.ask(replace(r, a.next()))
        assert kind == "Rejected" and f["reason"] == 0x15 and a.orders() == {r: 100} and a.free == a.ref + 1
        saw("Rules", "Replace: old order can not be canceled now", SAME), saw("Rules", "Rejected", SAME)
        assert names(a.ask(cancel(r))) == ["Order Canceled"]
        assert names(a.ask(switch(True, a.next(), "FRMA"))) == ["Enable Order Entry Response"]
        taken()

        # ---- A login takes the place of the one before, and a wrong one gets nothing.
        again = Asker(exchange, "BRAVO")
        try:
            while True:
                b.session.poll(0.5)
        except ConnectionError:
            b = again
        for user, password in ("ALPHA", "wrong"), ("NOBODY", "secret"):
            s = exchange.session("ALPHA", direct=True)
            s.username, s.password = user, password
            try:
                s.login()
                raise AssertionError("anybody can log in")
            except PermissionError:
                pass

        # ---- The end.
        a.ref += 1
        got = a.ask(enter(a.ref, "B", 100)), b.ask(enter(b.free, "S", 100, price=1_000_100, options=[option(24, b"\0\1")]))
        assert [names(g) for g in got] == [["Order Accepted"]] * 2, got
        public(exchange)
        exchange.ended = True
        exchange.new_setup()
        got = []
        while "Order Canceled" not in names(got):
            got += a.hear()
        assert [(n, f.get("reason") or f.get("event_code")) for n, f in got] == [("System Event", "E"), ("Order Canceled", "T")]
        refused(0x02)
        assert names(a.ask(mass(a.next(), "FRMA"))) == ["Mass Cancel Response"]
        heard = [f.get("event_code", n) for n, f in public(exchange)]
        assert heard == ["M", "Order Delete", "Order Delete", "E", "C"], heard
        saw("Rules", "End of day", SAME)
        assert not a.session.problems and not c.session.problems and not exchange.listener.problems, (a.session.problems, c.session.problems, exchange.listener.problems)
        exchange.alive()

        # ---- What was never seen: codes that we do not send.
        rows = table()
        for (heading, code), _ in rows.items():
            if heading == "Cancel reason":
                saw(heading, code, SAME if code in CODES["canceled"] else NEVER)
            elif heading == "Reject reason":
                saw(heading, code, SAME if int(code, 16) in CODES["rejected"] or code == "0x000A" else NEVER)  # A full book: tests/outside.cpp.
            elif heading == "Liquidity":
                saw(heading, code, SAME if code in CODES["liquidity"] else NEVER)
            elif heading == "System event":
                saw(heading, code, SAME if code in CODES["event"] else NEVER)
            elif heading == "Order state":
                saw(heading, code, SAME if code in CODES["state"] else NEVER)
            elif heading in ("Broken trade reason", "Restated reason", "BBO weight, option 18") or (heading, code) == ("Display", "Z"):
                saw(heading, code, NEVER)
        for code, kind in dict(S="System Event", A="Order Accepted", U="Order Replaced", C="Order Canceled", D="AIQ Canceled", E="Order Executed", B="Broken Trade", J="Rejected", P="Cancel Pending", I="Cancel Reject",
                               T="Order Priority Update", M="Order Modified", R="Order Restated", X="Mass Cancel Response", G="Disable Order Entry Response", K="Enable Order Entry Response").items():
            saw("Messages from the exchange", code, SAME if kind in CODES["types"] else NEVER)
        saw("Messages from the exchange", "Q", SAME)
        for code in "OUXMCDEQ":
            saw("Messages from the client", code, SAME)
        for code in "1", "14", "18", "22", "23":
            saw("Options", code, NEVER)
        saw("Rules", "Cancel pending and cancel reject", NEVER), saw("Rules", "Broken trade", NEVER)
        saw("Rules", "Two hosts", DIFFERENT)  # nasdaq_trade.py kills.

        wrong = [f"{h}, {c}: says {rows.get((h, c), 'nothing')!r}, saw {s!r}" for (h, c), s in seen.items() if not rows.get((h, c), "").startswith(s)]
        wrong += [f"{h}, {c}: nothing here tests it" for h, c in rows if (h, c) not in seen]
        if "--show" in sys.argv:
            print("\n".join(f"{h}\t{c}\t{s}" for (h, c), s in seen.items()))
        else:
            assert not wrong, f"{len(wrong)} rows of NASDAQ-ORDERS.md: " + "\n".join(wrong[:20])
        print(f"ok   {len(seen)} rows of NASDAQ-ORDERS.md are what the exchange does")
        fine = True
    finally:
        exchange.close(keep=not fine)


if __name__ == "__main__":
    main()
