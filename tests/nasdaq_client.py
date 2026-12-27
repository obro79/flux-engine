"""The client a stranger would write after reading Nasdaq's documents, and nothing else.

    python3 tests/nasdaq_client.py            test it against small fake servers
    python3 tests/nasdaq_client.py --seed 7   the same with other orders, cuts and losses

OuchSession places orders: OUCH 5.0 inside SoupBinTCP. ItchListener hears prices: ITCH 5.0
inside MoldUDP64. It asks again for what got lost and builds the books. Like
nasdaq_reference.py, this was written without looking at the exchange in src/.

The client believes nothing. What the server says and the documents do not allow raises
Bad, or is written down in `problems` where one bad message should not stop the rest.
"""

import argparse
import collections
import random
import select
import socket
import struct
import sys
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from nasdaq_reference import ALL, END_OF_SESSION, FORMATS, Bad, decode, encode, odd, random_message

KEEP = 1000  # So many problems are kept in words. The rest are only counted.


class Problems(list):
    count = 0

    def add(self, text):
        self.count += 1
        if len(self) < KEEP:
            self.append(text)


class OuchSession:
    """One trader's connection.

    A connection that breaks raises ConnectionError. login() then opens the next one, at the next address if there are
    several, and goes on with the first message that has not been seen. Requests that got no answer are sent
    again: the document promises that a repeated one does no harm.
    """

    def __init__(self, addresses, username, password, session="", next_number=1, silence=15.0):
        self.addresses = list(addresses)
        self.username, self.password = username, password
        self.session, self.next = session, next_number  # The number of the next message to come.
        self.silence = silence  # After so many seconds without a byte the line counts as dead.
        self.socket, self.buffer, self.sent_at, self.heard_at = None, bytearray(), 0.0, 0.0
        self.messages, self.given = [], 0  # Everything heard: (number, name, fields). And how many poll() handed out.
        self.orders = {}  # (UserRefIdx, UserRefNum) to what is known about the order.
        self.pending = {}  # Requests without an answer, oldest first: (name, index, number) to fields.
        self.last_ref = {}  # The highest UserRefNum used, for each UserRefIdx.
        self.executions, self.broken = {}, set()  # By match number.
        self.ended = False
        self.problems = Problems()

    # The connection.

    def login(self, wait=5.0):
        self.close()
        for _ in self.addresses:
            address = self.addresses.pop(0)
            self.addresses.append(address)  # The next try starts with another one.
            try:
                self.socket = socket.create_connection(address, timeout=wait)
                break
            except OSError as error:
                self.problems.add(f"{address}: {error}")
        else:
            raise ConnectionError("no address answers")
        self.socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buffer.clear()
        self.heard_at = time.monotonic()
        asked = self.next
        self._write("Login Request Packet", username=self.username, password=self.password,
                    requested_session=self.session, requested_sequence_number=asked)  # fmt: skip
        end = time.monotonic() + wait
        while True:
            for name, f in self._packets():
                if name == "Debug Packet":
                    continue
                if name == "Login Rejected Packet":
                    self.close()
                    raise PermissionError(f"login refused: {f['reject_reason_code']}")
                if name != "Login Accepted Packet":
                    self._fail(f"{name} before the login was accepted")
                if self.session and f["session"] != self.session:
                    self._fail(f"asked for session {self.session!r}, got {f['session']!r}")
                # Zero asks for the newest message, so there the server chooses the number. Any other answer than the
                # number that was asked for means that messages are missing, here or there.
                if asked and f["sequence_number"] != asked:
                    self._fail(f"asked for message {asked}, the server goes on with {f['sequence_number']}")
                self.session, self.next = f["session"], f["sequence_number"]
                self._catch_up()
                return
            if time.monotonic() > end:
                self.close()
                raise ConnectionError("no answer to the login")
            self._read(end - time.monotonic())

    def _catch_up(self):
        """Hears what was missed before it repeats a request. Some of it is the answer to one. And if the session is
        over, writing to a server that is about to close would lose the packet that says so."""
        end = time.monotonic() + 1
        self._take()  # What came in the same read as the login's answer.
        while self.pending and self.socket and time.monotonic() < end and self._read(0.05):
            self._take()
        for (request, _, _), fields in list(self.pending.items()):
            if self.socket:
                self._send(request, fields)

    def close(self):
        if self.socket:
            self.socket.close()
        self.socket = None

    def logout(self):
        self._write("Logout Request Packet")
        self.close()

    def poll(self, seconds=0.0):
        """The messages that came since the last call. Waits at most this long for the first one, and keeps the line
        alive meanwhile. It has to be called at least once a second, or the server takes the client for dead."""
        end = time.monotonic() + seconds
        while self.given == len(self.messages):
            now = time.monotonic()
            if self.socket is None:
                raise ConnectionError("not logged in")
            if now - self.sent_at >= 1:
                self._write("Client Heartbeat Packet")
            if now - self.heard_at > self.silence:
                self._lost("nothing heard for too long")
            if self._read(min(max(end - now, 0), 0.25)):
                self._take()
            if self.ended or time.monotonic() >= end:
                break
        new = self.messages[self.given :]
        self.given = len(self.messages)
        return new

    def _write(self, name, **fields):
        if self.socket is None:
            raise ConnectionError("not logged in")
        try:
            self.socket.sendall(encode("soup", name, fields))
        except OSError as error:
            self._lost(error)
        self.sent_at = time.monotonic()

    def _read(self, seconds):
        if not select.select([self.socket], [], [], max(seconds, 0))[0]:
            return False
        try:
            data = self.socket.recv(65536)
        except OSError as error:
            self._lost(error)
        if not data:
            self._lost("the server closed the connection")
        self.buffer += data
        self.heard_at = time.monotonic()
        return True

    def _packets(self):
        """Whole packets only. TCP cuts and joins them as it likes."""
        while len(self.buffer) >= 2:
            size = 2 + int.from_bytes(self.buffer[:2], "big")
            if len(self.buffer) < size:
                return
            packet = bytes(self.buffer[:size])
            del self.buffer[:size]
            try:
                yield decode("soup", packet)
            except Bad as bad:
                self._fail(bad)

    def _take(self):
        for name, f in self._packets():
            if name == "Sequenced Data Packet":
                number, self.next = self.next, self.next + 1
                self._hear(number, bytes.fromhex(f["message"]))
            elif name == "End of Session Packet":
                self.ended = True
                self.close()
                return
            elif name not in ("Server Heartbeat Packet", "Debug Packet"):
                self._fail(f"a server does not send a {name} here")

    def _lost(self, why):
        self.close()
        raise ConnectionError(str(why))

    def _fail(self, why):
        self.close()
        raise why if isinstance(why, Bad) else Bad("order", why)

    # Requests.

    def new_ref(self, index=0):
        self.last_ref[index] = self.last_ref.get(index, 0) + 1
        return self.last_ref[index]

    def send(self, name, **fields):
        """Any OUCH request. It is remembered until its answer comes, so it survives a broken line."""
        encode("ouch_in", name, fields)  # A wrong one is not remembered.
        self.pending[name, index_of(fields), fields.get("user_ref_num", 0)] = fields
        self._send(name, fields)

    def _send(self, name, fields):
        self._write("Unsequenced Data Packet", message=encode("ouch_in", name, fields).hex())

    def enter(self, side, quantity, symbol, price, **more):
        """A plain day order, unless `more` says otherwise. Returns its UserRefNum."""
        fields = dict(side=side, quantity=quantity, symbol=symbol, price=price, time_in_force="0", display="Y",
                      capacity="P", intermarket_sweep_eligibility="N", cross_type="N", cl_ord_id="") | more  # fmt: skip
        ref = self.new_ref(index_of(fields))
        self.send("Enter Order", user_ref_num=ref, **fields)
        return ref

    def replace(self, old, quantity, price, **more):
        """`quantity` counts what the order and those before it have already done. Returns the new UserRefNum."""
        fields = dict(quantity=quantity, price=price, time_in_force="0", display="Y",
                      intermarket_sweep_eligibility="N", cl_ord_id="") | more  # fmt: skip
        ref = self.new_ref(index_of(fields))
        self.send("Replace Order Request", orig_user_ref_num=old, user_ref_num=ref, **fields)
        return ref

    def cancel(self, ref, quantity=0, **more):
        """`quantity` is how much the order may do in total from now on."""
        self.send("Cancel Order Request", user_ref_num=ref, quantity=quantity, **more)

    # Answers.

    def _hear(self, number, data):
        try:
            name, f = decode("ouch_out", data)
        except Bad as bad:
            self.problems.add(f"message {number}: {bad} ({data[:80].hex()})")
            return
        self.messages.append((number, name, f))
        for strange in odd("ouch_out", name, f):
            self.problems.add(f"message {number}, {name}: {strange}")
        index, ref = index_of(f), f.get("user_ref_num")
        key = index, ref
        if ref and name in ("Order Accepted", "Order Replaced", "Rejected") or name.endswith("Response") and ref:
            self.last_ref[index] = max(ref, self.last_ref.get(index, 0))
        order = self.orders.get(key)
        if name == "Order Accepted":
            if order:
                self.problems.add(f"message {number}: {ref} is accepted twice")
            self.orders[key] = self._order(f, 0)
        elif name == "Order Replaced":
            old = self.orders.get((index, f["orig_user_ref_num"]))
            if not old or not old["open"]:
                self.problems.add(f"message {number}: {ref} replaces an order that is not open")
            if order:
                self.problems.add(f"message {number}: {ref} is already in use")
            self.orders[key] = self._order(f, old["done"] if old else 0)
            if old:
                old["open"] = 0
        elif name == "Rejected":
            pass  # A replace that is refused leaves the old order as it was. A refused order never existed.
        elif name == "Account Query Response":
            self.last_ref[index] = max(f["next_user_ref_num"] - 1, self.last_ref.get(index, 0))
        elif name in ("System Event", "Mass Cancel Response") or name.endswith("Entry Response"):
            pass
        elif not order:
            self.problems.add(f"message {number}: {name} for order {ref}, which was never accepted")
        elif name in ("Order Canceled", "AIQ Canceled", "Order Executed"):
            quantity = f["decrement_shares"] if name == "AIQ Canceled" else f["quantity"]
            if not 0 < quantity <= order["open"]:
                self.problems.add(f"message {number}: {name} of {quantity}, but {order['open']} are open")
            order["open"] = max(order["open"] - quantity, 0)
            if name == "Order Executed":
                order["done"] += quantity
                self.executions.setdefault(f["match_number"], []).append((key, quantity, f["price"]))
        elif name == "Broken Trade":
            if key not in [k for k, _, _ in self.executions.get(f["match_number"], [])]:
                self.problems.add(f"message {number}: a trade is broken that never was")
            self.broken.add(f["match_number"])  # The document does not say that the order gets its shares back.
        elif name == "Order Modified":
            order["side"], order["open"] = f["side"], f["quantity"]
        elif name == "Order Priority Update":
            order["price"], order["reference"] = f["price"], f["order_reference_number"]
        self._settle(name, index, ref, f)

    @staticmethod
    def _order(f, done):
        return dict(
            side=f["side"], symbol=f["symbol"], price=f["price"], reference=f["order_reference_number"], done=done,
            open=f["quantity"] if f["order_state"] == "L" else 0,
        )  # fmt: skip

    def _settle(self, name, index, ref, f):
        """Forgets the requests that this message answers."""
        answered = {
            "Order Accepted": ["Enter Order"],
            "Rejected": ["Enter Order", "Replace Order Request"],
            "Order Replaced": ["Replace Order Request"],
            "Order Canceled": ["Cancel Order Request"] if f.get("reason") == "U" else [],
            "Cancel Pending": ["Cancel Order Request"],
            "Cancel Reject": ["Cancel Order Request"],
            "Order Modified": ["Modify Order Request"],
            "Mass Cancel Response": ["Mass Cancel Request"],
            "Disable Order Entry Response": ["Disable Order Entry Request"],
            "Enable Order Entry Response": ["Enable Order Entry Request"],
            "Account Query Response": ["Account Query Request"],
        }.get(name, [])
        for request in answered:
            self.pending.pop((request, index, 0 if name == "Account Query Response" else ref), None)
        # A request about an order that is gone is ignored without an answer, so nobody has to wait for one.
        for key, fields in list(self.pending.items()):
            if key[0] in ("Replace Order Request", "Cancel Order Request", "Modify Order Request"):
                about = self.orders.get((key[1], fields.get("orig_user_ref_num", fields["user_ref_num"])))
                if about and not about["open"]:
                    del self.pending[key]


