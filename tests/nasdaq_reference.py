"""Nasdaq's four formats as tables, with one small reader and one small writer.

    python3 tests/nasdaq_reference.py                    check the tables, the reader and the writer
    python3 tests/nasdaq_reference.py encode < lines     {"format", "message", "fields"} in, hex out
    python3 tests/nasdaq_reference.py decode < lines     {"format", "hex"} in, the message and its fields out
    python3 tests/nasdaq_reference.py random SEED COUNT  valid messages, every type in turn, as JSON with hex
    python3 tests/nasdaq_reference.py bad SEED COUNT     broken messages, each with the reason
    python3 tests/nasdaq_reference.py docs DIR           compare the tables with the text of the documents

This was written from Nasdaq's documents alone, without looking at the C++ code, so
that a mistake in reading them has to be made twice before nobody notices it.
nasdaq_mirror.py compares the two. What it found is settled in NASDAQ-ORDERS.md.

    OUCH 5.0 (October 2025)   www.nasdaqtrader.com/content/technicalsupport/specifications/TradingProducts/OUCH5.0.pdf
    SoupBinTCP 3.00           www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/soupbintcp.pdf
    MoldUDP64 1.00            www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/moldudp64.pdf
    TotalView-ITCH 5.0        www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf

The formats are called ouch_in (trader to exchange), ouch_out, soup, mold and itch. OUCH
has two because the same letter means different things in the two directions.
Two MoldUDP64 packets look alike, so there "decode" needs "message" as well.
In JSON a number is a number, text comes without its padding, and bytes that belong to
another format are hex. An appendage is a list of pairs: [["MinQty", 100]].

What is wrong with a message has a kind:
    type     no message has this type byte
    shape    the bytes do not fit the table: too few, too many, or a length that is not true
    value    they fit, but a field holds something its table does not allow
    option   an option that does not exist, that this message may not carry, or twice the same


Where the documents are unclear, and what is done here
------------------------------------------------------
OUCH
 1. Every message says its options are in Appendix B, cancel reasons in C, reject reasons in D and
    liquidity in E. They are really in A, B, C and D. Taken by title.
 2. "Fixed message length" (1.1) against an appendage of any length. The fixed part is fixed.
 3. The two appendage fields are optional on Cancel, Modify and Account Query, and on ten of the
    answers. For the others nothing is said, so there the length is always present, zero if nothing follows.
    A missing appendage and one with length zero are both read. The writer leaves it out unless it is asked for.
 4. Those ten answers have an appendage only if the request named a UserRefIdx other than zero. But
    Order Modified also lists SharesLocated and LocateBroker. There, any of the three is taken as a reason.
 5. The length in a TagValue is "the remaining length": the tag and the value, so one more than the size
    in the appendix. A footnote there says the size leaves the wrapping out.
 6. Tags 8, 19, 20 and 21 are not in the appendix. They count as unknown.
 7. A price has 8 bytes, a "signed price" (tags 7 and 11) has 4. SecondaryOrdRefNum has the type 'Q', which
    is nowhere explained. Read as an unsigned number of 8 bytes, which is its size.
 8. "The max integer value" is a market order. Of which integer? Taken as the 7FFFFFFF named just before.
    FFFFFFFFFFFFFFFF is refused here, but "bad" never uses it.
 9. "UserRefNums lower than the last" are ignored. An equal one is not mentioned, but they must be unique, so it is too.
10. CustomerType and TradeNow name N as the default in one column and a space in the next. All are read.
    HandleInst also takes a space. PostOnly and SharesLocated do not.
11. AIQ Canceled carries a strategy without a list of codes. Taken from option 29.
12. PriceType has "Q = market maker peg m = midpoint" on one line. Taken as two codes, Q and m.
13. Replace does not list E (after hours) as a time in force, Enter does. Refused on Replace.
    The answers do not list theirs. Taken from Enter Order.
14. Order Replaced does not list all options that Replace may set (Side, SharesLocated and others),
    and Order Accepted does not list LocateBroker. Kept as listed.
15. Whether an option may come twice is open. It says "set", so the reader refuses it. "bad" does not use it.
16. ClOrdID allows letters, digits and spaces. Nothing else is read there, not even a dash.
17. The new display of a Priority Update can only be Y. Kept.
18. "Atomically Replaced and Canceled" is no message of its own. Taken as Order Replaced with state D.
SoupBinTCP
19. The session is padded on the left in Login Accepted. For Login Request nothing is said, for the sequence
    number neither. Written in the same way there: the client repeats what it was told. Read with spaces on
    either side, and with zeros in front.
    The first message is number 1, so Login Accepted can not name 0, and it has to name a session.
20. The history says there is text for a client that asks for a number past the end. There is none.
21. No maximum payload, but the length has 2 bytes and counts the type: at most 65,534 bytes.
22. A length of zero has no type byte. Refused.
MoldUDP64
23. How a session is padded is not said. All ten characters are kept.
24. Whether an End of Session packet can carry messages is not said. It comes "in place of heartbeats", so: none.
25. The first number of a session is not said. SoupBinTCP says 1, so 1. The numbers end at 2^64 - 1.
26. What a server does with a request it cannot fill is not said.
27. Bytes after the last message are not mentioned. Refused.
ITCH
28. No total lengths are stated. They follow from the last field.
29. A price is binary, but the IPO price still has a text about digits and spaces from an older version. Binary.
30. The IPO message (K) has a stock, but its locate code is "always 0". The revision log of August 2, 2013
    says that it is meant. All other messages about a stock have a locate code of 1 or more.
31. Trade (P): the table allows B and S and any order number, the text says always B and zero. Both are
    read, and anything else than B and zero is called odd. "random" makes only B and zero.
32. The cross trade text speaks of an EMC cross. There is no code for it.
33. Near Execution Time has 8 bytes and no unit. Probably nanoseconds since midnight. Any number is read.
34. The ETP flag can be blank, the inverse indicator can not. Kept.
35. Reserved can hold any byte.
All four
36. "Alpha", "alphanumeric" and "ANUM" are not told apart. Read as printable ASCII. Text that is left-justified
    must not start with a space. A firm "should" be in capitals: read as must.
37. Times are "since midnight", and no highest one is given. A time of 24 hours or more is read and called odd.
"""

import json
import random
import re
import struct
import sys
from collections import namedtuple
from pathlib import Path

Field = namedtuple("Field", "name offset length kind allowed", defaults=[None])  # A length of None: up to the end.
Message = namedtuple("Message", "format name code fields options optional")
# `options` are those the message may carry. `optional`: the last two fields may be missing altogether.


class Bad(Exception):
    def __init__(self, kind, why):
        super().__init__(why)
        self.kind = kind


# What a field may hold is None for anything, or a tuple of values and ranges.
DAY = 24 * 60 * 60
NANOS, SECONDS = range(DAY * 10**9), range(DAY)  # What is usual. See 37.
REF = (range(1, 2**32),)  # UserRefNum begins at 1.
SIZE = (range(1, 1_000_000),)
LIMIT = range(0x7735939C + 1)  # Up to $199,999.99.
PRICE = (LIMIT, 0x77359400, 0x7FFFFFFF)  # The last two mean a market order.
PLAIN = (LIMIT,)
PRICE4 = (range(0x77359400 + 1),)  # ITCH goes up to $200,000.
ZERO, FROM_ONE = (0,), (range(1, 2**16),)

SIDE, YES_NO, STATE = tuple("BSTE"), tuple("YN"), tuple("LD")
TIF, CAPACITY, CROSS = tuple("0356E"), tuple("APRO"), tuple("NOCHSREA")
AIQ = tuple("*N" "YDOWR" "ydowr" "ZEPXS" "01245")
CANCEL_REASON = tuple("DEFGHIKQSTUXZe")
REJECT_REASON = (range(0x01, 0x33 + 1), 0x40)
LIQUIDITY = tuple("ACeHiJjkKLMmNnOpqRrtu078" "12359")

