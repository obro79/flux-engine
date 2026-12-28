# Flux engine

A small exchange that matches buy and sell orders, and an engine that reads market prices. C++20, no third-party libraries.
Both write every message to a numbered log before they use it (a write-ahead log). After a crash, they rebuild themselves from that log.
The tests kill, freeze and damage the real programs. Separate scripts put bugs into the code on purpose, to see if a test catches them.

**AI agents wrote nearly all of the code, the tests and these pages. A student asked for the parts and chose the direction:** [how it was built](HOW-IT-WAS-BUILT.md).

1. **The log and the matching core.** Traders send orders over TCP. One thread logs each order, matches it by price and then by time, and answers.
   Prices go out by UDP multicast, sent twice, and a listener that missed one can ask for it again.
2. **The market data engine**, a separate system on the same kind of log. It reads the message formats of four crypto exchanges, 48 markets in all. It keeps every order book twice, from two feeds,
   and works out what a whole order would cost across the four. Any saved answer can be checked by replaying the log, as long as its files are kept.
3. **The exchange as two copies**, the harder extra part. Two programs hold the same log, and a small third one helps decide which leads.
   If the leader dies, the other takes over. It has only been run on one computer, never on two.
4. **Orders and prices in Nasdaq's published formats.** A program beside the exchange takes orders in OUCH 5.0 over SoupBinTCP and sends every order and trade in ITCH 5.0 over MoldUDP64.
   It makes them from the log, so both copies send the same message under the same number. [What it takes, and what it refuses with which code](NASDAQ-ORDERS.md).

## What it survives

Each row is a test that runs the real programs. [The second page](TESTS-AND-SPEED.md) has more.

| What is done | What happens | Test, in `tests/` |
|---|---|---|
| The exchange is killed between logging an order and answering it | The order is done exactly once. The trader gets the answer after logging in again | `venue.py kill` |
| The market data programs are killed one at a time, at random moments | No message is missing from both logs. The books end equal to the fake exchange's own | `break_it.py kill` |
| Messages are lost or damaged on one feed | The other copy of the book is used. The broken one is thrown away, not patched | `break_it.py lie header` |
| The leading copy is killed, frozen or cut off under load, while the other is level with it | The other takes over. No report that a trader was told becomes untrue | `safe.py kill freeze cut` |
| Clients written from Nasdaq's documents alone trade while machines are killed, connections break at any byte, and price packets are lost on both lines | Each gets every answer once. The books that a listener builds are the exchange's own | `nasdaq_trade.py restart kills` |
| The exchange deletes its old log, and the program that speaks Nasdaq's formats is killed at each step of saving, is away for too long, or loses its disk | Every message of the day can still be asked for, on both machines, and is the same bit for bit | `nasdaq_forgets.py` |
| A whole made-up day is played in Nasdaq's published formats, with kills, freezes and lost prices | A judge that shares no code with the exchange works out every answer and every price again. It says KEPT with the logs of both machines, and also from outside, with only what the traders and the public got | `nasdaq_day.py` |
| Every order of messages, timers, crashes and one blank disk, for small cases | A released order is never replaced. This found a hole that random tests had missed. It covers small cases and is not a proof | `make every-order` |
| Power is cut (imitated; the test of the two copies needs macOS) | One machine can lose about the last second of answered orders. A trader who knows more than the log is told so. Two copies that wait for the disk, and were level, lose nothing they told | `venue.py power`, `build/feed`, `safe.py power` |

## How fast it is

One Apple M4 laptop, December 24, 2026. "Half" is p50 and "99%" is p99. Not repeated on another machine, and the raw output was not kept.
[All conditions](TESTS-AND-SPEED.md#speed) are on the second page, with the commands to measure again.

| What | Result | Conditions |
|---|---|---|
| Matching core alone | 18 million commands a second, 55 ns each on average | One thread, no network, no log. Refused commands left out, 5% cancels (real markets have far more), new prices within 200 ticks |
| Order sent until its report, one exchange | half in 50 µs, 99% in 84 µs | TCP on the same laptop, one small order at a time, sent right after a price change, beside 1,000 others a second. Logged first, on the disk within about a second |
| The same with two copies | half in 111 µs | Both copies on this laptop, both have the order in memory. If both must have it on the disk: 16 ms |
| Leader killed until the first of three traders hears from the other copy | half in 248 ms, at worst 283 | 40 kills, waiting for the disk, both copies on this laptop. Nearly all of it is the timeout: 200 ms of silence for one copy, 250 for the other |
| Market data replay | 2.6 million messages a second | One core, one log of 844,707 recorded messages, an answer after each. The recording is not in this repository |
| Market data live, message due until its answer can be read | half in 39 µs, 99% in 76 µs | Fake exchange, 2,000 messages a second, one run. An idle engine sleeps 50 µs between looks |

## Run it

You need clang with C++20, `make` and Python 3.12 or newer. On Linux, add `CXX=clang++` to each `make`. Some tests call `c++` themselves, so that has to exist too.

```
make -j4 all tests && make check      # build, then the C++ tests: a few minutes
python3 tests/break_it.py             # break the market data programs
python3 tests/venue.py                # break the exchange
python3 tests/safe.py --kills 20      # break the exchange that runs as two copies
python3 tests/nasdaq_trade.py         # the same through Nasdaq's formats
python3 tests/nasdaq_deaths.py        # and deaths at every point of one short story, a login for each number
python3 tests/nasdaq_forgets.py       # and a log that forgets, while gateways and disks are lost
python3 tests/nasdaq_attack.py        # and random orders and bytes, against another reading of the documents
python3 tests/nasdaq_bytes.py         # and every byte of a day with kills, held against the documents once more
python3 tests/nasdaq_found.py         # and what was once found in it, like a record that stopped both gateways for good
make gateway                          # and gateways that are away for too long, in the dark, frozen or without a disk. 20 minutes
make closely                          # what must not happen with two machines, seen from close by
sudo make real-disk                   # a small disk that fills up, breaks and loses its power. Linux only
make sim                              # thousands of random faults, repeatable from a seed
make every-order                      # every order of events, for small cases of the failover rules. 3 minutes, 4 cores
make fuzz                             # any bytes at all, wherever bytes come in from outside
python3 tests/day_judge.py            # a made-up day with kills, judged by a program that shares no rule with the exchange
python3 tests/day_stage.py            # a made-up trading day with faults: can its verdict be fooled? 7 minutes
python3 tests/nasdaq_day.py           # the same in Nasdaq's formats, judged with the logs and then without them. 5 minutes
make day                              # play such a day and kill the exchange, on a page: http://127.0.0.1:8610
python3 day/run.py day/scenarios/two-kills.txt   # the same from a file, without a page
python3 day/run.py day/scenarios/many-stocks.txt # 300 made-up stocks from 9:30 to 16:00 in 90 seconds, in OUCH and ITCH, with kills
make demo                             # break it yourself, on a page: http://127.0.0.1:8600
make live                             # the engine and the exchange at work, on a page
```

These commands listen on 127.0.0.1 only. The tests are timed, so a very busy machine can fail them. Do not run them as root: a few checks need file permissions to count.
CI runs all of them down to `nasdaq_day.py` on Linux (Intel and ARM) and macOS, but `make fuzz`, `make every-order` and `make real-disk` only on Linux, and `day_stage.py` in a short form. Some of the imitated power cuts are skipped on Linux.
It does not run the pages, the scripts that plant bugs, or those that measure speed ([how](TESTS-AND-SPEED.md#speed)).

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