def index_of(fields):
    return dict(fields.get("appendage") or []).get("UserRefIdx", 0)


class Books:
    """Every displayed order, from ITCH messages in their order. Slow and simple: a level is added up when asked for."""

    def __init__(self, problems):
        self.orders = {}  # Order reference number to order. Python keeps them in the order they came: time priority.
        self.stocks = {}  # Stock locate to symbol.
        self.states, self.event = {}, None  # The trading state of each symbol, and the last system event.
        self.trades = {}  # Match number to (symbol, shares, price), of everything printable that is not broken.
        self.problems = problems

    def apply(self, number, name, f):
        def wrong(text):
            self.problems.add(f"message {number}, {name}: {text}")

        locate = f["stock_locate"]
        if name == "Stock Directory":
            if self.stocks.setdefault(locate, f["stock"]) != f["stock"]:
                wrong(f"locate {locate} was {self.stocks[locate]}, now it is {f['stock']}")
        elif name == "Stock Trading Action":
            self.states[f["stock"]] = f["trading_state"]
        elif name == "System Event":
            self.event = f["event_code"]
        elif name in ("Add Order", "Add Order with MPID Attribution"):
            if self.stocks.setdefault(locate, f["stock"]) != f["stock"]:
                wrong(f"locate {locate} is {self.stocks[locate]}, not {f['stock']}")
            if f["order_reference_number"] in self.orders:
                return wrong(f"order {f['order_reference_number']} is already there")
            if not f["shares"]:
                return wrong("an order without shares")
            self.orders[f["order_reference_number"]] = dict(
                locate=locate, stock=f["stock"], side=f["buy_sell_indicator"], shares=f["shares"], price=f["price"],
                mpid=f.get("attribution", ""),
            )  # fmt: skip
        elif name in ("Order Executed", "Order Executed With Price", "Order Cancel", "Order Delete", "Order Replace"):
            ref = f.get("original_order_reference_number", f.get("order_reference_number"))
            order = self.orders.get(ref)
            if not order:
                return wrong(f"there is no order {ref}")
            if order["locate"] != locate:
                wrong(f"order {ref} belongs to locate {order['locate']}, not {locate}")
            if name == "Order Delete":
                del self.orders[ref]
            elif name == "Order Replace":
                new = f["new_order_reference_number"]
                del self.orders[ref]
                if new in self.orders or new == ref or not f["shares"]:
                    return wrong(f"{ref} can not become {new} with {f['shares']} shares")
                # Side, stock and attribution stay. The new one goes to the end of its line.
                self.orders[new] = order | dict(shares=f["shares"], price=f["price"])
            else:
                shares = f["cancelled_shares"] if name == "Order Cancel" else f["executed_shares"]
                if not 0 < shares <= order["shares"]:
                    wrong(f"{shares} shares of order {ref}, which has {order['shares']}")
                order["shares"] -= shares
                if order["shares"] <= 0:
                    del self.orders[ref]
                if name != "Order Cancel" and f.get("printable", "Y") == "Y":
                    self.trades[f["match_number"]] = order["stock"], shares, f.get("execution_price", order["price"])
        elif name == "Trade":
            self.trades[f["match_number"]] = f["stock"], f["shares"], f["price"]
        elif name == "Broken Trade":
            self.trades.pop(f["match_number"], None)  # Unknown is fine: it can be one that was not printable.

    def queue(self, stock, side):
        """The orders of one side as they would trade: best price first, then the older one. (reference, price, shares)"""
        found = [(ref, o["price"], o["shares"]) for ref, o in self.orders.items() if (o["stock"], o["side"]) == (stock, side)]
        return sorted(found, key=lambda o: -o[1] if side == "B" else o[1])  # Sorting keeps the age.

    def levels(self, stock, side):
        out = {}
        for _, price, shares in self.queue(stock, side):
            out[price] = out.get(price, 0) + shares
        return list(out.items())


