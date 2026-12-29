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
| A machine comes back under the same load, and its computer gives it no time for 1 to 3 seconds, six times | It keeps what it has got, and once left alone it catches up | `safe.py slow_back` |
| The leader's disk is full, or one trader floods it with orders | The first: with the other one level with it, it stops and says so, and the other takes over. With room again it comes back. The second: the other traders wait less than a second | `safe.py disk_full wild` |
| All three programs are killed at once | It goes on, and nothing told is lost | `safe.py together` |
| With `--store memory` the disks of both copies take nothing for 1.2 seconds, three times, and then both are killed in the middle of that | Trading goes on and nobody takes over. Nothing told is lost | `safe.py stuck`, `build/shelf` |
| Power is lost everywhere (imitated) | With `--store disk` it goes on, and nothing told is lost. **With `--store memory` it stays down for good**, and says so | `safe.py power` (macOS), `safe.py no_power` |
| One machine is away for longer than the other one remembers, six times, with its disk or without | It gets a snapshot and the rest while the traders go on. The files of a machine stop growing, and its memory stays under a limit that is worked out from the orders that wait | `safe.py forget` |
| One machine takes 16 snapshots over in one program, each larger than the last | Its memory stays what the books need. Three planted bugs are found | `build/takeovers` |
| Ten million orders come and go at full speed, and at most 40,000 wait | The memory of a machine grows by less than 8 bytes for each order. Two planted leaks are found | `safe.py steady` |
| The same, but it is killed 24 times while it takes the snapshot and starts with it, and then the other one is killed at once | Nothing told is lost, and nothing half done stays on the disk. The machine that is alone takes every order, also with little memory | `safe.py half_way`, `build/forget` |
| The memory for the log is full before a file of the log is | Snapshots come in the middle of files. Orders can be refused until one is stored, and never for good | `safe.py narrow`, `build/snapshot_files` |
| The witness is gone, and then the leader too | Trading goes on without the witness. With the second one gone it stops until one is back | `safe.py witness` |
| A made-up day is played into the exchange over one connection for all traders, while it is killed and frozen | The log is the day, order by order, so every trade is the one of a day without faults. With 40 connections that holds for each trader, and no order goes ahead of one that was answered before it was sent. The player's notes and printed delays agree with the times in the log, also when the player itself stands still | `player.py`, and `sim_player.cpp` in the pretend world |
| A made-up day is played with kills and freezes, and `build/judge` works out from the log, the notes and the tape whether every promise was kept. It shares no rule with the exchange | It says KEPT, and something else as soon as a note is changed. Thousands of notes are forged. One of the days is cut from a made-up Nasdaq file, with 200 stocks | `day_judge.py`, `build/day_judge` |
| The runner of such a day is fooled: a kill that hits nobody, a player that sleeps, an exchange that answers too early | Its verdict is not KEPT, and the page is not green. An exchange that answers before the other copy has the order stops by itself after a double fault, and without that check the judge says BROKEN | `day_stage.py` |
| The same day is played in Nasdaq's formats, while machines, or only their gateways, are killed and frozen and prices are lost. `build/nasdaq_judge` works out every message of OUCH and ITCH once more, by the offsets in the documents. It judges twice: with both logs, and from outside, where it has only what the accounts and the public got | Both say KEPT, and the trades and books are those of the day in our own format. Then every byte of one message of each type is changed, and messages are taken away, doubled and swapped. And every field of every type gets other numbers, for all who hear it. Both ways notice each. Only from outside three things stay unknown, and the test names and counts them: when a question was answered, which channel an answer was about if the next number is the same in both, and when the first event of the prices was. `J`, a rejected order, does not occur in these days, so its fields were not tried | `nasdaq_day.py`. More days, each with other stocks and faults: `day/many_days.py` |
| Nothing is changed by accident here: whole groups of messages are changed so that they fit together, like clocks that are all an hour ahead | With the logs the judge believes none of them. From outside it says itself what it can not know: whether a clock is right, or which stock a question was about | `nasdaq_judge_breaks.py` |
| The gateway is away for longer than the log is kept, starts without a state or with damaged messages, or both gateways and a machine are gone, with its disk or without | It gets the day from the other one, as long as anybody has it. If nobody has, it says so and lets nobody in, and the exchange goes on | `nasdaq_away.py`, `nasdaq_joined.py` |
| Both machines lose their power, and pages of the log are missing. A gateway is frozen, dies at each step of saving, or copies the day slowly while the log forgets. The disk is full | The day goes on, and each message is the same as before. With orders sent as fast as possible the gateway keeps up | `nasdaq_breaks.py`, and with a disk of its own `make real-disk` |
| Only one copy has the newest records, and it is gone | The other refuses to lead, rather than forget them | `pair.py halt`, on the shared log alone |
| Clients written from Nasdaq's documents alone trade while machines are killed, connections break at any byte, and price packets are lost on both lines | Each gets every answer once. The books that a listener builds are the exchange's own | `nasdaq_trade.py restart kills` |
| The exchange deletes its old log, and the program that speaks Nasdaq's formats is killed at each step of saving, is away for too long, or loses its disk | Every message of the day can still be asked for, on both machines, and is the same bit for bit | `nasdaq_forgets.py` |
| Every order of messages, timers, crashes and one blank disk, for small cases | A released order is never replaced. It covers small cases and is not a proof | `make every-order` |
| **A Nasdaq day, made up** | | |
| Executions that skip the first order in line are hidden in 8 days, 228 of them | `day check` finds those and no others, and every message is counted once | `day.py` |
| 20 more days like no market: any order may trade at any moment, bids meet asks, stocks halt, many things have one time | Each of 82,000 messages is in the box where a slow, simple book in Python puts it, and each difference has the same reason | `day.py` |
| The core takes the newest order first | `day check` says itself that the fault is ours, and does not call it Nasdaq's. `day cut` writes no tape | `day.py` |
| A message has the number of one stock and the name of another, or a stock that nobody listed | The file is refused, and no order gets into another book | `build/day_rules` |
| 37 bugs are put into the matching core, the translator and the program, one at a time | Each one is noticed | `day.py bugs`, by hand |
| Minutes are cut out as a tape, whole or in parts, and played by the rules in Python | The same trades, and the same book at the end | `day.py` |
| A day is cut into several tapes, one after another, for a disk that is too small for all of it | Each begins with exactly the book that the one before it left, also in halted stocks. Together they have every order and every trade of the whole day | `day.py` |
| **The exchange's decisions, in the simulator** | | |
| Sixteen kinds of fault, from a seed ([below](#every-kind-of-fault)) | No promise is broken that can be kept. A failure is cut down to a short list of faults | `make sim` |

## Run the tests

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
python3 tests/day_stage.py            # a made-up trading day with faults: can its verdict be fooled? 8 minutes
python3 tests/nasdaq_day.py           # the same in Nasdaq's formats, judged with the logs and then without them. 8 minutes
make day                              # play such a day and kill the exchange, on a page: http://127.0.0.1:8610
python3 day/run.py day/scenarios/two-kills.txt   # the same from a file, without a page
python3 day/run.py day/scenarios/many-stocks.txt # 300 made-up stocks from 9:30 to 16:00 in 90 seconds, in OUCH and ITCH, with kills
make demo                             # break it yourself, on a page: http://127.0.0.1:8600
make live                             # the engine and the exchange at work, on a page
```

These commands listen on 127.0.0.1 only. The tests are timed, so a very busy machine can fail them. Do not run them as root: a few checks need file permissions to count.
CI runs all of them down to `nasdaq_day.py` on Linux (Intel and ARM) and macOS, but `make fuzz`, `make every-order` and `make real-disk` only on Linux, and `day_stage.py` in a short form. Some of the imitated power cuts are skipped on Linux.
It does not run the pages, the scripts that plant bugs, or those that measure speed ([how](#speed)).

## Every kind of fault

"Simulator" is the pretend world of `make sim`. There the exchange and the two copies meet all of these faults mixed, each from a seed. The other names are tests on the real programs. Wherever orders are sent, about one in five is in any of the 16,383 stocks, and the others are in a few, so that they meet.
"All" means that no promise may break: each order is done once, no report that was told becomes untrue, both copies agree, and old prices are not called good.

| Fault | Where it is made | What must hold |
|---|---|---|
| A message is lost, late, repeated or out of order. A line is cut, one way or both | Simulator, `venue.py lose`, `pair.py cut split`, `safe.py cut` | All |
| A machine is back so soon that the others still hold their connections to its last life, and then the leader dies | `pair.py answers`, `safe.py kill` | All. The witness dials again at once, so its vote is not lost and the takeover takes no second round |
| A message is altered: bits flipped, or its end cut off | Simulator, `pair.py altered` | All. Between the machines and in prices, a checksum finds it, and it counts as lost. Orders have none: they stay inside one computer, and we trust its memory |
| A program is killed, a machine freezes or is slow | Simulator, `safe.py kill freeze`, `venue.py kill` | All |
| A machine loses power | Simulator, `safe.py power`, `venue.py power` | Two copies: all, if they wait for the disk. One exchange: the newest orders can be gone, and whoever knows more is told |
| A disk is replaced by an empty one | Simulator, `pair.py blank` | All, or the exchange stops and says why |
| A disk said "saved", and after a power cut it was not | Simulator, `safe.py lied rewritten`, `pair.py lied` | One such disk of the three: all, until the machine that forgot decides an election. After that, and with one exchange: orders can be gone, but nobody goes on with something wrong |
| A saved piece goes bad later | Simulator, `pair.py torn`, `build/crashes` | It is found at the next start. Two copies: that machine refuses to start, the other goes on. If it was the last piece saved, it looks like the row above. One exchange: the log is cut there, which it says |
| A disk is full | Simulator, `safe.py disk_full`, `full_disk.py` | All. The program stops and says why, the other copy takes over, and it comes back once there is room |
| A clock runs fast or slow | Simulator | All |
| A clock jumps, forwards or back | Simulator | All but the age of prices. And after a jump back the exchange can stand still for as long as the clock went back. Both rest on a clock which the system promises never to set |
| One trader's program runs wild and floods the exchange | Simulator, `safe.py wild` | All, and the others wait less than a second. There is no limit for each trader, so a flood does fill the log. `venue.py spam` and `flood` are hundreds of clients that send or ask without a pause: orders are answered, but no time is promised |
| Everybody comes back at once after a takeover | `safe.py crowd`, 200 traders | All are let in within 3 seconds |

The checks on 500 busy connections allow an honest order a median of 20 ms, not microseconds.
The market data tests use a fake exchange that speaks Kraken's format on all 48 markets. The readers for the other three formats have unit tests.
CI runs these tests on Linux (Intel and ARM) and macOS, except those marked "by hand". On Linux it skips the ones that need macOS to imitate a power cut.

## Speed

One Apple M4 laptop, December 24, 2026, load 3 to 7 on 10 cores. **Both copies and the witness were on this laptop with one disk**, so the time on a cable is missing.
"Half" and "99%" mean that half, or 99 in 100, were at least that fast. The raw output was not kept, so these numbers can be measured again, but not checked. They were measured on commit `371f7aa` in the afternoon, or shortly before it. The code has changed since, and the matching core was replaced by one for many stocks, which these numbers do not show. In the evening that commit and `1711783` ran in turns, five times each, on battery: matching, replay, one exchange's order to report and its full speed showed no slowdown. The rows with two copies, the takeover and the live delays were not compared again.
On December 26 `609cdd7`, the last commit with one stock, and `c90a28d` ran in turns, five times each, on battery and with other programs at work. Matching in one stock, one exchange's order to report (half in 59 µs before, 60 µs after) and its full speed are level.
One command that trades with 1,000 orders takes longer: half are done in 28 µs, before it was 20. With 8,000 stocks the core does 8.1 million commands a second (`build/book_speed b`).

| What | Result | Conditions |
|---|---|---|
| Matching core alone | 18 million accepted commands a second | One thread, no network, no log. 237,000 orders waiting over a wide range, but new orders are priced within 200 ticks, so most of that book is rarely touched. 66% limit orders, 5% cancels, 0.7 trades for each. Refused commands were taken out first. Median of 3 runs |
| Order sent until its report, one exchange | half in 50 µs, 99% in 84 µs | Logged first, on the disk within about a second. This row and the next two: over TCP, one order at a time for a quantity of 1, that trades or is canceled at once. Each is sent right after a price change and after the last was answered, beside another trader's 1,000 commands a second. Medians of 7 rounds of 1,000 orders |
| Two copies, `--store memory` | half in 111 µs, 99% in 176 µs | Both have the order in memory before the answer |
| Two copies, `--store disk` | half in 16 ms, 99% in 24 ms | Both have it on the disk before the answer. Rounds of 200 orders, so the 99% rests on about two orders in each |
| Leader killed until the first of three traders hears from the other copy | half in 248 ms, at worst 283 | `--store disk`, 40 kills. Most of it is waiting: one copy asks for votes after 200 ms of silence, the other after 250 |
| Full speed, all traders together | 885,000 commands a second with one exchange, 704,000 with two copies in memory, 57,000 with two on disk | Two traders with 512 commands on their way each. Many commands in this mix are refused, which is quick. On disk the number depends on how many wait: 122,000 with 16,384 |
| Open of 8,000 made-up stocks at 10 times its speed, two copies in memory | half in about 0.1 ms, 99% in 0.57 to 0.86 s, and the longest wait is the same | December 27, five runs, load 4 to 12, all accepted. About 5 million orders a second are asked for in the first tenth of a second after the open, far more than two copies can take, so a queue forms. It is gone after 1.2 to 1.8 s, and about one order in five comes before that |
| The same, as fast as it goes | 911,000 to 938,000 orders a second | December 27, five runs, load 3 to 5, files on a memory disk. The leader's one main thread is the limit: it matches, asks the system for messages and sends the prices |
| One busy made-up stock for an hour in Nasdaq's published formats, at 30 times its speed, with 30 kills, freezes and losses of prices | Kept, judged with the logs and once more only from the bytes that the clients got. Nothing lost of 611,417 orders. The longest stop was 0.95 s, half of the answers took 0.14 ms | December 27, one run, load 5 to 11. That stop is a killed gateway that came back after 0.9 s: the exchange beside it still leads, so the other machine does not take over. After a killed leader, with the other copy frozen for the first 0.3 s, answers came again after 0.48 to 0.56 s |
| First minute of 8,000 made-up stocks in Nasdaq's published formats, at 5 times its speed | Kept both times, nothing lost of 2.8 million orders. The longest wait of an order 4.3 and 9.8 s, and one of the two runs fell behind (4.4 times). Our own format: 1.9 s | December 27, load 8 to 9, with other programs at work |
| The same at 10 times its speed | 2.8, 5.6 and 9.8 times were reached. The first two did not keep the limit of 1 s without an answer (3.1 and 1.3 s), the third did. Nothing was lost in any. Our own format, in turns with these: 5.0, 8.9 and 10 | December 27, load 7 to 11. The laptop's disk was slow for both at first. In the last pair, load 7, half of the answers took 0.74 ms against 0.16, and the longest wait was 3.6 s against 0.9 |
| Market data replay | 2.6 million messages a second | One core, one log, so one copy of the 48 books. 844,707 real messages from a 14 minute recording, an answer after each. Median of 3 runs |
| Live, 2,000 messages a second | half in 39 µs, 99% in 76 µs. With `--spin yes` 5.6 and 38 | From when a message was due to be sent until its answer can be read. Fake exchange, one run each, audit file and checkpoints off. Without spinning, the script measures both TCP and Unix sockets, and which one 39 and 76 came from is not written down. An idle worker sleeps 50 µs between looks. Spinning takes a whole core for each thread |
| Live, 100,000 messages a second | half in 11 µs, 99% in 23 µs. With `--spin yes` 4.0 and 9.7 | The same, over Unix sockets. So busy that the engine hardly ever sleeps. The recording had about 1,000 a second, so the row above is closer to a real feed |
| Engine killed until the next one is ready | 4.8 ms, from 4.2 to 5.9 | At 20,000 messages a second, back from a checkpoint that is saved every 200 ms (the default is a second), with the logs still in memory, audit file off. Median of 15 |

The slowest one in a thousand live answers took up to 0.28 ms, and up to 4.8 ms with spinning (at 50,000 to 200,000 a second). The likely cause is macOS pausing a program. That was not proven.

The recording is not in this repository.

**The open at 10 times its speed is not accepted every time.** Now and then this laptop's disk takes no writes for about a second, from any program. If nobody is answered for more than a second, the run ends in STOPPED.
And if the program that sends the orders is itself late with more than 1% of them, it ends in NOT KNOWN. Three later runs on a busier laptop: at load 15 to 19 accepted, with a longest wait of 1.1 s. At 8 to 9 and at 10 to 11 NOT KNOWN,
and in the last one the longest wait was 5.9 s. No confirmed order was lost in any of them.

To measure again:

```
build/match speed                             # the matching core
python3 tests/safe.py speed --rounds 7        # one exchange against two copies
python3 tests/safe.py kill --kills 40         # the takeover. Its checker ran out of memory on a Linux machine with 15 GB
python3 day/busy_open.py build/busy.tape      # the open of 8,000 stocks, 224 MB. The next line asks for 8 GB of disk: it uses about 5, and 2 stay free
python3 day/run.py day/scenarios/busy-open.txt
python3 day/busy_open.py build/busy-day.tape --to 23420 --scale 0.03   # a whole day, thinner. Then, with kills:
python3 day/run.py day/scenarios/busy-day.txt
python3 day/busy_open.py build/minute.tape --to 70      # the first minute of 8,000 stocks, in Nasdaq's formats
python3 day/run.py day/scenarios/nasdaq-open.txt
python3 day/busy_open.py build/hour.tape --stocks 1 --standing 800 --scale 0.0125 --to 3610    # and one stock for an hour, with faults
python3 day/run.py day/scenarios/nasdaq-hour.txt
python3 tests/nasdaq_cost.py                  # Nasdaq's formats against our own, as a ratio. 7 minutes
python3 tests/speed.py delay                  # market data, live
python3 tests/speed.py recovery               # the engine's restart, needs 4 GB of disk
build/tool bench --dir DIR                    # the replay, on any recorder's folder: see "answer_every_message":true
```