# The kinds of field:
#   int, signed    big-endian numbers. nanos, seconds: times
#   char           one character. any: one byte that means nothing
#   alpha          text from the left, spaces after it. alpha_or_blank: all spaces has a meaning of its own
#   caps           the same, without small letters, and may be blank
#   clordid        letters, digits and spaces, anywhere
#   right          text at the right end, spaces before it, and never blank
#   digits         a decimal number at the right end, spaces before it
#   right_or_left, digits_or_left   written the same way, read with spaces on either side
#   fixed          every character counts
#   text, bytes    the rest of the message
#   length         how many bytes follow this field
#   options        the appendage. blocks: MoldUDP64's messages, each behind its length
OPTIONS = {
    name: (tag, Field(name, 2, size, kind, allowed))
    for tag, name, size, kind, allowed in [
        (1, "SecondaryOrdRefNum", 8, "int", None),
        (2, "Firm", 4, "caps", None),
        (3, "MinQty", 4, "int", None),
        (4, "CustomerType", 1, "char", tuple("RN ")),
        (5, "MaxFloor", 4, "int", None),
        (6, "PriceType", 1, "char", tuple("LPMRQm")),
        (7, "PegOffset", 4, "signed", None),
        (9, "DiscretionPrice", 8, "int", PLAIN),
        (10, "DiscretionPriceType", 1, "char", tuple("LPMR")),
        (11, "DiscretionPegOffset", 4, "signed", None),
        (12, "PostOnly", 1, "char", tuple("PN")),
        (13, "RandomReserves", 4, "int", None),
        (14, "Route", 4, "alpha", None),
        (15, "ExpireTime", 4, "int", (range(DAY),)),
        (16, "TradeNow", 1, "char", tuple("YN ")),
        (17, "HandleInst", 1, "char", tuple("IOTQBD ")),
        (18, "BBOWeightIndicator", 1, "char", tuple("0123 SN")),
        (22, "DisplayQuantity", 4, "int", None),
        (23, "DisplayPrice", 8, "int", PLAIN),
        (24, "GroupID", 2, "int", None),
        (25, "SharesLocated", 1, "char", YES_NO),
        (26, "LocateBroker", 4, "alpha", None),
        (27, "Side", 1, "char", SIDE),
        (28, "UserRefIdx", 1, "int", None),
        (29, "AIQStrategy", 1, "char", AIQ),
        (30, "AIQGroupID", 2, "alpha", None),
    ]
}
TAGS = {tag: name for name, (tag, _) in OPTIONS.items()}
INDEX = ("UserRefIdx",)
DISCRETION = ("PegOffset", "DiscretionPrice", "DiscretionPriceType", "DiscretionPegOffset")
AIQ_BOTH = ("AIQStrategy", "AIQGroupID")

FORMATS = {"ouch_in": {}, "ouch_out": {}, "soup": {}, "mold": {}, "itch": {}}
TYPE_AT = {"ouch_in": 0, "ouch_out": 0, "soup": 2, "itch": 0}  # Where the type byte is. MoldUDP64 has none.


def message(format, name, code, *fields, options=(), optional=False):
    FORMATS[format][name] = Message(format, name, code, tuple(Field(*f) for f in fields), options, optional)


def appendage(offset):
    return ("appendage_length", offset, 2, "length"), ("appendage", offset + 2, None, "options")


def inbound(name, code, *fields, **more):
    message("ouch_in", name, code, ("type", 0, 1, "type"), *fields, **more)


def outbound(name, code, *fields, **more):
    message("ouch_out", name, code, ("type", 0, 1, "type"), ("timestamp", 1, 8, "nanos"), *fields, **more)


inbound(
    "Enter Order", "O",
    ("user_ref_num", 1, 4, "int", REF),
    ("side", 5, 1, "char", SIDE),
    ("quantity", 6, 4, "int", SIZE),
    ("symbol", 10, 8, "alpha"),
    ("price", 18, 8, "int", PRICE),
    ("time_in_force", 26, 1, "char", TIF),
    ("display", 27, 1, "char", tuple("YNA")),
    ("capacity", 28, 1, "char", CAPACITY),
    ("intermarket_sweep_eligibility", 29, 1, "char", YES_NO),
    ("cross_type", 30, 1, "char", CROSS),
    ("cl_ord_id", 31, 14, "clordid"),
    *appendage(45),
    options=("Firm", "MinQty", "CustomerType", "MaxFloor", "PriceType", *DISCRETION, "PostOnly", "RandomReserves",
             "ExpireTime", "TradeNow", "HandleInst", "GroupID", "SharesLocated", "LocateBroker", *INDEX, *AIQ_BOTH),
)  # fmt: skip
inbound(
    "Replace Order Request", "U",
    ("orig_user_ref_num", 1, 4, "int", REF),
    ("user_ref_num", 5, 4, "int", REF),
    ("quantity", 9, 4, "int", SIZE),
    ("price", 13, 8, "int", PRICE),
    ("time_in_force", 21, 1, "char", tuple("0356")),
    ("display", 22, 1, "char", tuple("YNA")),
    ("intermarket_sweep_eligibility", 23, 1, "char", YES_NO),
    ("cl_ord_id", 24, 14, "clordid"),
    *appendage(38),
    options=("MinQty", "MaxFloor", "PriceType", "PostOnly", "ExpireTime", "TradeNow", "HandleInst", "RandomReserves",
             *DISCRETION, "SharesLocated", "LocateBroker", *INDEX, "Side", *AIQ_BOTH),
)  # fmt: skip
inbound(
    "Cancel Order Request", "X",
    ("user_ref_num", 1, 4, "int", REF),
    ("quantity", 5, 4, "int"),
    *appendage(9),
    options=INDEX, optional=True,
)  # fmt: skip
inbound(
    "Modify Order Request", "M",
    ("user_ref_num", 1, 4, "int", REF),
    ("side", 5, 1, "char", SIDE),
    ("quantity", 6, 4, "int"),
    *appendage(10),
    options=(*INDEX, "SharesLocated", "LocateBroker"), optional=True,
)  # fmt: skip
inbound(
    "Mass Cancel Request", "C",
    ("user_ref_num", 1, 4, "int", REF),
    ("firm", 5, 4, "caps"),
    ("symbol", 9, 8, "alpha_or_blank"),
    *appendage(17),
    options=("Side", "GroupID", *INDEX),
)  # fmt: skip
for name, code in ("Disable Order Entry Request", "D"), ("Enable Order Entry Request", "E"):
    inbound(name, code, ("user_ref_num", 1, 4, "int", REF), ("firm", 5, 4, "caps"), *appendage(9), options=INDEX)
inbound("Account Query Request", "Q", *appendage(1), options=INDEX, optional=True)