class ItchListener:
    """Hears one MoldUDP64 session and brings its messages in order.

    Requests go out from a socket of their own. The document also allows the one that hears the group, but then two
    listeners on one machine could get each other's answers.
    """

    ASK_FOR = 1000  # More than fits into one answer. The server sends what fits, and the rest is asked for again.
    HOLD = 100_000  # Early messages to keep. Whatever comes beyond that is asked for again.

    def __init__(self, port, group=None, interface="127.0.0.1", servers=(), session=None, next_number=1, again=0.1):
        self.session, self.next = session, next_number
        self.servers, self.again = list(servers), again
        self.end = next_number  # The next number the sender has not used yet, as far as is known.
        self.early = {}  # Messages after a gap, by number.
        self.asked_for, self.asked_at, self.asked = None, 0.0, 0
        self.ended = False  # The sender said that the session is over. Something can still be missing.
        self.problems = Problems()
        self.books = Books(self.problems)
        self.count = {}  # How many of each message.
        self.data = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.data.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        if group:
            self.data.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            self.data.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            self.data.bind((group, port))
            member = socket.inet_aton(group) + socket.inet_aton(interface)
            self.data.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, member)
        else:
            self.data.bind((interface, port))
        self.port = self.data.getsockname()[1]
        self.ask = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.ask.bind((interface, 0))
        for s in (self.data, self.ask):
            s.setblocking(False)

    def close(self):
        self.data.close()
        self.ask.close()

    @property
    def complete(self):
        return self.ended and self.next >= self.end

    def poll(self, seconds=0.0):
        """The messages that can be used now: (number, name, fields). Waits at most this long for the first one."""
        out, end = [], time.monotonic() + seconds
        while True:
            left = max(end - time.monotonic(), 0)
            for s in select.select([self.data, self.ask], [], [], min(left, self.again))[0]:
                try:
                    packet, sender = s.recvfrom(65536)
                except OSError:
                    continue
                if s is self.data or sender in self.servers:
                    self._packet(packet, out)
            self._ask_again()
            if out or self.complete or time.monotonic() >= end:
                return out

    def _packet(self, packet, out):
        try:
            _, f = decode("mold", packet, "Downstream Packet")
        except Bad as bad:
            return self.problems.add(f"a packet of {len(packet)} bytes: {bad}")
        if self.session is None:
            self.session = f["session"]
        if f["session"] != self.session:
            return self.problems.add(f"a packet of session {f['session']!r}, this is {self.session!r}")
        first = f["sequence_number"]
        self.ended |= f["message_count"] == END_OF_SESSION
        self.end = max(self.end, first + len(f["messages"]))  # A heartbeat has the next number, and no messages.
        for number, message in enumerate(f["messages"], first):
            # The next one always has room. Otherwise somebody could fill the store and stop everything.
            if number == self.next or number > self.next and len(self.early) < self.HOLD:
                self.early.setdefault(number, message)
            while self.next in self.early:
                number, self.next = self.next, self.next + 1
                self._message(number, bytes.fromhex(self.early.pop(number)), out)

    def _message(self, number, data, out):
        try:
            name, f = decode("itch", data)
        except Bad as bad:
            return self.problems.add(f"message {number}: {bad} ({data[:80].hex()})")
        for strange in odd("itch", name, f):
            self.problems.add(f"message {number}, {name}: {strange}")
        self.count[name] = self.count.get(name, 0) + 1
        self.books.apply(number, name, f)
        out.append((number, name, f))

    def _ask_again(self):
        """Asks when something is missing: at once for a new gap, and after a while if no answer came."""
        now = time.monotonic()
        if self.next >= self.end or not self.servers or self.next >= 2**64:
            return
        if self.asked_for == self.next and now - self.asked_at < self.again:
            return
        gap = min(self.early, default=self.end) - self.next
        fields = dict(session=self.session, sequence_number=self.next, requested_message_count=min(gap, self.ASK_FOR))
        server = self.servers[self.asked % len(self.servers)]
        try:
            self.ask.sendto(encode("mold", "Request Packet", fields), server)
        except OSError as error:
            self.problems.add(f"{server}: {error}")
        self.asked_for, self.asked_at, self.asked = self.next, now, self.asked + 1


