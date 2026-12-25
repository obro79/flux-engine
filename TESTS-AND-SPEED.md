# The main tests, and every speed with its conditions

The second page of the [README](README.md), for a reader who wants to check something.

## What each test does

Tests named `x.py` are in `tests/` and use the real programs. Name the tests to run: `python3 tests/venue.py kill lose`. The first two marked "by hand" take no names.
Each script has more tests than are listed here.
"Two copies" are programs on one computer, always.

| What is done | What happens | Test |
|---|---|---|
| **The exchange** | | |
| `kill -9`, also between logging an order and answering it | Each order is done exactly once, and its trader gets the answer after logging in again | `venue.py kill` |
| Price packets are lost on one line, on both, or a line is dead | Followers ask for what is missing and end with the exchange's book | `venue.py lose` |
| A trader's program hangs, is replaced, and wakes up | The old one is refused for good, if it had logged in once | `venue.py hung` |
| Hundreds of connections never log in, never read, or send nonsense | Honest traders go on. An idle or stuck connection is closed | `venue.py spam rude crowd flood` |
| Its machine loses power (imitated) | It starts again. Up to about the last second of answered orders is gone, and a trader or follower who knows more is told so | `venue.py power`, `build/feed` |
| **Market data** | | |
| `kill -9` of the engine, the checkpoint program or one recorder, over and over | No message is missing from both logs. Saved answers come out the same in a replay | `break_it.py kill` |
| Messages are lost or damaged on one feed, or that feed is cut | The other copy is used. The damaged book is thrown away as soon as a message shows the damage | `break_it.py lie header` |
| The same messages are lost on both feeds | They cannot be restored. The checker counts them | `break_it.py both last` |
| The feed goes silent, or the engine is frozen | Old prices leave the board, or a viewer can see that they are old | `break_it.py hang freeze orphan` |
| 300,000 messages arrive as fast as they can be sent | Every one is recorded and applied. Only the answering is folded together | `break_it.py flood` |
| One log is damaged | Readers stop at the bad record. The engine goes on with the other log | `build/crashes` |
| Power cut (a disk image copied in one instant) | Everything starts again, with about the last second gone | `power_cut.py`, macOS, by hand |
| The disk is really full | Pruning frees it. A recorder that had stopped is started again, and both logs grow | `full_disk.py`, macOS, by hand |
| **The exchange as two copies** | | |
| The leader is killed, frozen, cut off or loses its disk, under up to 40,000 commands a second, while the other is level with it | The other takes over. Every report that a trader was told stays true, and each order is done once | `safe.py kill freeze cut` |
| All three programs are killed at once | It goes on, and nothing told is lost | `safe.py together` |
| Power is lost everywhere (imitated) | With `--store disk` it goes on, and nothing told is lost. **With `--store memory` it stays down for good**, and says so | `safe.py power` (macOS), `safe.py no_power` |
| The witness is gone, and then the leader too | Trading goes on without the witness. With the second one gone it stops until one is back | `safe.py witness` |
| Only one copy has the newest records, and it is gone | The other refuses to lead, rather than forget them | `pair.py halt`, on the shared log alone |
| **A Nasdaq day, made up** | | |
| Executions that skip the first order in line are hidden in 8 days, 228 of them | `day check` finds those and no others, and every message is counted once | `day.py` |
| 20 more days like no market: any order may trade at any moment, bids meet asks, stocks halt, many things have one time | Each of 82,000 messages is in the box where a slow, simple book in Python puts it, and each difference has the same reason | `day.py` |
| The core takes the newest order first | `day check` says itself that the fault is ours, and does not call it Nasdaq's. `day cut` writes no tape | `day.py` |
| A message has the number of one stock and the name of another, or a stock that nobody listed | The file is refused, and no order gets into another book | `build/day_rules` |
| 35 bugs are put into the matching core, the translator and the program, one at a time | Each one is noticed | `day.py bugs`, by hand |
| Minutes are cut out as a tape, whole or in parts, and played by the rules in Python | The same trades, and the same book at the end | `day.py` |
| **The exchange's decisions, in the simulator** | | |
| Lost, late and repeated messages, kills, power cuts, freezes and slow clocks, from a seed | No promise is broken. A failure is cut down to a short list of faults | `make sim` |