outbound("System Event", "S", ("event_code", 9, 1, "char", tuple("SE")))
outbound(
    "Order Accepted", "A",
    ("user_ref_num", 9, 4, "int", REF),
    ("side", 13, 1, "char", SIDE),
    ("quantity", 14, 4, "int"),
    ("symbol", 18, 8, "alpha"),
    ("price", 26, 8, "int", PRICE),
    ("time_in_force", 34, 1, "char", TIF),
    ("display", 35, 1, "char", tuple("YNAZ")),
    ("order_reference_number", 36, 8, "int"),
    ("capacity", 44, 1, "char", CAPACITY),
    ("intermarket_sweep_eligibility", 45, 1, "char", YES_NO),
    ("cross_type", 46, 1, "char", CROSS),
    ("order_state", 47, 1, "char", STATE),
    ("cl_ord_id", 48, 14, "clordid"),
    *appendage(62),
    options=("Firm", "MinQty", "CustomerType", "MaxFloor", "PriceType", *DISCRETION, "PostOnly", "RandomReserves",
             "Route", "ExpireTime", "TradeNow", "HandleInst", "BBOWeightIndicator", "GroupID", "SharesLocated",
             *INDEX, *AIQ_BOTH),
)  # fmt: skip
outbound(
    "Order Replaced", "U",
    ("orig_user_ref_num", 9, 4, "int", REF),
    ("user_ref_num", 13, 4, "int", REF),
    ("side", 17, 1, "char", SIDE),
    ("quantity", 18, 4, "int"),
    ("symbol", 22, 8, "alpha"),
    ("price", 30, 8, "int", PRICE),
    ("time_in_force", 38, 1, "char", TIF),
    ("display", 39, 1, "char", tuple("YNAZ")),
    ("order_reference_number", 40, 8, "int"),
    ("capacity", 48, 1, "char", CAPACITY),
    ("intermarket_sweep_eligibility", 49, 1, "char", YES_NO),
    ("cross_type", 50, 1, "char", CROSS),
    ("order_state", 51, 1, "char", STATE),
    ("cl_ord_id", 52, 14, "clordid"),
    *appendage(66),
    options=("Firm", "MinQty", "MaxFloor", "PriceType", "PostOnly", "ExpireTime", "TradeNow", "HandleInst",
             "BBOWeightIndicator", *INDEX, *AIQ_BOTH),
)  # fmt: skip
outbound(
    "Order Canceled", "C",
    ("user_ref_num", 9, 4, "int", REF),
    ("quantity", 13, 4, "int"),
    ("reason", 17, 1, "char", CANCEL_REASON),
    *appendage(18),
    options=INDEX, optional=True,
)  # fmt: skip
outbound(
    "AIQ Canceled", "D",
    ("user_ref_num", 9, 4, "int", REF),
    ("decrement_shares", 13, 4, "int"),
    ("reason", 17, 1, "char", ("Q",)),
    ("quantity_prevented_from_trading", 18, 4, "int"),
    ("execution_price", 22, 8, "int", PLAIN),
    ("liquidity_flag", 30, 1, "char", LIQUIDITY),
    ("aiq_strategy", 31, 1, "char", AIQ),
    *appendage(32),
    options=INDEX, optional=True,
)  # fmt: skip
outbound(
    "Order Executed", "E",
    ("user_ref_num", 9, 4, "int", REF),
    ("quantity", 13, 4, "int"),
    ("price", 17, 8, "int", PLAIN),
    ("liquidity_flag", 25, 1, "char", LIQUIDITY),
    ("match_number", 26, 8, "int"),
    *appendage(34),
    options=INDEX,
)  # fmt: skip
outbound(
    "Broken Trade", "B",
    ("user_ref_num", 9, 4, "int", REF),
    ("match_number", 13, 8, "int"),
    ("reason", 21, 1, "char", tuple("ECSX")),
    ("cl_ord_id", 22, 14, "clordid"),
    *appendage(36),
    options=INDEX, optional=True,
)  # fmt: skip
outbound(
    "Rejected", "J",
    ("user_ref_num", 9, 4, "int", REF),
    ("reason", 13, 2, "int", REJECT_REASON),
    ("cl_ord_id", 15, 14, "clordid"),
    *appendage(29),
    options=INDEX, optional=True,
)  # fmt: skip
for name, code in ("Cancel Pending", "P"), ("Cancel Reject", "I"):
    outbound(name, code, ("user_ref_num", 9, 4, "int", REF), *appendage(13), options=INDEX, optional=True)
outbound(
    "Order Priority Update", "T",
    ("user_ref_num", 9, 4, "int", REF),
    ("price", 13, 8, "int", PRICE),
    ("display", 21, 1, "char", ("Y",)),
    ("order_reference_number", 22, 8, "int"),
    *appendage(30),
    options=INDEX, optional=True,
)  # fmt: skip
outbound(
    "Order Modified", "M",
    ("user_ref_num", 9, 4, "int", REF),
    ("side", 13, 1, "char", SIDE),
    ("quantity", 14, 4, "int"),
    *appendage(18),
    options=(*INDEX, "SharesLocated", "LocateBroker"), optional=True,
)  # fmt: skip
outbound(
    "Order Restated", "R",
    ("user_ref_num", 9, 4, "int", REF),
    ("reason", 13, 1, "char", tuple("RP")),
    *appendage(14),
    options=("DisplayQuantity", "DisplayPrice", "SecondaryOrdRefNum", *INDEX),
)  # fmt: skip
outbound(
    "Mass Cancel Response", "X",
    ("user_ref_num", 9, 4, "int", REF),
    ("firm", 13, 4, "caps"),
    ("symbol", 17, 8, "alpha_or_blank"),
    *appendage(25),
    options=("Side", "GroupID", *INDEX),
)  # fmt: skip
for name, code in ("Disable Order Entry Response", "G"), ("Enable Order Entry Response", "K"):
    outbound(name, code, ("user_ref_num", 9, 4, "int", REF), ("firm", 13, 4, "caps"), *appendage(17), options=INDEX)
outbound(
    "Account Query Response", "Q",
    ("next_user_ref_num", 9, 4, "int", REF),
    *appendage(13),
    options=INDEX, optional=True,
)  # fmt: skip


def soup(name, code, *fields):
    message("soup", name, code, ("packet_length", 0, 2, "length"), ("type", 2, 1, "type"), *fields)


soup("Debug Packet", "+", ("text", 3, None, "text"))
soup("Login Accepted Packet", "A", ("session", 3, 10, "right"), ("sequence_number", 13, 20, "digits", (range(1, 10**20),)))
soup("Login Rejected Packet", "J", ("reject_reason_code", 3, 1, "char", tuple("AS")))
soup("Sequenced Data Packet", "S", ("message", 3, None, "bytes"))
soup("Server Heartbeat Packet", "H")
soup("End of Session Packet", "Z")
soup(
    "Login Request Packet", "L",
    ("username", 3, 6, "alpha"),
    ("password", 9, 10, "alpha"),
    ("requested_session", 19, 10, "right_or_left"),
    ("requested_sequence_number", 29, 20, "digits_or_left"),
)  # fmt: skip
soup("Unsequenced Data Packet", "U", ("message", 3, None, "bytes"))
soup("Client Heartbeat Packet", "R")
soup("Logout Request Packet", "O")

END_OF_SESSION = 0xFFFF
SESSION, NUMBER = ("session", 0, 10, "fixed"), ("sequence_number", 10, 8, "int")
message("mold", "Downstream Packet", None, SESSION, NUMBER, ("message_count", 18, 2, "int"), ("messages", 20, None, "blocks"))
message("mold", "Request Packet", None, SESSION, NUMBER, ("requested_message_count", 18, 2, "int"))

SUB_TYPES = tuple(
    "A AI B C CB CF CL CM CO CT CU CW D E EG EI EM EN EU F FI FL G I IR IW IX J L LL M MF ML MT N O P PP PU Q R RC RF "
    "RT RU S SC SI T TC TU U V W WC X Y Z".split()
)
HALT_REASONS = ("", *(
    "T1 T2 T5 T6 T8 T12 H4 H9 H10 H11 O1 LUDP LUDS MWC1 MWC2 MWC3 MWC0 IPO1 M1 M2 "
    "T3 T7 R4 R9 C3 C4 C9 C11 MWCQ R1 R2 IPOQ IPOE".split()
))  # fmt: skip


def itch(name, code, *fields, locate=FROM_ONE):
    head = ("stock_locate", 1, 2, "int", locate), ("tracking_number", 3, 2, "int"), ("timestamp", 5, 6, "nanos")
    message("itch", name, code, ("type", 0, 1, "type"), *head, *fields)