# --- Fake servers. They are as small as they can be, and build their bytes with struct, not with the tables. ---


def soup(code, payload=b""):
    return struct.pack(">Hc", 1 + len(payload), code) + payload


class FakeOuch(threading.Thread):
    """Takes orders and answers from a list that outlives every connection. Cuts the line where it is told to."""

    def __init__(self, seed, cuts=(), script=None):
        super().__init__(daemon=True)
        self.rng = random.Random(seed)
        self.cuts, self.script = list(cuts), script  # After how many bytes each connection dies, or bytes to send instead.
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.address = self.listener.getsockname()
        self.stream, self.open, self.last = [], {}, 0  # `open`: UserRefNum to [open, done, side, symbol, price].
        self.over, self.stop, self.logins, self.beats, self.repeats = False, False, 0, 0, 0
        self.start()

    def run(self):
        self.listener.settimeout(0.1)
        while not self.stop:
            try:
                line, _ = self.listener.accept()
            except TimeoutError:
                continue
            with line:
                try:
                    self.serve(line)
                except OSError:
                    pass
        self.listener.close()

    def serve(self, line):
        line.settimeout(5)
        self.budget = self.cuts.pop(0) if self.cuts else 1 << 60
        packet = self.packet(line)
        self.logins += 1
        if self.script is not None:
            line.sendall(self.script)
            while not self.stop:  # Stays on the line without a word, so the client has to notice by itself.
                time.sleep(0.02)
            return
        kind, user, password, session, number = struct.unpack(">c6s10s10s20s", packet)
        self.put(line, soup(b"+", b"fake, line \n\xff"))  # Can come at any time and has to be ignored.
        # Both are case-insensitive.
        if kind != b"L" or (user.upper(), password.upper()) != (b"TRADER", b"SECRET    "):
            return self.put(line, soup(b"J", b"A"))
        if session.strip() not in (b"", b"S1"):
            return self.put(line, soup(b"J", b"S"))
        number = int(number) or max(len(self.stream), 1)
        self.put(line, soup(b"A", b"%10s%20d" % (b"S1", number)))
        sent_at = time.monotonic()
        while not self.stop:
            while number <= len(self.stream):
                self.put(line, soup(b"S", self.stream[number - 1]))
                number, sent_at = number + 1, time.monotonic()
            if self.over:
                return self.put(line, soup(b"Z"))
            if time.monotonic() - sent_at > 0.9:
                self.put(line, soup(b"H"))
                sent_at = time.monotonic()
            if select.select([line], [], [], 0.02)[0]:
                packet = self.packet(line)
                if packet[:1] == b"U":
                    self.order(packet[1:])
                elif packet == b"R":
                    self.beats += 1
                elif packet == b"O":
                    return

    def packet(self, line):
        size = struct.unpack(">H", self.exactly(line, 2))[0]
        return self.exactly(line, size)

    @staticmethod
    def exactly(line, size):
        data = b""
        while len(data) < size:
            more = line.recv(size - len(data))
            if not more:
                raise ConnectionError
            data += more
        return data

    def put(self, line, data):
        """In odd pieces, since TCP may do the same."""
        dies, data = len(data) > self.budget, data[: self.budget]
        self.budget -= len(data)
        while data:
            size = self.rng.randint(1, 40)
            line.sendall(data[:size])
            data = data[size:]
        if dies:
            raise ConnectionError

    def say(self, code, layout, *values):
        self.stream.append(struct.pack(">cQ" + layout, code, 34_200 * 10**9 + len(self.stream), *values))

    def order(self, m):
        """The rules of OUCH that are needed here: a UserRefNum that was used is ignored, and so is anything about a dead order."""
        if m[:1] == b"O":
            ref, side, quantity, symbol, price = struct.unpack(">IcI8sQ", m[1:26])
            if ref <= self.last:
                self.repeats += 1
                return
            self.last = ref
            if symbol == b"NONE    ":
                return self.say(b"J", "IH14s", ref, 0x17, m[31:45])
            self.open[ref] = [quantity, 0, side, symbol, price]
            self.say(b"A", "IcI8sQccQcccc14sH", ref, side, quantity, symbol, price, m[26:27], m[27:28], 1000 + ref,
                     m[28:29], m[29:30], m[30:31], b"L", m[31:45], 0)  # fmt: skip
            self.maybe_trade(ref)
        elif m[:1] == b"U":
            old, ref, quantity, price = struct.unpack(">IIIQ", m[1:21])
            if ref <= self.last or not self.open.get(old, [0])[0]:
                self.repeats += 1
                return
            _, done, side, symbol, _ = self.open[old]
            self.open[old][0] = 0
            if quantity <= done:  # Everything it may do is done already. So replaced, and dead at once.
                state, left = b"D", 0
            else:
                state, left = b"L", quantity - done
            self.last = ref
            self.open[ref] = [left, done, side, symbol, price]
            self.say(b"U", "IIcI8sQccQcccc14sH", old, ref, side, left, symbol, price, m[21:22], m[22:23], 1000 + ref,
                     b"P", m[23:24], b"N", state, m[24:38], 0)  # fmt: skip
            self.maybe_trade(ref)
        elif m[:1] == b"X":
            ref, quantity = struct.unpack(">II", m[1:9])
            o = self.open.get(ref)
            less = o[0] - max(quantity - o[1], 0) if o else 0
            if less <= 0:
                self.repeats += 1
                return
            o[0] -= less
            self.say(b"C", "IIc", ref, less, b"U")
        elif m == b"Q":
            self.say(b"Q", "I", self.last + 1)

    def maybe_trade(self, ref):
        o = self.open[ref]
        if o[0] and self.rng.random() < 0.5:
            shares = self.rng.randint(1, o[0])
            o[0], o[1] = o[0] - shares, o[1] + shares
            self.say(b"E", "IIQcQH", ref, shares, o[4], b"A", 5000 + len(self.stream), 0)