The checks on 500 busy connections allow an honest order a median of 20 ms, not microseconds.
The market data tests use a fake exchange that speaks Kraken's format on all 48 markets. The readers for the other three formats have unit tests.
CI runs these tests on Linux (Intel and ARM) and macOS, except those marked "by hand". On Linux it skips the ones that need macOS to imitate a power cut.

## Speed

One Apple M4 laptop, December 24, 2026, load 3 to 7 on 10 cores. **Both copies and the witness were on this laptop with one disk**, so the time on a cable is missing.
"Half" and "99%" mean that half, or 99 in 100, were at least that fast. The raw output was not kept, so these numbers can be measured again, but not checked. They were measured on commit `371f7aa` in the afternoon, or shortly before it. The code has changed since. In the evening that commit and `1711783` ran in turns, five times each, on battery: matching, replay, one exchange's order to report and its full speed showed no slowdown. The rows with two copies, the takeover and the live delays were not compared again.

| What | Result | Conditions |
|---|---|---|
| Matching core alone | 18 million accepted commands a second | One thread, no network, no log. 237,000 orders waiting over a wide range, but new orders are priced within 200 ticks, so most of that book is rarely touched. 66% limit orders, 5% cancels, 0.7 trades for each. Refused commands were taken out first. Median of 3 runs |
| Order sent until its report, one exchange | half in 50 µs, 99% in 84 µs | Logged first, on the disk within about a second. This row and the next two: over TCP, one order at a time for a quantity of 1, that trades or is canceled at once. Each is sent right after a price change and after the last was answered, beside another trader's 1,000 commands a second. Medians of 7 rounds of 1,000 orders |
| Two copies, `--store memory` | half in 111 µs, 99% in 176 µs | Both have the order in memory before the answer |
| Two copies, `--store disk` | half in 16 ms, 99% in 24 ms | Both have it on the disk before the answer. Rounds of 200 orders, so the 99% rests on about two orders in each |
| Leader killed until the first of three traders hears from the other copy | half in 248 ms, at worst 283 | `--store disk`, 40 kills. Most of it is waiting: one copy asks for votes after 200 ms of silence, the other after 250 |
| Full speed, all traders together | 885,000 commands a second with one exchange, 704,000 with two copies in memory, 57,000 with two on disk | Two traders with 512 commands on their way each. Many commands in this mix are refused, which is quick. On disk the number depends on how many wait: 122,000 with 16,384 |
| Market data replay | 2.6 million messages a second | One core, one log, so one copy of the 48 books. 844,707 real messages from a 14 minute recording, an answer after each. Median of 3 runs |
| Live, 2,000 messages a second | half in 39 µs, 99% in 76 µs. With `--spin yes` 5.6 and 38 | From when a message was due to be sent until its answer can be read. Fake exchange, one run each, audit file and checkpoints off. Without spinning, the script measures both TCP and Unix sockets, and which one 39 and 76 came from is not written down. An idle worker sleeps 50 µs between looks. Spinning takes a whole core for each thread |
| Live, 100,000 messages a second | half in 11 µs, 99% in 23 µs. With `--spin yes` 4.0 and 9.7 | The same, over Unix sockets. So busy that the engine hardly ever sleeps. The recording had about 1,000 a second, so the row above is closer to a real feed |
| Engine killed until the next one is ready | 4.8 ms, from 4.2 to 5.9 | At 20,000 messages a second, back from a checkpoint that is saved every 200 ms (the default is a second), with the logs still in memory, audit file off. Median of 15 |

The slowest one in a thousand live answers took up to 0.28 ms, and up to 4.8 ms with spinning (at 50,000 to 200,000 a second). The likely cause is macOS pausing a program. That was not proven.

The recording is not in this repository.

To measure again:

```
build/match speed                             # the matching core
python3 tests/safe.py speed --rounds 7        # one exchange against two copies
python3 tests/safe.py kill --kills 40         # the takeover. Its checker ran out of memory on a Linux machine with 15 GB
python3 tests/speed.py delay                  # market data, live
python3 tests/speed.py recovery               # the engine's restart, needs 4 GB of disk
build/tool bench --dir DIR                    # the replay, on any recorder's folder: see "answer_every_message":true
```