itch("System Event", "S", ("event_code", 11, 1, "char", tuple("OSQMEC")), locate=ZERO)
itch(
    "Stock Directory", "R",
    ("stock", 11, 8, "alpha"),
    ("market_category", 19, 1, "char", tuple("QGSNAPZV ")),
    ("financial_status_indicator", 20, 1, "char", tuple("DEQSGHJKCN ")),
    ("round_lot_size", 21, 4, "int"),
    ("round_lots_only", 25, 1, "char", YES_NO),
    ("issue_classification", 26, 1, "char", tuple("ABCFILNOPQRSTUVW")),
    ("issue_sub_type", 27, 2, "alpha", SUB_TYPES),
    ("authenticity", 29, 1, "char", tuple("PT")),
    ("short_sale_threshold_indicator", 30, 1, "char", tuple("YN ")),
    ("ipo_flag", 31, 1, "char", tuple("YN ")),
    ("luld_reference_price_tier", 32, 1, "char", tuple("12 ")),
    ("etp_flag", 33, 1, "char", tuple("YN ")),
    ("etp_leverage_factor", 34, 4, "int"),
    ("inverse_indicator", 38, 1, "char", YES_NO),
)  # fmt: skip
itch(
    "Stock Trading Action", "H",
    ("stock", 11, 8, "alpha"),
    ("trading_state", 19, 1, "char", tuple("HPQT")),
    ("reserved", 20, 1, "any"),
    ("reason", 21, 4, "alpha", HALT_REASONS),
)  # fmt: skip
itch("Reg SHO Restriction", "Y", ("stock", 11, 8, "alpha"), ("reg_sho_action", 19, 1, "char", tuple("012")))
itch(
    "Market Participant Position", "L",
    ("mpid", 11, 4, "alpha"),
    ("stock", 15, 8, "alpha"),
    ("primary_market_maker", 23, 1, "char", YES_NO),
    ("market_maker_mode", 24, 1, "char", tuple("NPSRL")),
    ("market_participant_state", 25, 1, "char", tuple("AEWSD")),
)  # fmt: skip
itch(  # The levels have 8 decimal places, not 4.
    "MWCB Decline Level", "V",
    ("level_1", 11, 8, "int"),
    ("level_2", 19, 8, "int"),
    ("level_3", 27, 8, "int"),
    locate=ZERO,
)  # fmt: skip
itch("MWCB Status", "W", ("breached_level", 11, 1, "char", tuple("123")), locate=ZERO)
itch(
    "IPO Quoting Period Update", "K",
    ("stock", 11, 8, "alpha"),
    ("ipo_quotation_release_time", 19, 4, "seconds"),
    ("ipo_quotation_release_qualifier", 23, 1, "char", tuple("AC")),
    ("ipo_price", 24, 4, "int", PRICE4),
    locate=ZERO,
)  # fmt: skip
itch(
    "LULD Auction Collar", "J",
    ("stock", 11, 8, "alpha"),
    ("auction_collar_reference_price", 19, 4, "int", PRICE4),
    ("upper_auction_collar_price", 23, 4, "int", PRICE4),
    ("lower_auction_collar_price", 27, 4, "int", PRICE4),
    ("auction_collar_extension", 31, 4, "int"),
)  # fmt: skip
itch(
    "Operational Halt", "h",
    ("stock", 11, 8, "alpha"),
    ("market_code", 19, 1, "char", tuple("QBX")),
    ("operational_halt_action", 20, 1, "char", tuple("HT")),
)  # fmt: skip
ORDER = ("order_reference_number", 11, 8, "int")
ADD = (
    ORDER,
    ("buy_sell_indicator", 19, 1, "char", tuple("BS")),
    ("shares", 20, 4, "int"),
    ("stock", 24, 8, "alpha"),
    ("price", 32, 4, "int", PRICE4),
)
EXECUTED = ORDER, ("executed_shares", 19, 4, "int"), ("match_number", 23, 8, "int")
itch("Add Order", "A", *ADD)
itch("Add Order with MPID Attribution", "F", *ADD, ("attribution", 36, 4, "alpha"))
itch("Order Executed", "E", *EXECUTED)
itch(
    "Order Executed With Price", "C",
    *EXECUTED,
    ("printable", 31, 1, "char", YES_NO),
    ("execution_price", 32, 4, "int", PRICE4),
)  # fmt: skip
itch("Order Cancel", "X", ORDER, ("cancelled_shares", 19, 4, "int"))
itch("Order Delete", "D", ORDER)
itch(
    "Order Replace", "U",
    ("original_order_reference_number", 11, 8, "int"),
    ("new_order_reference_number", 19, 8, "int"),
    ("shares", 27, 4, "int"),
    ("price", 31, 4, "int", PRICE4),
)  # fmt: skip
itch("Trade", "P", *ADD, ("match_number", 36, 8, "int"))
itch(
    "Cross Trade", "Q",
    ("shares", 11, 8, "int"),
    ("stock", 19, 8, "alpha"),
    ("cross_price", 27, 4, "int", PRICE4),
    ("match_number", 31, 8, "int"),
    ("cross_type", 39, 1, "char", tuple("OCH")),
)  # fmt: skip
itch("Broken Trade", "B", ("match_number", 11, 8, "int"))
itch(
    "Net Order Imbalance Indicator", "I",
    ("paired_shares", 11, 8, "int"),
    ("imbalance_shares", 19, 8, "int"),
    ("imbalance_direction", 27, 1, "char", tuple("BSNOP")),
    ("stock", 28, 8, "alpha"),
    ("far_price", 36, 4, "int", PRICE4),
    ("near_price", 40, 4, "int", PRICE4),
    ("current_reference_price", 44, 4, "int", PRICE4),
    ("cross_type", 48, 1, "char", tuple("OCHA")),
    ("price_variation_indicator", 49, 1, "char", tuple("L123456789ABC ")),
)  # fmt: skip
itch("Retail Price Improvement Indicator", "N", ("stock", 11, 8, "alpha"), ("interest_flag", 19, 1, "char", tuple("BSAN")))
itch(
    "Direct Listing with Capital Raise", "O",
    ("stock", 11, 8, "alpha"),
    ("open_eligibility_status", 19, 1, "char", YES_NO),
    ("minimum_allowable_price", 20, 4, "int", PRICE4),
    ("maximum_allowable_price", 24, 4, "int", PRICE4),
    ("near_execution_price", 28, 4, "int", PRICE4),
    ("near_execution_time", 32, 8, "int"),
    ("lower_price_range_collar", 40, 4, "int", PRICE4),
    ("upper_price_range_collar", 44, 4, "int", PRICE4),
)  # fmt: skip

BY_CODE = {f: {m.code: m for m in table.values()} for f, table in FORMATS.items() if f != "mold"}
ALL = [m for table in FORMATS.values() for m in table.values()]
NUMBERS, DECIMAL = ("int", "signed", "nanos", "seconds"), ("digits", "digits_or_left")
PADDED_AFTER = ("alpha", "alpha_or_blank", "caps")


def allows(allowed, value):
    return allowed is None or any(value in a if isinstance(a, range) else value == a for a in allowed)


def end_of_fixed(m):
    """Where the part ends that is always there."""
    fields = m.fields[:-2] if m.optional else m.fields
    return max(f.offset + (f.length or 0) for f in fields)


# --- One field. Reading and writing share the check, so that neither can be milder than the other. ---