def random_day(rng, count):
    """ITCH messages of a made up day, and the orders that are left: stock, side, price and shares by reference."""
    stocks = {i + 1: f"STK{i}" for i in range(4)}
    out, orders, fresh, clock = [], {}, 1, 34_200 * 10**9
    others = [m for m in FORMATS["itch"].values() if m.name in ("MWCB Status", "Net Order Imbalance Indicator", "Cross Trade")]

    def say(code, locate, layout="", *values):
        nonlocal clock
        clock += rng.randrange(100_000)
        out.append(struct.pack(">cHH", code, locate, 0) + clock.to_bytes(6, "big") + struct.pack(">" + layout, *values))

    say(b"S", 0, "c", b"O")
    for locate, stock in stocks.items():
        say(b"R", locate, "8sccIcc2scccccIc", stock.ljust(8).encode(), b"Q", b"N", 100, b"N", b"C", b"Z ", b"P", b"N", b"N",
            b"1", b"N", 0, b"N")  # fmt: skip
        say(b"H", locate, "8scc4s", stock.ljust(8).encode(), b"T", b" ", b"    ")
    while len(out) < count:
        dice = rng.random()
        if dice < 0.02:
            out.append(bytes.fromhex(random_message(rng, rng.choice(others))["hex"]))
        elif dice < 0.5 or not orders:
            locate, side = rng.choice(list(stocks)), rng.choice([b"B", b"S"])
            shares, price = 100 * rng.randint(1, 9), 1_000_000 + 100 * rng.randint(-50, 50)
            values = fresh, side, shares, stocks[locate].ljust(8).encode(), price
            if rng.random() < 0.2:
                say(b"F", locate, "QcI8sI4s", *values, b"MMKR")
            else:
                say(b"A", locate, "QcI8sI", *values)
            orders[fresh] = [locate, side.decode(), price, shares]
            fresh += 1
        else:
            ref = rng.choice(list(orders))
            locate, side, price, shares = orders[ref]
            part = rng.randint(1, shares)
            if dice < 0.6:
                say(b"E", locate, "QIQ", ref, part, len(out))
            elif dice < 0.65:
                say(b"C", locate, "QIQcI", ref, part, len(out), b"N", price + 100)
            elif dice < 0.75:
                say(b"X", locate, "QI", ref, part)
            elif dice < 0.9:
                say(b"D", locate, "Q", ref)
                part = shares
            else:
                price += 100
                say(b"U", locate, "QQII", ref, fresh, 700, price)
                orders[fresh] = [locate, side, price, 700]
                fresh, part = fresh + 1, shares
            orders[ref][3] -= part
            if not orders[ref][3]:
                del orders[ref]
    say(b"S", 0, "c", b"C")
    return out, {ref: (stocks[o[0]], *o[1:]) for ref, o in orders.items()}


