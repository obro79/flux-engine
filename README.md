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
 THE SAME EXCHANGE ON TWO MACHINES
   machine 0 ◄──────► machine 1    one log on both. An order is final once both have stored it.
        └── witness ──┘            Only then do both match it, and the leading one answers.
                                   The witness is a third vote. It lets one go on alone, and never both
```

Prices and costs are **before exchange fees**, and fees can decide which exchange is cheapest.
The recorder's feed here is a fake exchange with a seed, or a recording. This folder has no live connection to a real exchange.

## What it survives

Every row is a test that you can run. Tests named `x.py` are in `tests/` and use the real programs. The "two machines" are programs on one computer.

| What is done to it | What happens | Test |
|---|---|---|
| **Market data** | | |
| `kill -9` of the engine, the checkpoint program or one recorder, at random moments, over and over | No message is missing from both logs. Saved answers come out the same in a replay | `break_it.py kill` |
| Messages lost or damaged on one feed, or that feed cut | The other copy is used. The damaged book is thrown away as soon as a message shows the damage | `break_it.py lie header` |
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
| Hundreds of connections that never log in, never read, or send nonsense | Honest traders go on. An idle or stuck connection is closed | `venue.py spam rude crowd flood` |
| Its one machine loses power | It starts again. **Up to about the last second of answered orders is gone.** A trader or follower who knows more is told so | `venue.py power`, `build/feed` |
| **Exchange on two machines** (`src/safe.hpp`) | | |
| The leading machine is killed, frozen, cut off or loses its disk, at full speed, while both are level | The other takes over. Every report that a trader was told stays true, and each order is done once | `safe.py kill freeze cut` |
| All three programs are killed at once, or power is lost everywhere | It goes on, and nothing told is lost. **With `--store memory` a power cut everywhere stops it for good**, and it says so | `safe.py together power no_power` |
| The witness is gone, and then the leader too | Trading goes on without the witness. With the second one gone it stops until one is back | `safe.py witness` |
| Only one machine has the newest records, and it is gone | The other refuses to lead and prints why, rather than forget them | `pair.py halt` |
| **The decisions of the exchange, on one machine and on two** | | |
| Lost, late and repeated messages, kills, power cuts, freezes and slow clocks, from a seed | No promise is broken. A failure would be cut down to its shortest list of faults | `make sim` |

The market data tests use a fake exchange that speaks Kraken's format on all 48 markets. The readers for the other three formats have
unit tests, and gave the same books as Flux's browser code on one real recording, which is not in this repo (`tests/parity.mjs`).
The engine refused 2 of its 844,707 messages, rightly: the exchange itself had sent a best bid above its best ask.

The tests are themselves tested: 212 bugs were planted on purpose, one at a time, and all but one were noticed. [DESIGN.md](DESIGN.md) (32) says which one and why.

CI runs the tests on Linux (Intel and ARM) and macOS. Linux skips most of the imitated power cuts, and the two tests marked macOS are run by hand.

## Speed

One Apple M4 laptop, December 24, 2026, 12:33 to 12:46pm Pacific, load 3 to 7 on 10 cores. **Both machines and the witness were this one laptop with one disk**, so the time on a cable is missing.
"Half" and "99%" mean that half, or 99 in 100, were at least that fast.

| What | Result | Conditions |
|---|---|---|
| Replay of 844,707 real messages, 48 books, an answer after each | 2.6 million messages a second | One core. Median of 3 runs |
| Live, 2,000 messages a second: from when one was due to be sent until its answer can be read | half in 39 µs, 99% in 76 µs. With `--spin yes` 5.6 and 38 | Fake exchange, one run each, audit file and checkpoint program off. Spinning takes a whole core for each thread |
| The same at 100,000 a second | half in 11 µs, 99% in 23 µs. With `--spin yes` 4.0 and 9.7 | So busy that the engine hardly ever sleeps. The real feed sent about 1,000 a second, so the row above is closer to it |
| Engine started again until it is ready | 4.8 ms, from 4.2 to 5.9 | Killed at 20,000 messages a second, back from a checkpoint. Median of 15 |
| Matching core alone | 18 million accepted commands a second | One core, 237,000 orders waiting, no network, no log. 66% limit orders, 5% cancels, 0.7 trades for each. Real markets have far more cancels. Median of 3 runs |
| Order sent until report, exchange on one machine | half in 50 µs, 99% in 84 µs | Logged first, saved to disk within about a second. This row and the next two: over TCP, medians of 7 rounds |
| on two, `--store memory` | half in 111 µs, 99% in 176 µs | Both machines have the order in memory before the answer |
| on two, `--store disk` | half in 16 ms, 99% in 24 ms | Both have it on the disk before the answer |
| Leading machine killed until a trader hears from the new one | 248 ms, at worst 283 | `--store disk`, 40 kills. 200 ms of it is the silence that it waits for |

At full speed, two traders together got 885,000 commands a second through one machine, 704,000 through two in memory and 57,000 through two on disk. About four in ten were refused, which is quick.

The slowest one in a thousand live answers took 0.06 to 0.28 ms, and 0.7 to 4.8 ms with spinning (at 50,000 to 200,000 a second). The worst took 10 ms. The likely cause is macOS pausing a program. That was not proven.

To measure again: `python3 tests/speed.py delay` or `recovery`, `build/match speed`, `python3 tests/safe.py speed` or `kill`, and `build/tool bench --dir DIR` on any recorder's folder.

## Run it

You need clang with C++20 (nothing else was tried), `make`, and Python 3.12 or newer. On Linux, add `CXX=clang++` to each `make`. From this folder:

```
make -j4 all tests && make check      # build, then the tests that need no Python: a few minutes
python3 tests/break_it.py             # kill, cut, damage and freeze the real programs
make demo                             # some of the same with buttons, on a page: http://127.0.0.1:8600
```

Then, if you want more: `venue.py`, `pair.py` and `safe.py` in the same folder, and `make sim`. All of this listens on 127.0.0.1 only.
The tests are timed for a machine that is not overloaded.

## What it does not do

- **It does not trade.** There is no strategy, and nothing here has made or lost money.
- **It is not in production**, and the two machines have never been two real ones.
- While one of the two machines is down, the other goes on alone and says so. If that one is then destroyed too, what it told meanwhile is gone.
- The exchange has one instrument, no passwords and no encryption. Whoever can connect can claim to be any trader.
- The exchange keeps every report to every trader in memory, and a restart reads the whole log. On two machines the whole log is in memory too, and never trimmed. With 4.5 million records in it, on a very busy laptop, a machine that came back was not level after 20 seconds.
- One recording of 14 minutes is all the real data it has seen, and only as one log, not two.
- Power cuts were imitated, not made. A drive that lies about what it saved was not tested.
- It uses ordinary sockets, not network cards that skip the operating system.

## Where to look

Read `src/log.hpp` first, then `src/match.hpp`, `src/venue.hpp`, `src/pair.hpp` and `src/safe.hpp`. The rules are at the top of each file.
Why things are the way they are, and what was rejected, is in [DESIGN.md](DESIGN.md).