def check(f, value):
    if f.kind in NUMBERS:
        if type(value) is not int:
            raise Bad("value", f"{f.name} is a number, not {value!r}")
        half = 256**f.length // 2
        low, high = (-half, half) if f.kind == "signed" else (0, 2 * half)
        if not low <= value < high:
            raise Bad("value", f"{f.name}: {value} does not fit in {f.length} bytes")
    elif f.kind in DECIMAL:
        if type(value) is not int or not 0 <= value < 10**f.length:
            raise Bad("value", f"{f.name} is a number of at most {f.length} digits, not {value!r}")
    elif f.kind != "any":
        if type(value) is not str:
            raise Bad("value", f"{f.name} is text, not {value!r}")
        if not all(" " <= c <= "~" for c in value):
            raise Bad("value", f"{f.name} has a byte that is no printable ASCII: {value!r}")
        if len(value) > f.length or f.kind in ("char", "fixed") and len(value) != f.length:
            raise Bad("value", f"{f.name} has room for {f.length} characters: {value!r}")
        if f.kind in PADDED_AFTER and value != value.strip(" "):
            raise Bad("value", f"{f.name} has a space at an end that must not have one: {value!r}")
        if f.kind == "right" and (not value or value != value.strip(" ")):
            raise Bad("value", f"{f.name} is padded on the left only, and not blank: {value!r}")
        if f.kind == "caps" and value != value.upper():
            raise Bad("value", f"{f.name} must be in capitals: {value!r}")
        if f.kind == "clordid" and not all(c == " " or c.isalnum() for c in value):
            raise Bad("value", f"{f.name} may hold letters, digits and spaces: {value!r}")
    if not allows(f.allowed, value):
        raise Bad("value", f"{f.name} can not be {value!r}")
    return value


def read_field(f, raw):
    if f.kind in NUMBERS:
        return check(f, int.from_bytes(raw, "big", signed=f.kind == "signed"))
    text = raw.decode("latin-1")
    if f.kind == "digits_or_left":
        if not re.fullmatch(" *[0-9]+ *", text):
            raise Bad("value", f"{f.name} is a number, not {text!r}")
        return check(f, int(text))
    if f.kind == "digits":
        digits = text.lstrip(" ")
        # One value has one spelling here, so no zeros in front.
        if not re.fullmatch("0|[1-9][0-9]*", digits):
            raise Bad("value", f"{f.name} is a number padded on the left with spaces, not {text!r}")
        return check(f, int(digits))
    if f.kind in PADDED_AFTER or f.kind == "clordid":
        text = text.rstrip(" ")
    if f.kind == "right":
        text = text.lstrip(" ")
    if f.kind == "right_or_left":
        text = text.strip(" ")
    return check(f, text)


def write_field(f, value):
    check(f, value)
    if f.kind in NUMBERS:
        return value.to_bytes(f.length, "big", signed=f.kind == "signed")
    if f.kind == "any":
        return value.encode("latin-1")
    if f.kind in DECIMAL:
        return str(value).rjust(f.length).encode("ascii")
    if f.kind == "clordid":
        value = value.rstrip(" ")
    return (value.rjust(f.length) if f.kind.startswith("right") else value.ljust(f.length)).encode("ascii")


def write_option(name, value):
    if name not in OPTIONS:
        raise Bad("option", f"there is no option {name!r}")
    tag, f = OPTIONS[name]
    return bytes([1 + f.length, tag]) + write_field(f, value)


def read_options(m, raw):
    out, at = [], 0
    while at < len(raw):
        size = raw[at]
        if size == 0 or at + 1 + size > len(raw):
            raise Bad("shape", f"the option at byte {at} of the appendage says {size} bytes follow")
        tag, value = raw[at + 1], raw[at + 2 : at + 1 + size]
        if tag not in TAGS:
            raise Bad("option", f"there is no option tag {tag}")
        name = TAGS[tag]
        f = OPTIONS[name][1]
        if len(value) != f.length:
            raise Bad("shape", f"{name} has {f.length} bytes, not {len(value)}")
        if name not in m.options:
            raise Bad("option", f"{m.name} can not carry {name}")
        if any(name == had for had, _ in out):
            raise Bad("option", f"{name} comes twice")
        out.append([name, read_field(f, value)])
        at += 1 + size
    return out


def read_blocks(first, count, raw):
    """The messages of a MoldUDP64 packet. Every step moves on by two bytes or more, whatever the count says."""
    out, at = [], 0
    for i in range(0 if count == END_OF_SESSION else count):
        if at + 2 > len(raw):
            raise Bad("shape", f"the packet says {count} messages, but ends after {i}")
        size = int.from_bytes(raw[at : at + 2], "big")
        if at + 2 + size > len(raw):
            raise Bad("shape", f"message {i} says {size} bytes, but the packet ends before that")
        out.append(raw[at + 2 : at + 2 + size].hex())
        at += 2 + size
    if at != len(raw):
        raise Bad("shape", f"{len(raw) - at} bytes after the last message")
    if first + len(out) > 2**64 - 1:
        raise Bad("shape", f"there are no numbers for {len(out)} messages from {first} on")
    return out


# --- One message ---


def find(format, name):
    if format not in FORMATS or name not in FORMATS[format]:
        raise Bad("type", f"there is no message {name!r} in {format!r}")
    return FORMATS[format][name]


def recognize(format, data):
    if format not in TYPE_AT:
        raise Bad("type", f'{format!r} has no type byte, so "message" has to say which one it is')
    at = TYPE_AT[format]
    if len(data) <= at:
        raise Bad("shape", f"{len(data)} bytes end before the type")
    code = chr(data[at])
    if code not in BY_CODE[format]:
        raise Bad("type", f"no message in {format} has the type {code!r}")
    return BY_CODE[format][code]


def decode(format, data, name=None):
    """Bytes to (name, fields). Raises Bad for whatever the documents do not allow."""
    m = find(format, name) if name else recognize(format, data)
    if name and m.code and recognize(format, data) != m:
        raise Bad("type", f"this is not {name}")
    fields = m.fields
    if m.optional and len(data) == end_of_fixed(m):
        fields = fields[:-2]
    out, end = {}, 0
    for f in fields:
        end = len(data) if f.length is None else f.offset + f.length
        if end > len(data) or f.offset > len(data):
            raise Bad("shape", f"{len(data)} bytes end before or inside {f.name}")
        raw = data[f.offset : end]
        if f.kind == "type":
            continue
        if f.kind == "length":
            out[f.name] = int.from_bytes(raw, "big")
            if out[f.name] != len(data) - end:
                raise Bad("shape", f"{f.name} says {out[f.name]}, but {len(data) - end} bytes follow")
        elif f.kind == "options":
            out[f.name] = read_options(m, raw)
        elif f.kind == "blocks":
            out[f.name] = read_blocks(out["sequence_number"], out["message_count"], raw)
        elif f.kind == "bytes":
            out[f.name] = raw.hex()
        elif f.kind == "text":
            out[f.name] = raw.decode("latin-1")  # A character for every byte, so that nothing gets lost.
        else:
            out[f.name] = read_field(f, raw)
    if end != len(data):
        raise Bad("shape", f"{len(data) - end} bytes too many for {m.name}")
    return m.name, out