class FakeMold(threading.Thread):
    """Sends a day of messages, badly: some packets are lost, doubled or late. Answers requests, not always."""

    def __init__(self, rng, messages, to, group=False, loss=0.1):
        super().__init__(daemon=True)
        self.rng, self.messages, self.to, self.loss = rng, messages, to, loss
        self.out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        if group:
            self.out.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton("127.0.0.1"))
            self.out.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 0)
        self.server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.server.bind(("127.0.0.1", 0))
        self.server.settimeout(0.02)
        self.stop, self.requests, self.lost = False, 0, 0

    def packet(self, first, limit, most=0xFFFE):
        """As many whole messages as fit into `limit` bytes, from number `first` on."""
        blocks, size = [], 20
        for message in self.messages[first - 1 : first - 1 + most]:
            if size + 2 + len(message) > limit:
                break
            blocks.append(struct.pack(">H", len(message)) + message)
            size += 2 + len(message)
        return b"SESSION001" + struct.pack(">QH", first, len(blocks)) + b"".join(blocks), len(blocks)

    def run(self):
        held, first = None, 1
        while first <= len(self.messages):
            packet, count = self.packet(first, self.rng.choice([100, 400, 1400]))
            dice = self.rng.random()
            if dice < self.loss:
                self.lost += 1
            elif dice < self.loss + 0.05 and held is None:
                held = packet
            else:
                for p in [packet] * (2 if dice > 0.95 else 1) + ([held] if held else []):
                    self.out.sendto(p, self.to)
                held = None
            first += count
            if self.rng.random() < 0.1:
                self.answer()
        end = b"SESSION001" + struct.pack(">QH", len(self.messages) + 1, 0)
        self.out.sendto(end, self.to)  # A heartbeat, then the end of the session again and again.
        while not self.stop:
            self.out.sendto(end[:18] + b"\xff\xff", self.to)
            for _ in range(5):
                self.answer()

    def answer(self):
        try:
            request, sender = self.server.recvfrom(100)
        except OSError:
            return
        session, first, count = struct.unpack(">10sQH", request)
        self.requests += 1
        if session == b"SESSION001" and 1 <= first <= len(self.messages) and self.rng.random() > self.loss:
            self.server.sendto(self.packet(first, 1400, count)[0], sender)


# --- Tests ---


def until(session, done, seconds=20):
    """Lets the session run until `done` is true, and logs in again whenever the line breaks."""
    end = time.monotonic() + seconds
    while not done():
        assert time.monotonic() < end, f"waited {seconds} s in vain. {session.problems[-3:]}"
        try:
            session.poll(0.05) if session.socket else session.login()
        except ConnectionError:  # The next round logs in.
            pass


