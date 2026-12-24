# Flux engine

A market data engine and a small exchange, in C++20 with no libraries.
Both write every input to a numbered log first and rebuild everything else from it, and the tests kill, cut, freeze and damage them to see what survives.
AI agents wrote nearly all of it, directed by a student: [how it was built](HOW-IT-WAS-BUILT.md).

```
 MARKET DATA
   feed A ──► recorder A ──► log A ──┐             ┌──► board (shared memory): best prices, and
                                     ├──► engine ──┤    what a whole order costs over 4 exchanges
   feed B ──► recorder B ──► log B ──┘  48 books,  └──► audit file ──► verify: replay and compare
                                        kept twice
 EXCHANGE
   traders ◄──TCP──► venue ──► log V ──► matching core ──► reports to traders
                                 │                    └──► prices by UDP multicast, on lines A and B
                                 └──► repair thread: resends what a follower missed
 PAIR
   copy 0 ◄──────► copy 1      one log on two machines. A record is final once both have it on disk.
       └─ witness ─┘           A third vote. It lets one copy go on alone, and never both of them
```

The recorder's feed here is a fake exchange with a seed, or a recording. This folder has no live connection to a real exchange.

## What it survives

Every row is a test that you can run. Tests named `x.py` are in `tests/` and use the real programs.

| What is done to it | What happens | Test |
|---|---|---|
| **Market data** | | |
| `kill -9` of a recorder, the engine or the checkpoint program, at random moments, over and over, but only one recorder at a time | No message is missing from both logs. Saved answers come out the same in a replay | `break_it.py kill` |
| Messages lost or damaged on one feed, or that feed cut | The other copy is used. The damaged book is thrown away as soon as a message shows the damage, and a new list is requested | `break_it.py lie header` |
| The same messages lost on both feeds | They cannot be restored. The checker counts them | `break_it.py both last` |
| The feed goes silent, or the engine is frozen | Old prices leave the board, or a viewer can see that they are old | `break_it.py hang freeze orphan` |
| 300,000 messages as fast as they can be sent | Every one is recorded and applied. Only the answering is folded together | `break_it.py flood` |
| One log is damaged | Readers stop at the bad record. The engine goes on with the other log | `build/crashes` |
| Power cut (a disk image copied in one instant) | Everything starts again. At most about the last second is gone | `power_cut.py` (macOS) |
| The disk is really full | Pruning frees it. A recorder that had stopped is started again, and both logs grow | `full_disk.py` (macOS) |
| **Exchange** | | |
| `kill -9`, also between logging an order and answering it | Each order is done exactly once, and its trader gets the answer after logging in again | `venue.py kill` |
| Price packets lost on one line, on both, or a line dead | Followers ask for what is missing and end with the exchange's book | `venue.py lose` |
| A trader's program hangs, is replaced, and wakes up | The old one is refused for good, if it had logged in once | `venue.py hung` |
| 500 connections that send orders without logging in, 400 that ask for the whole book and never read it, nonsense | Honest traders go on. An idle or stuck connection is closed | `venue.py spam rude crowd flood` |
| The exchange's machine loses power | It starts again. **Up to about the last second of answered orders is gone.** A trader or follower who knows more is told so | `venue.py power`, `build/feed` |
| **Pair** | | |
| The leading copy is killed, frozen or cut off, or loses its disk, while both are level | The other takes over. No released record is lost or changed | `pair.py kill stale split blank` |
| The only copy with the newest records is gone | The other one refuses to lead and prints why. The service stops until it is back | `pair.py halt` |
| **The decisions of the exchange and the pair** | | |
| Lost, late and repeated messages, kills, power cuts, freezes and slow clocks, from a seed | No promise is broken. A failure would be cut down to its shortest list of faults | `make sim` |

<!-- SAFE-EXCHANGE-HERE: the exchange on top of the pair. Not done yet. When it is, put its rows and its speed here,
     and change every place that says it is not joined: "What it does not do" below, and "Known weak places" and
     decisions 19 and 20 in DESIGN.md. -->

The market data tests use a fake exchange that speaks Kraken's format on all 48 markets. The readers for the other three formats have
unit tests, and gave the same books as Flux's browser code on one real recording (`tests/parity.mjs`). That recording is not in this repo.

The tests are themselves tested: bugs are planted on purpose, one at a time, and a test has to notice.
`make sim-planted` breaks the simulator in 107 ways, and its own test noticed each. `tests/pair_bugs.py` plants 63 bugs in the pair.
`tests/pair_bugs.txt` says what found each in the last full run, when the list had 43. <!-- RECHECK: a full run of all 63 replaces that file -->