def encode(format, name, values):
    """(name, fields) to bytes. Lengths can be left out. If they are given, they have to be right."""
    m = find(format, name)
    values = dict(values)
    fields = m.fields
    if m.fields[-1].kind == "options" and values.get("appendage") is None:
        values.pop("appendage", None)
        if m.optional:
            fields = fields[:-2]
        else:
            values["appendage"] = []
    out, lengths = bytearray(), []
    for f in fields:
        value = values.pop(f.name, None)
        if f.kind == "type":
            out += m.code.encode("ascii")
        elif f.kind == "length":
            lengths.append((f, len(out), value))
            out += b"\0\0"
        elif value is None:
            raise Bad("value", f"{f.name} is missing")
        elif f.kind == "options":
            if any(option not in m.options for option, _ in value):
                raise Bad("option", f"{name} may carry {', '.join(m.options)}")
            if len({option for option, _ in value}) != len(value):
                raise Bad("option", "an option comes twice")
            out += b"".join(write_option(*pair) for pair in value)
        elif f.kind == "blocks":
            if len(value) != (0 if values_count == END_OF_SESSION else values_count):
                raise Bad("shape", f"message_count is {values_count}, but there are {len(value)} messages")
            for block in map(bytes.fromhex, value):
                if len(block) > 0xFFFF:
                    raise Bad("shape", f"a message of {len(block)} bytes does not fit")
                out += struct.pack(">H", len(block)) + block
        elif f.kind == "bytes":
            out += bytes.fromhex(value)
        elif f.kind == "text":
            out += value.encode("latin-1")
        else:
            out += write_field(f, value)
        if f.name == "message_count":
            values_count = value
    if values:
        raise Bad("value", f"{name} has no field {', '.join(values)}")
    for f, at, given in lengths:
        follows = len(out) - at - 2
        if follows > 0xFFFF or given not in (None, follows):
            raise Bad("shape", f"{f.name} would have to be {follows}, not {given}")
        out[at : at + 2] = struct.pack(">H", follows)
    return bytes(out)


CROSS_FOR = {"I": "OC", "O": "R", "T": "R", "Q": "R", "B": "E", "D": "H", " ": "".join(CROSS)}


def odd(format, name, f):
    """What the text around the tables says about fields that belong together. Every single field may still be fine."""
    m, out = find(format, name), []
    options = dict(f.get("appendage") or [])
    for field in m.fields:
        if field.kind in ("nanos", "seconds") and f[field.name] not in (NANOS if field.kind == "nanos" else SECONDS):
            out.append(f"{field.name} is after midnight")
    if name == "Stock Directory":
        ours, other = f["market_category"] in "QGS", f["market_category"] in "NAPZV"
        for field in "financial_status_indicator", "ipo_flag":
            if ours and f[field] == " " or other and f[field] != " ":
                out.append(f"{field} is for stocks listed on Nasdaq, and only for them")
    if format == "itch" and name == "Trade" and (f["buy_sell_indicator"], f["order_reference_number"]) != ("B", 0):
        out.append("a trade always says B and order number zero")
    if name == "IPO Quoting Period Update" and f["ipo_quotation_release_qualifier"] == "C":
        if f["ipo_quotation_release_time"] or f["ipo_price"]:
            out.append("a canceled IPO has the time zero and the price zero")
    if name in ("Enter Order", "Replace Order Request") and f["time_in_force"] == "6" and not options.get("ExpireTime"):
        out.append("time in force 6 needs an ExpireTime")
    if "cross_type" in f and f["cross_type"] not in CROSS_FOR.get(options.get("HandleInst"), "".join(CROSS)):
        out.append("this HandleInst belongs to another cross type")
    if format == "ouch_out" and m.optional and "appendage" in f:
        if not options.get("UserRefIdx") and not (name == "Order Modified" and options):
            out.append("an appendage comes only with a UserRefIdx that is not zero")
    return out


# --- Making messages up ---

UPPER, DIGIT = "ABCDEFGHIJKLMNOPQRSTUVWXYZ", "0123456789"
PRINTABLE = "".join(map(chr, range(32, 127)))


def some(rng, letters, low, high):
    return "".join(rng.choice(letters) for _ in range(rng.randint(low, high)))


def random_value(rng, f):
    """Often a value at an edge: that is where mistakes are."""
    if f.kind in NUMBERS + DECIMAL:
        top = 10**f.length if f.kind in DECIMAL else 256**f.length
        shift = top // 2 if f.kind == "signed" else 0
        usual = {"nanos": (NANOS,), "seconds": (SECONDS,)}.get(f.kind)
        part = rng.choice(f.allowed or usual or (range(-shift, top - shift),))
        if not isinstance(part, range):
            return part
        low, high = part[0], part[-1]
        small = rng.randint(max(low, 0), min(high, 100_000))
        return rng.choice([low, high, small, small, rng.randint(low, high)])
    if f.allowed:
        return rng.choice(f.allowed)
    if f.kind == "any":
        return chr(rng.randrange(256))
    if f.kind == "fixed":
        return some(rng, UPPER + DIGIT, f.length, f.length)
    if f.kind == "text":
        return some(rng, PRINTABLE, 0, 60)
    if f.kind == "bytes":
        return rng.randbytes(rng.choice([0, 1, rng.randrange(60), 300])).hex()
    if f.kind == "blocks":
        return [rng.randbytes(rng.choice([0, 1, rng.randrange(50)])).hex() for _ in range(rng.choice([0, 1, 2, 9]))]
    if f.kind == "clordid":
        return some(rng, UPPER + UPPER.lower() + DIGIT + " ", 0, f.length).rstrip(" ")
    blank_too = f.kind in ("alpha_or_blank", "caps", "right_or_left")
    return some(rng, UPPER + DIGIT, 0 if blank_too and rng.random() < 0.3 else 1, f.length)


def random_fields(rng, m):
    while True:
        values = {f.name: random_value(rng, f) for f in m.fields if f.kind not in ("type", "length", "options")}
        if m.options and not (m.optional and rng.random() < 0.5):
            chosen = rng.sample(m.options, rng.choice([0, 1, rng.randint(0, len(m.options)), len(m.options)]))
            values["appendage"] = [[name, random_value(rng, OPTIONS[name][1])] for name in chosen]
        if "messages" in values:
            values["sequence_number"] = min(values["sequence_number"], 2**64 - 1 - len(values["messages"]))
            last = not values["messages"] and rng.random() < 0.5
            values["message_count"] = END_OF_SESSION if last else len(values["messages"])
        if not odd(m.format, m.name, values):
            return values


def random_message(rng, m):
    data = encode(m.format, m.name, random_fields(rng, m))
    return {"format": m.format, "message": m.name, "fields": decode(m.format, data, m.name)[1], "hex": data.hex()}