def test_orders(seed):
    """Hundreds of requests over a line that is cut again and again, in the middle of packets too."""
    rng = random.Random(seed)
    server = FakeOuch(seed, cuts=[rng.randint(60, 3000) for _ in range(40)])
    session = OuchSession([server.address], "trader", "Secret")

    def again(act):
        try:
            act()
        except ConnectionError:  # A request is remembered. The next login sends it.
            pass

    until(session, lambda: session.socket)  # The first login can be cut as well.
    refused = 0
    for i in range(600):
        alive = [ref for (_, ref), o in session.orders.items() if o["open"]]
        dice = rng.random()
        if dice < 0.55 or not alive:
            symbol = "NONE" if rng.random() < 0.05 else "AAPL"
            refused += symbol == "NONE"
            again(lambda: session.enter(rng.choice("BSTE"), rng.randint(1, 900), symbol, rng.randint(1, 10**7), cl_ord_id=f"n {i}"))
        elif dice < 0.8:
            again(lambda: session.cancel(rng.choice(alive), rng.choice([0, 0, rng.randint(1, 500)])))
        else:
            again(lambda: session.replace(rng.choice(alive), rng.randint(1, 900), rng.randint(1, 10**7)))
        if rng.random() < 0.3:
            again(lambda: session.poll(0.002) if session.socket else session.login())
    # A cancel that changes nothing gets no answer, ever. Everything else has to be settled.
    until(session, lambda: all(key[0] == "Cancel Order Request" for key in session.pending))
    server.cuts, server.budget = [], 1 << 60  # The line holds from now on.
    # Requests are taken one after the other, so the answer to this one means that all before it are done.
    again(lambda: session.send("Account Query Request"))
    until(session, lambda: ("Account Query Request", 0, 0) not in session.pending)
    until(session, lambda: len(session.messages) == len(server.stream))
    assert session.messages[-1][2]["next_user_ref_num"] == server.last + 1
    assert [n for n, _, _ in session.messages] == list(range(1, len(server.stream) + 1)), "a message is missing or came twice"
    assert not session.problems, session.problems[:5]
    names = [name for _, name, _ in session.messages]
    assert names.count("Rejected") == refused
    assert {ref: (o["open"], o["done"], o["side"], o["price"]) for (_, ref), o in session.orders.items()} == {
        ref: (o[0], o[1], o[2].decode(), o[4]) for ref, o in server.open.items()
    }, "the client and the exchange do not agree about the orders"

    session.logout()  # The fake server has time for one client only.

    # Somebody who knows nothing but the password can build the same state from the beginning.
    other = OuchSession([("127.0.0.1", 1), server.address], "TRADER", "SECRET")  # The first address is dead.
    until(other, lambda: len(other.messages) == len(server.stream))
    assert other.orders == session.orders
    # The first one can have used higher numbers, for a replace that came too late and was ignored without a word.
    assert other.last_ref[0] <= session.last_ref[0]
    other.logout()

    server.over = True
    until(session, lambda: session.ended)
    server.stop = True
    server.join()
    return f"{len(server.stream)} answers, {server.logins} logins, {server.repeats} requests that had to be ignored"


def test_login(_):
    server = FakeOuch(0)
    for session, reason in [(dict(password="wrong"), "A"), (dict(password="secret", session="S9"), "S")]:
        try:
            OuchSession([server.address], "trader", **session).login()
        except PermissionError as error:
            assert str(error).endswith(reason)
        else:
            raise AssertionError("got in")
    # Zero asks for the newest message.
    first = OuchSession([server.address], "trader", "secret")
    first.login()
    first.enter("B", 1, "A", 1)
    first.enter("B", 1, "A", 1)
    until(first, lambda: len([1 for _, name, _ in first.messages if name == "Order Accepted"]) == 2)
    last = len(server.stream)
    first.logout()
    second = OuchSession([server.address], "trader", "secret", next_number=0)
    second.login()
    until(second, lambda: second.messages)
    assert second.messages[0][0] == last
    # A quiet line stays open, since both sides send heartbeats.
    beats, logins, end = server.beats, server.logins, time.monotonic() + 3.3
    while time.monotonic() < end:
        second.poll(0.1)
    assert server.beats - beats >= 2 and server.logins == logins
    # The end of a session is no error.
    server.over, end = True, time.monotonic() + 3
    while not second.ended:
        assert second.poll(0.1) == [] and time.monotonic() < end
    server.stop = True
    server.join()
    return "refusals, the newest message, heartbeats, the end of a session"


def test_bad_server(seed):
    """Whatever a server says, the client ends with Bad or ConnectionError, and never hangs or reads nonsense."""
    welcome = soup(b"A", b"%10s%20d" % (b"S1", 1))
    accept = encode("ouch_out", "Order Canceled", dict(timestamp=1, user_ref_num=1, quantity=1, reason="U"))
    rng = random.Random(seed)
    scripts = {
        "a length of zero": b"\0\0",
        "an unknown type": soup(b"?"),
        "data before the login": soup(b"S", accept) + welcome,
        "another number than asked for": soup(b"A", b"%10s%20d" % (b"S1", 5)),
        "a login that is too long": soup(b"A", b" " * 31),
        "a second login": welcome + welcome,
        "a client's packet": welcome + soup(b"R"),
        "half a packet, then silence": welcome + b"\xff\xff" + b"S",
        "nothing": b"",
        **{f"noise {i}": rng.randbytes(rng.randint(1, 200)) for i in range(5)},
        **{f"noise {i} after the login": welcome + rng.randbytes(rng.randint(1, 200)) for i in range(5)},
    }
    for what, script in scripts.items():
        server = FakeOuch(0, script=script)
        session = OuchSession([server.address], "trader", "secret", silence=0.5)
        end = time.monotonic() + 3
        try:
            session.login(wait=0.5)
            while True:
                session.poll(0.2)
                assert time.monotonic() < end, f"{what}: still listening"
        except (Bad, ConnectionError):
            assert session.socket is None, what
        server.stop = True
    # A message that is wrong inside a good packet is written down, and the next one still counts.
    good = struct.pack(">cQc", b"S", 5, b"S")
    server = FakeOuch(0, script=welcome + soup(b"S", b"S") + soup(b"S", accept) + soup(b"S", good))
    session = OuchSession([server.address], "trader", "secret")
    session.login()
    until(session, lambda: len(session.messages) == 2)
    assert session.messages[1][0] == 3 and session.problems.count == 2, session.problems
    session.close()
    server.stop = True
    return f"{len(scripts) + 1} servers that lie"


