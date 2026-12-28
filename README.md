# Flux engine

A small exchange that matches buy and sell orders, and an engine that reads market prices. C++20, no third-party libraries.
Both write every message to a numbered log before they use it (a write-ahead log). After a crash, they rebuild themselves from that log.
The tests kill, freeze and damage the real programs. Separate scripts put bugs into the code on purpose, to see if a test catches them.

**AI agents wrote nearly all of the code, the tests and these pages. A student asked for the parts and chose the direction:** [how it was built](HOW-IT-WAS-BUILT.md).

1. **The exchange.** One thread logs each order, matches it by price and then by time, and answers over TCP.
   Prices go out by UDP multicast, sent twice, and a listener that missed one can ask for it again.
2. **The exchange as two copies.** Two programs hold the same log, and a small third one, the witness, helps decide which leads.
   If the leader dies, the other takes over. It has only been run on one computer, never on two.
3. **Nasdaq's published formats.** A program beside the exchange takes orders in OUCH 5.0 over SoupBinTCP and sends every order and trade in ITCH 5.0 over MoldUDP64.
   It makes them from the log, so both copies send the same message under the same number. [What it takes, and what it refuses](NASDAQ-ORDERS.md).
4. **The market data engine**, a separate system on the same kind of log. It reads 48 markets of four crypto exchanges, keeps every order book twice, from two feeds,
   and works out what a whole order would cost across the four. Any saved answer can be checked by replaying the log, as long as its files are kept.

## What it promises

| What is done | What happens | Test, in `tests/` |
|---|---|---|
| The exchange is killed between logging an order and answering it | The order is done exactly once. The trader gets the answer after logging in again | `venue.py kill` |
| The leading copy is killed, frozen or cut off under load, while the other is level with it | The other takes over. No report that a trader was told becomes untrue | `safe.py kill freeze cut` |
| A whole made-up day is played in Nasdaq's formats, with kills, freezes and lost prices | A judge that shares no code with the exchange works out every answer and every price again, and says KEPT | `nasdaq_day.py` |
| Every order of messages, timers, crashes and one blank disk, for small cases | A released order is never replaced. This found a hole that random tests had missed. It covers small cases and is not a proof | `make every-order` |
| Power is cut (imitated) | One machine can lose about the last second of answered orders, and a trader who knows more is told so. Two copies that wait for the disk, and were level, lose nothing they told. **Two copies in memory, as in the fast runs below, stay down for good** | `venue.py power`, `safe.py power no_power` |

[The second page](TESTS-AND-SPEED.md) has many more.

## How fast it is

One Apple M4 laptop, with both copies, the witness and the traders on it. "Half" is p50 and "99%" is p99. [All conditions](TESTS-AND-SPEED.md#speed) are on the second page.

| What | Result | Conditions |
|---|---|---|
| **The open of 8,000 made-up stocks at 10 times its speed**, two copies in memory | half in about 0.1 ms, **99% in 0.57 to 0.86 s** | December 27, five runs, 6.5 million orders in 31 s |
| The same orders, as fast as it goes | 0.91 to 0.94 million orders a second | December 27, five runs, files on a memory disk |
| One order at a time until its report | one exchange: half in 50 µs, 99% in 84. Two copies in memory: 111 and 176. Both on the disk: 16 and 24 ms | December 24, beside 1,000 other orders a second |
| Leader killed until the first trader hears from the other copy | half in 248 ms, at worst 283 | December 24, 40 kills. Nearly all of it is the timeout: 200 ms of silence for one copy, 250 for the other |
| Matching alone | one stock: 18 million commands a second. 8,000 stocks: 8.1 million | December 24 and 26. One thread, no network, no log |
| Market data replay | 2.6 million messages a second | December 24. One core, a recording that is not in this repository |

**Why the 99% is so slow: a queue.** In the first tenth of a second after the open, orders come at about 5 million a second, and the exchange takes about 0.9.
So they line up. About one order in five arrives before the queue is gone, which takes 1.2 to 1.8 s. Most of the others are answered in about 0.1 ms.

**What limits it: one thread.** The leader's main thread matches, asks the system for messages and sends the prices. Flat out it hardly ever rests.

**And the disk of this laptop.** Now and then it takes no writes for a second or longer, from any program. Both copies share it, so the second one does not help.
If nobody is answered for more than the one second that is allowed, **the run is not accepted**, and that happens. The five runs above were accepted. Of three later ones on a busier laptop two were not, there because the program that sends the orders was late itself. No confirmed order was lost in any of the eight.

## Run it

You need clang with C++20, `make` and Python 3.12 or newer. On Linux, add `CXX=clang++` to each `make`.

```
make -j4 all tests && make check                 # build, then the C++ tests: a few minutes
python3 tests/safe.py --kills 20                 # break the exchange that runs as two copies
python3 day/run.py day/scenarios/two-kills.txt   # a made-up day with kills, and what the judge says. 2 minutes
make day                                         # the same on a page, where you do the killing: http://127.0.0.1:8610
```

These listen on 127.0.0.1 only. The tests are timed, so a very busy machine can fail them.
[All tests, and which of them CI runs](TESTS-AND-SPEED.md#run-the-tests). [How to measure the speed again](TESTS-AND-SPEED.md#speed).

## What it does not do

- **It does not trade.** There is no strategy, and nothing here has made or lost money. It is not in production.
- **It has no live connection to a real exchange.** It speaks Nasdaq's published formats, and has never talked to Nasdaq. Its feed is a fake exchange with a seed, or a recording.
- **Two copies become one when one is silent for 0.2 seconds.** Answers stop for that time, and then the other goes on alone. It prints that, but traders are not told.
  If that one is then lost too, trading stops until it is back. If its disk is lost, so is what it told alone.
- **The two copies need changes to run on two machines.** Only the link between them takes an address. Traders and prices stay inside one computer.
- **No code can keep every promise when a disk lies.** If a disk says it saved something and a power cut takes it, orders that were confirmed can be gone, also with two copies if the machine that forgot decides who leads next.
  Then a trader who was told more is stopped or let in nowhere, a price follower calls no old price good, and two logs that differ stop a program. That is checked in the simulator, and for two logs also on the real programs (`safe.py lied rewritten`).
- Orders and answers have no checksum. They stay inside one computer, where not even TCP checks them, so we trust its memory. Over a real network each would need one.
- The exchange has no encryption, and in its own format no passwords: whoever can connect can claim to be any trader. An account that uses Nasdaq's formats has a password, which the program beside the exchange checks. It stands in the setup file and travels as plain text. One program carries up to 16,383 stocks, and nothing stops one trader from using up the room for waiting orders that they share.
- The exchange restarts from a snapshot and forgets what is older, on one machine and as two copies. So a trader who uses our own format can ask for its newest 100,000 reports, not older ones (`--keep-reports`). In Nasdaq's formats every message of the day can be asked for until its session ends. The next day needs new folders.
- The cost of a whole order counts one fee for each exchange, as a share of the money (`--fees-ppm`, zero if not given). Best prices are shown before fees. Fixed fees and volume discounts are left out.
- It uses ordinary sockets, not network cards that skip the operating system.

## Where to look

Start with [`src/log.hpp`](src/log.hpp), then [`src/match.hpp`](src/match.hpp) and [`src/venue.hpp`](src/venue.hpp).
The two copies are in [`src/pair.hpp`](src/pair.hpp) and [`src/safe.hpp`](src/safe.hpp). The rules are at the top of each file.
[DESIGN.md](DESIGN.md) has the eleven decisions worth arguing about, what broke along the way, and why this is not plain Raft.