def damages(rng, m, data, values):
    """Every way to break this message that the documents clearly forbid: (kind, reason, bytes)."""

    def put(at, new):
        return data[:at] + new + data[at + len(new) :]

    cut = rng.choice([k for k in range(len(data)) if not (m.optional and k == end_of_fixed(m))])
    yield "shape", f"cut off after {cut} of {len(data)} bytes", data[:cut]
    more = rng.randint(1, 3)
    yield "shape", f"{more} bytes too many", data + b"\xff" * more
    if m.code:
        unused = rng.choice([c for c in range(256) if chr(c) not in BY_CODE[m.format]])
        yield "type", f"type byte {unused:#04x}", put(TYPE_AT[m.format], bytes([unused]))
    for f in m.fields:
        if f.name not in values:
            continue
        what = f"{f.name} at byte {f.offset}"
        if f.kind == "length":
            wrong = rng.choice([n for n in (0, values[f.name] - 1, values[f.name] + 1, 0xFFFF) if 0 <= n != values[f.name]])
            yield "shape", f"{what} says {wrong}, not {values[f.name]}", put(f.offset, struct.pack(">H", wrong))
        elif f.kind == "int" and f.allowed:
            edges = {n + d for a in f.allowed for n in ((a[0], a[-1]) if isinstance(a, range) else (a,)) for d in (-1, 1)}
            edges = sorted(n for n in edges if 0 <= n < 256**f.length and not allows(f.allowed, n))
            if edges:
                wrong = rng.choice(edges)
                yield "value", f"{what} is {wrong}", put(f.offset, wrong.to_bytes(f.length, "big"))
        elif f.kind in DECIMAL:
            wrong = rng.choice([b"x", b"-", b"\0", b"."])
            yield "value", f"{what} ends in {wrong!r}", put(f.offset + f.length - 1, wrong)
        elif f.kind in ("char", "alpha", "alpha_or_blank", "caps", "clordid", "right", "right_or_left", "fixed"):
            wrong = rng.choice([0, 9, 127, 128, 255])
            yield "value", f"{what} has the byte {wrong:#04x}", put(f.offset + rng.randrange(f.length), bytes([wrong]))
            if f.allowed and f.length == 1:
                wrong = rng.choice([c for c in PRINTABLE if c not in f.allowed])
                yield "value", f"{what} is {wrong!r}", put(f.offset, wrong.encode())
            if f.allowed and f.length > 1:
                yield "value", f"{what} is a code nobody has", put(f.offset, b"?" * f.length)
            if f.kind == "alpha" and f.length > 1 and m.format != "soup":
                yield "value", f"{what} starts with a space", put(f.offset, b" Q".ljust(f.length))
            if f.kind == "caps":
                yield "value", f"{what} has a small letter", put(f.offset, b"abcd")
        elif f.kind == "options":
            head, body = data[: f.offset - 2], data[f.offset :]

            def add(option):
                return head + struct.pack(">H", len(body) + len(option)) + body + option

            tag = rng.choice([t for t in range(256) if t not in TAGS])
            yield "option", f"option tag {tag} does not exist", add(bytes([2, tag, 0]))
            name = rng.choice([n for n in OPTIONS if n not in m.options])
            yield "option", f"{m.name} can not carry {name}", add(write_option(name, random_value(rng, OPTIONS[name][1])))
            name = rng.choice(m.options)
            tag, option = OPTIONS[name]
            size = rng.choice([s for s in (0, 1, option.length - 1, option.length + 1) if s != option.length])
            yield "shape", f"{name} with {size} bytes, not {option.length}", add(bytes([1 + size, tag]) + bytes(size))
            yield "shape", "an option of length 0, so without a tag", add(b"\0")
            yield "shape", "an option that goes on after the end", add(bytes([200, tag]))
        elif f.kind == "blocks" and values["messages"]:
            count = len(values["messages"])
            wrong = rng.choice([count - 1, count + 1, 0xFFFE])
            yield "shape", f"says {wrong} messages, but has {count}", put(18, struct.pack(">H", wrong))
            last = len(data) - len(values["messages"][-1]) // 2 - 2
            yield "shape", "the last message goes on after the end", put(last, b"\xff\xff")


def random_bad(rng, m):
    good = random_message(rng, m)
    kind, reason, data = rng.choice(list(damages(rng, m, bytes.fromhex(good["hex"]), good["fields"])))
    return {"format": m.format, "message": m.name, "hex": data.hex(), "kind": kind, "reason": reason}


def made_up(seed, count, make):
    rng = random.Random(seed)
    order = list(ALL)
    for i in range(count):
        if i % len(order) == 0:
            rng.shuffle(order)
        yield make(rng, order[i % len(order)])


# --- Checks ---

# How long each ITCH message is, and where each OUCH appendage starts, typed in a second time. Nasdaq states the
# OUCH ones as the offset of the appendage. For ITCH it states none, so these are the last offset plus its length.
LENGTHS = {
    "itch": dict(S=12, R=39, H=25, Y=20, L=26, V=35, W=12, K=28, J=35, h=21, A=36, F=40, E=31, C=36, X=23, D=19, U=35,
                 P=44, Q=40, B=19, I=50, N=20, O=48),
    "ouch_in": dict(O=47, U=40, X=11, M=12, C=19, D=11, E=11, Q=3),
    "ouch_out": dict(S=10, A=64, U=68, C=20, D=34, E=36, B=38, J=31, P=15, I=15, T=32, M=20, R=16, X=27, G=19, K=19, Q=15),
    "soup": {"+": 3, "A": 33, "J": 4, "S": 3, "H": 3, "Z": 3, "L": 49, "U": 3, "R": 3, "O": 3},
    "mold": {None: 20},
}  # fmt: skip


def check_tables():
    for m in ALL:
        at = 0
        for f in m.fields:
            assert f.offset == at, f"{m.format} {m.name}: {f.name} starts at {f.offset}, the one before ends at {at}"
            assert f.length or f is m.fields[-1], f"{m.name}: only the last field can have an open end"
            assert f.kind not in ("char", "type") or f.length == 1
            for a in f.allowed or ():
                assert isinstance(a, range) or len(str(a)) <= f.length or f.kind == "int", (m.name, f.name, a)
            at += f.length or 0
        assert at == LENGTHS[m.format][m.code], f"{m.format} {m.name} has {at} bytes"
        assert len({f.name for f in m.fields}) == len(m.fields)
        assert set(m.options) <= set(OPTIONS)
    for format, table in FORMATS.items():
        assert len({m.code for m in table.values()}) == len(table) or format == "mold", f"a type twice in {format}"
        assert format == "mold" or {m.code for m in table.values()} == set(LENGTHS[format])


def check_by_hand():
    """Bytes put together with nothing but the documents and struct, not with the tables."""
    order = struct.pack(">cIcI8sQccccc14s", b"O", 7, b"B", 300, b"AAPL    ", 1_895_000, b"0", b"Y", b"A", b"N", b"N", b"my order 1    ")
    fields = dict(user_ref_num=7, side="B", quantity=300, symbol="AAPL", price=1_895_000, time_in_force="0", display="Y",
                  capacity="A", intermarket_sweep_eligibility="N", cross_type="N", cl_ord_id="my order 1")  # fmt: skip
    assert encode("ouch_in", "Enter Order", fields) == order + b"\0\0"
    fields["appendage"] = [["MinQty", 100], ["PegOffset", -1], ["UserRefIdx", 3]]
    options = b"\x05\x03\0\0\0\x64" + b"\x05\x07\xff\xff\xff\xff" + b"\x02\x1c\x03"
    assert encode("ouch_in", "Enter Order", fields) == order + b"\0\x0f" + options
    assert encode("ouch_in", "Account Query Request", {}) == b"Q"
    assert encode("ouch_in", "Account Query Request", {"appendage": []}) == b"Q\0\0"
    # The hex the document itself gives for its three special prices.
    assert (LIMIT[-1], *PRICE[1:]) == (1999_999_900, 2000_000_000, 2147_483_647)
    assert PRICE4[0][-1] == 200_000_0000 == 0x77359400

    accepted = b"\0\x1fA" + b"         7" + b"                  12"
    assert decode("soup", accepted) == ("Login Accepted Packet", dict(packet_length=31, session="7", sequence_number=12))
    login = b"\0\x2fL" + b"TRADER" + b"secret    " + b" " * 10 + b" " * 19 + b"1"
    fields = dict(username="TRADER", password="secret", requested_session="", requested_sequence_number=1)
    assert encode("soup", "Login Request Packet", fields) == login
    assert encode("soup", "Client Heartbeat Packet", {}) == b"\0\x01R"

    delete = b"D" + struct.pack(">HH", 9, 0) + (34_200_000_000_000).to_bytes(6, "big") + struct.pack(">Q", 77)
    fields = dict(stock_locate=9, tracking_number=0, timestamp=34_200_000_000_000, order_reference_number=77)
    assert decode("itch", delete) == ("Order Delete", fields)
    packet = b"SESSION001" + struct.pack(">QH", 5, 2) + b"\0\x13" + delete + b"\0\0"
    fields = dict(session="SESSION001", sequence_number=5, message_count=2, messages=[delete.hex(), ""])
    assert decode("mold", packet, "Downstream Packet") == ("Downstream Packet", fields)
    assert encode("mold", "Downstream Packet", fields) == packet


def expect(kind, format, data, name=None):
    try:
        got = decode(format, data, name)
    except Bad as bad:
        assert bad.kind == kind, f"{format} {name} {data.hex()}: {bad} is {bad.kind}, not {kind}"
        return
    raise AssertionError(f"{format} {data.hex()} was read as {got}, but is wrong ({kind})")