def test_prices(seed):
    """A day over multicast with lost, doubled and late packets, heard by one from the start and one who comes at the end."""
    rng = random.Random(seed)
    messages, orders = random_day(rng, 20_000)
    group = "239.192.7.55"
    listener = ItchListener(0, group=group)
    server = FakeMold(rng, messages, (group, listener.port), group=True)
    listener.servers = [server.server.getsockname()]
    late = ItchListener(listener.port, group=group, servers=listener.servers)
    server.start()
    seen, reports = [], []
    end = time.monotonic() + 60
    while not listener.complete:
        seen += listener.poll(0.2)
        assert time.monotonic() < end, f"at {listener.next} of {listener.end}"
    while not late.complete:
        late.poll(0.2)
        assert time.monotonic() < end, f"at {late.next} of {late.end}"
    server.stop = True
    server.join()
    for one in (listener, late):
        assert not one.problems, one.problems[:5]
        assert one.next == len(messages) + 1
        mine = {ref: (o["stock"], o["side"], o["price"], o["shares"]) for ref, o in one.books.orders.items()}
        assert mine == orders, "the books are not the same"
        for stock in set(one.books.stocks.values()):
            for side in "BS":
                levels = {}
                for s, d, price, shares in orders.values():
                    if (s, d) == (stock, side):
                        levels[price] = levels.get(price, 0) + shares
                assert one.books.levels(stock, side) == sorted(levels.items(), reverse=side == "B")
                # The numbers here only go up, so the older order of a price has the lower one.
                queue = one.books.queue(stock, side)
                assert queue == sorted(queue, key=lambda o: (-o[1] if side == "B" else o[1], o[0]))
        reports.append(one.asked)
        one.close()
    assert [n for n, _, _ in seen] == list(range(1, len(messages) + 1))
    assert server.lost and server.requests, "nothing was lost, so nothing was tested"
    return f"{len(messages)} messages, {server.lost} packets lost, {reports[0]} and {reports[1]} requests, {len(orders)} orders left"


def test_bad_prices(seed):
    """Noise, wrong counts and impossible orders. Nothing of it may stop the listener or get into the books.

    UDP may lose a packet, also inside one computer, and macOS hands out an empty one now and then. So a packet that
    did not come is sent again, and the listener has to have noticed exactly what really reached it."""
    rng = random.Random(seed)
    listener = ItchListener(0)
    out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    head = struct.pack(">HH", 1, 0) + bytes(6)
    add = b"A" + head + struct.pack(">QcI8sI", 1, b"B", 100, b"AAPL    ", 50_000)
    listener.session = "SESSION001"

    costs, came, due = {}, collections.Counter(), 0
    hear = listener._packet

    def heard(packet, found):
        nonlocal due
        if packet in costs:  # Otherwise it is not from here.
            due += costs[packet][came[packet] > 0]
            came[packet] += 1
            hear(packet, found)

    listener._packet = heard

    def send(packet, number, problems, again=0):
        """`problems`: how many it is to bring, and `again` if it comes once more. `number`: the next one after it."""
        costs[packet] = problems, again
        before = came[packet]
        for _ in range(5):
            out.sendto(packet, ("127.0.0.1", listener.port))
            end = time.monotonic() + 1
            while came[packet] == before and time.monotonic() < end:
                listener.poll(0.002)
            if came[packet] > before:
                break
        assert came[packet] > before, f"sent five times, and it never came: {packet.hex()}"
        got = listener.next, listener.problems.count
        assert got == (number, due), (got, (number, due), listener.problems[-3:])

    def packed(first, *messages, session=b"SESSION001"):
        return session + struct.pack(">QH", first, len(messages)) + b"".join(struct.pack(">H", len(m)) + m for m in messages)

    whole = packed(1, add)
    send(whole, 2, 0)
    for i in range(1, len(whole)):  # Every cut of a good packet.
        send(whole[:i], 2, 1, again=1)
    for _ in range(300):
        send(rng.randbytes(rng.randrange(1, 300)), 2, 1, again=1)
    send(packed(2, add, session=b"SESSION002"), 2, 1, again=1)
    wrong = [
        add,  # The number is taken.
        b"",
        b"?" + head,
        add[:-1],
        b"D" + head + struct.pack(">Q", 2),  # Never seen.
        b"E" + head + struct.pack(">QIQ", 1, 0, 1),  # Nothing executed.
        b"U" + head + struct.pack(">QQII", 7, 8, 100, 1),
    ]
    send(packed(2, *wrong), 2 + len(wrong), len(wrong))
    assert listener.books.levels("AAPL", "B") == [(50_000, 100)]
    # More than there is: the order is gone.
    send(packed(2 + len(wrong), b"E" + head + struct.pack(">QIQ", 1, 101, 1)), 3 + len(wrong), 1)
    assert not listener.books.orders
    # So many messages from the future that no more fit. The next one still gets in.
    here = listener.next
    listener.HOLD = 5
    send(packed(here + 100, *[b""] * 9), here, 0)
    send(packed(here, add, add), here + 2, 1)  # The second one has a number that is taken.
    assert len(listener.early) == 5
    listener.early.clear()
    assert due >= len(whole) - 1 + 300 + 1 + len(wrong) + 2
    # A heartbeat from far ahead, and no server that could help. It keeps asking, and holds no memory for it.
    listener.servers = [("127.0.0.1", 9)]
    send(packed(2**64 - 1), here + 2, 0)
    listener.poll(0.3)
    assert listener.end == 2**64 - 1 and listener.asked and not listener.early
    listener.close()
    return f"{listener.problems.count} bad packets and messages, all noticed"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seed", type=int, default=1)
    seed = parser.parse_args().seed
    assert len(ALL) == 60
    for test in (test_orders, test_login, test_bad_server, test_prices, test_bad_prices):
        started = time.monotonic()
        print(f"{test.__name__:16} {test(seed)} ({time.monotonic() - started:.0f} s)", flush=True)


if __name__ == "__main__":
    main()