## Speed

One Apple M4 laptop with macOS, with every program on it. So there is no network between machines in any of these numbers.
The laptop was also doing other work at the time, and some rows were measured a few hours before the last changes to the code. So take these as rough. They will be measured again.

| What | Result | Conditions |
|---|---|---|
| Replay of 844,707 real messages from one log, 48 books, an answer after each message | 2.7 million messages a second <!-- RECHECK --> | One core. Median of 5 rounds |
| Live: from the time a message was due to be sent until its answer can be read | half in 9.5 µs, 99% in 53 µs <!-- RECHECK --> | 100,000 messages a second from the fake exchange, Unix sockets, programs sleep when idle. Median of 5 runs, made when the engine still had one thread. It has two now |
| The same with `--spin yes` | half in 4.7 µs, 99% in 24 µs <!-- RECHECK --> | Costs one whole core for the feed, for each recorder and for each worker of the engine |
| Matching core alone | 14.8 million accepted commands a second <!-- RECHECK --> | One core, 237,000 orders waiting, no network and no log. One run |
| Exchange: order sent until report received | half in 52 µs, 99% in 110 µs <!-- RECHECK --> | TCP on one machine, logged first. Medians of 14 runs |
| Exchange: price change, our order because of it, report | half in 106 µs, 99% in 197 µs <!-- RECHECK --> | Multicast out, TCP back. Medians of 14 runs |
| Pair: record sent until released | half in 12 ms, 99% in 18 to 29 ms from round to round <!-- RECHECK --> | 1,000 records a second, forced onto disk by both copies, which share one drive. Without forcing: 0.14 ms and 0.17 ms, with 99% in 5.4 ms in the worst round <!-- RECHECK --> |
| Pair: leader killed until a client gets records again | middle 257 ms, worst 313 ms <!-- RECHECK --> | The other copy waits for 200 ms of silence first |
| Engine killed until it is ready again | middle 10.4 ms, 6.8 to 16.5 <!-- RECHECK --> | 15 kills at 20,000 messages a second, a checkpoint every 200 ms |

"Half" and "99%" mean that half, or 99 in 100, were at least that fast. A bare TCP round trip on this machine took 31 µs and one multicast trip 12.5, so the operating system's network code
is about 44 of the exchange's 106. <!-- RECHECK --> The rest was not taken apart.
The slowest one in a thousand is not listed, because one pause by macOS decides it.

To measure again: `python3 tests/speed.py delay` or `recovery`, `build/match speed`, `python3 tests/pair.py measure` or `takeovers`, and
`build/venue_client --role react` against a running `build/venue`, with a second one in `--role move`. The replay is `build/tool bench --dir DIR`, on any recorder's folder.

## Run it

You need clang with C++20 (nothing else was tried), `make`, and Python 3.12 or newer. On Linux, add `CXX=clang++` to each `make`. From this folder:

```
make -j4 all tests && make check      # build, then the tests that need no Python: a few minutes
python3 tests/break_it.py             # kill, cut, damage and freeze the real programs
make demo                             # some of the same with buttons, on a page: http://127.0.0.1:8600
```

Then, if you want more: `python3 tests/venue.py`, `python3 tests/pair.py`, `make sim`. All of this listens on 127.0.0.1 only.
The tests are timed for a machine that is not overloaded.

## What it does not do

- **It does not trade.** There is no strategy, and nothing here has made or lost money.
- **It is not in production.** It has run on one laptop. The tests have run on macOS only. CI is set up for Linux too and has not run yet.
- **The exchange does not use the pair yet.** If its machine is lost, so is about the last second of orders.
- The exchange has one instrument, no passwords and no encryption. Whoever can connect can claim to be any trader.
- The pair keeps its whole log in memory and never trims it. It has never run on two real machines.
- No live exchange has been connected to it. One recording of 14 minutes is all the real data it has seen, and only as one log, not two.
- Power cuts were imitated, not made. A drive that lies about what it saved was not tested.
- It uses ordinary sockets. It does not compete with network cards that skip the operating system.

## Where to look

Read `src/log.hpp` first, then `src/match.hpp`, then `src/pair.hpp`. The rules are at the top of each file.
Why things are the way they are, and what was rejected, is in [DESIGN.md](DESIGN.md).