def check_both_ways(seed, rounds):
    for line in made_up(seed, rounds * len(ALL), random_message):
        data = bytes.fromhex(line["hex"])
        assert encode(line["format"], line["message"], line["fields"]) == data, line
        assert not odd(line["format"], line["message"], line["fields"]), line
        assert json.loads(json.dumps(line)) == line


def check_every_code():
    """Each code that is allowed is read back, and each of the other characters is refused."""
    rng, tried = random.Random(1), 0
    for m in ALL:
        fields = [(f, None) for f in m.fields if f.kind == "char"]
        fields += [(OPTIONS[n][1], n) for n in m.options if OPTIONS[n][1].kind == "char"]
        for f, option in fields:
            values = random_fields(rng, m)
            for c in PRINTABLE:
                if option:
                    values["appendage"] = [[option, c]]
                else:
                    values[f.name] = c
                try:
                    data = encode(m.format, m.name, values)
                    read = True
                except Bad:
                    read = False
                assert read == allows(f.allowed, c), (m.name, f.name, c)
                if read:
                    assert encode(m.format, m.name, decode(m.format, data)[1]) == data
                tried += 1
    return tried


def check_bad(seed, rounds):
    rng, count = random.Random(seed), 0
    for _ in range(rounds):
        for m in ALL:
            good = random_message(rng, m)
            for kind, reason, data in damages(rng, m, bytes.fromhex(good["hex"]), good["fields"]):
                try:
                    expect(kind, m.format, data, m.name if m.format == "mold" else None)
                except AssertionError as wrong:
                    raise AssertionError(f"{m.name}, {reason}: {wrong}") from None
                count += 1
    # An option twice is not in "bad", since the document leaves it open. The reader does refuse it.
    expect("option", "ouch_in", b"Q\0\x06\x02\x1c\x01\x02\x1c\x01")
    expect("shape", "soup", b"\0\0")
    expect("shape", "itch", b"")
    return count


def check_noise(seed, count):
    """Any bytes at all. Either Bad, or a message that is written again exactly as it was."""
    rng, read = random.Random(seed), 0
    for i in range(count):
        m = rng.choice(ALL)
        if i % 2:
            data = bytearray(encode(m.format, m.name, random_fields(rng, m)))
            for _ in range(rng.randint(1, 3)):
                if data:
                    data[rng.randrange(len(data))] = rng.choice([0, 1, 32, 48, 255, rng.randrange(256)])
        else:
            data = bytearray(rng.randbytes(rng.randrange(80)))
            if m.code and len(data) > TYPE_AT[m.format]:
                data[TYPE_AT[m.format]] = ord(m.code)
        try:
            name, fields = decode(m.format, bytes(data), None if m.code else m.name)
        except Bad:
            continue
        read += 1
        again = encode(m.format, name, fields)
        # A login has more than one spelling. See 19.
        assert again == data or name == "Login Request Packet" and decode(m.format, again)[1] == fields, (name, data.hex())
    return read


def check_docs(folder):
    """Pulls every "offset, length" pair out of the documents' text and compares it with the tables, message by message.
    It needs the text of the PDFs, which is Nasdaq's and not in this repository: pdftotext -layout FILE.pdf"""
    row = re.compile(r"(?:^|\s)(\d{1,2})\s+(\d{1,2}|var|variable)\s+([^\d\s]\S*)", re.I)
    option = re.compile(r"^\s*(\d{1,2})\s{2,}([A-Z][A-Za-z ]+?)\s{2,}(\d)\s{2,}\S")
    for file, start, formats in [
        ("OUCH5.0.txt", "2.1. ", ("ouch_in", "ouch_out")),
        ("NQTVITCHspecification.txt", "1.1 System", ("itch",)),
        ("soupbintcp.txt", "2.1 Debug", ("soup",)),
        ("moldudp64.txt", "Downstream Packet Header", ("mold",)),
    ]:
        text = (Path(folder) / file).read_text(errors="replace")
        text = text[text.rindex("\n", 0, [m.start() for m in re.finditer(re.escape(start), text)][-1]) :]
        found, tags = [], {}
        for line in re.split("Appendix A [–-]", text)[0].splitlines():
            if hit := row.search(line):
                offset, length = int(hit[1]), None if hit[2].lower().startswith("var") else int(hit[2])
                if offset == 0:
                    found.append([])
                if found:
                    found[-1].append((offset, length, hit[3].strip("‘’'“”\"").strip("‘’'“”\"")))
        for line in text.splitlines():
            if hit := option.match(line):
                tags[int(hit[1])] = (hit[2].replace(" ", ""), int(hit[3]))
        mine = [m for format in formats for m in FORMATS[format].values()]
        assert len(found) == len(mine), f"{file} has {len(found)} tables, here are {len(mine)}"
        fields = 0
        for m, rows in zip(mine, found if file != "NQTVITCHspecification.txt" else by_code(mine, found)):
            pairs = [(f.offset, f.length) for f in m.fields if f.kind != "blocks"]
            assert [r[:2] for r in rows] == pairs, f"{file}, {m.name}: {rows} in the document, {pairs} here"
            if m.code:
                code = next(r[2] for r in rows if r[0] == TYPE_AT[m.format])
                assert code == m.code, f"{file}, {m.name}: type {code} in the document"
            fields += len(rows)
        print(f"{file}: {len(found)} tables with {fields} fields are the same here")
        if file.startswith("OUCH"):
            assert tags == {tag: (name, f.length) for name, (tag, f) in OPTIONS.items()}, tags
            print(f"{file}: {len(tags)} options have the same tag, name and size")


def by_code(mine, found):
    codes = {rows[0][2]: rows for rows in found}
    return [codes[m.code] for m in mine]


def self_check():
    check_tables()
    check_by_hand()
    check_both_ways(seed=1, rounds=60)
    codes, broken, read = check_every_code(), check_bad(seed=2, rounds=20), check_noise(seed=3, count=20_000)
    print(f"{len(ALL)} messages and {len(OPTIONS)} options: no holes, no overlaps, lengths as documented")
    print(f"{60 * len(ALL)} random messages written and read, {codes} characters tried in fields with codes")
    print(f"{broken} broken messages refused for the right reason, 20000 of noise survived ({read} were readable)")


# --- Command line ---


def main(args):
    command = args[0] if args else "check"
    failed = False
    if command == "check":
        self_check()
    elif command == "docs" and len(args) == 2:
        check_docs(args[1])
    elif command in ("random", "bad") and len(args) == 3:
        for line in made_up(int(args[1]), int(args[2]), random_message if command == "random" else random_bad):
            print(json.dumps(line))
    elif command in ("encode", "decode") and len(args) == 1:
        # One line out for each line in, also for a wrong one, so that the two stay side by side.
        for line in filter(str.strip, sys.stdin):
            try:
                asked = json.loads(line)
                if command == "encode":
                    print(encode(asked["format"], asked["message"], asked["fields"]).hex())
                    continue
                name, fields = decode(asked["format"], bytes.fromhex(asked["hex"]), asked.get("message"))
                out = {"format": asked["format"], "message": name, "fields": fields}
                if strange := odd(asked["format"], name, fields):
                    out["odd"] = strange
            except (Bad, KeyError, TypeError, ValueError, AttributeError) as error:
                failed = True
                kind = getattr(error, "kind", "input")
                if command == "encode":
                    print(f"error {kind}: {error}")
                    continue
                out = {"error": str(error), "kind": kind}
            print(json.dumps(out))
    else:
        print(__doc__.split("\n\nThis was")[0], file=sys.stderr)
        return 2
    return int(failed)


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except BrokenPipeError:  # Whoever read the output has had enough, like `head`.
        sys.stderr.close()
        sys.exit(1)
