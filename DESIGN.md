# Design decisions

Each entry says what the problem was, what was chosen, what was rejected and why, and what the choice costs.
What is marked (tried) was built first and dropped. Everything else was rejected by argument, without building or timing it.
File names are in `src/`. How to run the tests is in [README.md](README.md).

Contents: [the log](#the-log) · [coming back](#coming-back-after-a-crash) · [books and answers](#books-and-answers) · [threads](#threads-and-delay) · [the exchange](#the-exchange) · [the pair](#the-pair) · [the exchange on two machines](#the-exchange-on-two-machines) · [testing](#testing)

## The log

### 1. Everything is rebuilt from a numbered log
**Problem.** A program can die at any moment, and its memory goes with it.
**Choice.** Write each input down first, in one numbered file. State is a pure function of that file, so it can be built again. Replays also check answers that were given earlier.
**Rejected.** A database: a server costs a round trip for each message. One inside the program, like SQLite, does not, but it is made for changing and finding rows, and here records are only added and read in order. Saving only the state: then nobody can check how it came about.
**Cost.** Code that decides may not read a clock, a random number or an address. The time goes into the log with the input, and is read from there. A long log makes a long restart, so there are checkpoints (6). The exchange has none yet.

### 2. A mapped file, and the first eight bytes last (`log.hpp`)
**Problem.** Readers in other programs must never see half a record, and the writer must not wait for them.
**Choice.** The file is mapped into memory. A record is copied in, and its first eight bytes (length and checksum) are stored last, in one atomic step. Zero there means "not finished". The operating system owns the pages, so they survive `kill -9`.
**Rejected.** `write()` for each record: a system call per message, and a reader can see part of one. A queue in shared memory: a full one makes the writer wait or drop something, and a reboot empties it.
**Cost.** A mapped file on a full disk kills the program that writes to it, so space must be set aside first (3).

### 3. A file is whole and on the disk before it has a name (`disk.hpp`)
**Problem.** After a power cut, new files showed records of deleted files, with good checksums. The disk had given their space to the new files. In the power cut test 8 of 8 copies failed to start.
**Choice.** Fill a new file with zeros, force it to the disk, then rename it to its log name. So a lost page reads as zeros, and a file that is missing or empty always means damage. Three files are made ahead by another thread.
**Rejected.** Only reserving the space (tried): that is what failed. A mark at the start of each page: it would work, but every reader would have to know it.
**Cost.** Every file is written twice. When the recorder is fed as fast as it can go, it stores about a third less than before this change.

### 4. Two checksums for each record
**Problem.** A worker skips the payload of assets that are not its own, but it uses the time and number of every record. One flipped bit in such a time made the engine publish a price from a dead log.
**Choice.** The header has its own CRC, and every reader checks it. The payload's CRC is checked by whoever uses the payload.
**Rejected.** Checking every payload in every worker: safe, and it takes away the gain of several workers.
**Cost.** Four bytes and one short CRC per record. A CRC finds accidents, not somebody who edits the file.

### 5. The disk is asked once a second, not for each record
**Problem.** Forcing data to the disk takes about 5 ms on this laptop.
**Choice.** Another thread does it once a second (`--sync-ms`), and at once for a finished file. The page in use is left for the next time, because a page that is being saved cannot be written to.
**Rejected.** A sync for each record: at 5 ms each that is 200 records a second. A sync for each group before anybody hears of it: safe on one machine, and every answer waits those 5 ms. The exchange on two machines pays that if you choose `--store disk`. None at all: then nobody can say how much a power cut takes.
**Cost.** A power cut loses about the last second. A killed program loses nothing. Losing nothing takes waiting for the disk before each answer. Losing nothing with the machine itself gone takes a second one (25, 28).

## Coming back after a crash

### 6. Another program saves the checkpoints (`tool.cpp`, `restart.hpp`)
**Problem.** Reading a long log takes seconds. Saving the state from inside the engine would stop the live path.
**Choice.** `flux-tool checkpoint` is one more reader of the logs. It builds the same state and saves it once a second, under a second name and then with a rename. A checkpoint remembers the header CRC of the last record it used. If the log now has another record there, the checkpoint is not used.
**Rejected.** `fork()` and save from the child: the first writes afterwards are slow, and that is the live path. Trusting the record number alone: after a power cut, numbers are given out again.
**Cost.** The same work is done twice, on another core.

### 7. Stop at damage, never step over it
**Problem.** A bad record in the middle of a log. Going on means a book that lacks a change and looks fine.
**Choice.** A reader stops there and says so. The engine drops that log, as if it had never been read, and goes on with the other. A recorder that finds damage in its last two files cuts the log there and keeps the damaged file. `flux-tool mend` puts a log with older damage back in use.
**Rejected.** Skipping the bad record. Repairing the log by itself while it is being read.
**Cost.** If both logs are damaged, the engine stops.

### 8. A rebuild must end at one record, or start over
**Problem.** Several threads read the same log, each for its own assets, while a recorder may be repairing it. One thread read the old file and one the repaired one, and their books were put together.
**Choice.** All read to the end, then all go on to the furthest record that any of them reached. Then number, place and header CRC must be equal. If not, start over.
**Rejected.** A barrier between threads (tried): it did not see the repair. A lock on the log during a rebuild: then an engine could hold up a recorder.
**Cost.** In a rare case the rebuild is done twice.

### 9. Pruning asks what is still needed
**Problem.** The first `prune` looked only at the checkpoint, and deleted files that a slow engine still had to read.
**Choice.** Each worker shows on the board which file it reads, and zero while it starts. Prune keeps those files. It also keeps a 16 MB reserve file, because freeing a full disk first needs a little room.
**Rejected.** Pruning by age: it guesses.
**Cost.** Old answers cannot be checked once their records are gone. The checker counts them as too old.

## Books and answers

### 10. Two recorders, two copies of every book
**Problem.** A feed can lose, damage or stop sending messages. One copy cannot tell a quiet market from a broken link.
**Choice.** Two recorders with links of their own. The engine keeps both sets of books and picks for each market: first the copy that is alive and whole, then the one that is further by the exchange's own clock.
**Rejected.** Merging the two feeds into one log: then one program is again a single point of failure. Picking whoever arrived first: a slow copy could pull a price backwards.
**Cost.** Twice the memory, disk and work. Both logs are in one folder, so one full disk stops both.

### 11. A broken book is thrown away, never patched (`book.hpp`)
**Problem.** After a lost change, later changes cannot repair a book.
**Choice.** Any surprise (a wrong checksum, a hole in the numbers, a digit too many, crossed prices) makes the book unusable until the next full list. The engine asks the recorder for one.
**Rejected.** A tolerant reader that skips what it does not know.
**Cost.** A harmless change in an exchange's format makes its books disappear. That is loud, and it is meant to be. And the surprise need not be ours: in 844,707 real messages two were refused because the exchange itself sent a best bid above its best ask. Both were whole books, so nothing was lost on the way, and the next message brought a good one.
Kraken's checksum covers ten levels, so only ten are used for prices there.

### 12. Whole numbers, no floating point
**Problem.** Kraken's checksum is over the digits, and sums of money must come out the same everywhere.
**Choice.** Prices and sizes are 64-bit counts of hundred-millionths. Sums use 128 bits.
**Rejected.** `double`: 0.1 + 0.2 is not 0.3. A decimal library: slower, and a dependency.
**Cost.** At most eight decimal places. A ninth one that is not zero is an error, not a rounding.

### 13. An answer says exactly what it was made from
**Problem.** "The engine showed a wrong price" must be a question with an answer.
**Choice.** Each answer has the number and the header CRC of the last record it used from each log. `flux-tool verify` replays to that place and compares every field. A second version in Python, which shares no code, does the same for the fake exchange's logs. It reads only Kraken's format, the one that exchange speaks.
**Rejected.** A log file with text: nobody replays it.
**Cost.** 80 bytes for each saved answer. By default one in a thousand is saved. It proves that the engine repeats itself. It does not prove that the rule is right.

## Threads and delay

### 14. Work is shared by asset, with no queues (`engine.cpp`)
**Problem.** One core was enough for the live feed, but a replay should use more.
**Choice.** Each worker owns some assets. All workers walk every header in both logs and use only their own payloads. Nothing passes between them.
**Rejected.** One reader that hands work out: every message would cross between cores, and queues can fill up. Sharing by exchange: one answer needs all four.
**Cost.** Every worker pays for every header. BTC alone is 22 percent of the work, so no split can be more than 4.5 times as fast. The default is two workers, because live the other programs need fast cores as well.

### 15. The board has one writer for each slot, and no lock (`shared.hpp`)
**Problem.** Other programs read answers, and a paused reader must never hold up the engine.
**Choice.** A version number that is odd during a write. A reader that sees it change tries again. The data is copied as atomic words, because plain bytes would be a data race.
**Rejected.** A mutex in shared memory: a reader that is paused while holding it stops the engine.
**Cost.** A reader may have to try again. It sees only the newest answer, not each one.

### 16. When overloaded, answer less often and skip nothing
**Problem.** More messages can arrive than answers can be worked out.
**Choice.** Up to 512 records from each log are applied, then each changed asset is answered once.
**Rejected.** Dropping messages: a book needs every change. Answering each: then it never catches up.
**Cost.** Between two looks, a reader does not see the states in between.

### 17. Sleeping by default, spinning if you ask for it
**Problem.** Waking a sleeping thread takes tens of microseconds.
**Choice.** `--spin yes` keeps a core busy instead. It is off by default.
**Rejected.** Spinning always (tried): on a crowded laptop it lost to sleeping, because the programs took turns on the fast cores.
**Cost.** One whole core for each thread that spins: one for a recorder, and two for an engine with two workers.

## The exchange

### 18. One thread, one order of events (`match.hpp`)
**Problem.** Who was first must have one answer.
**Choice.** One command in, events out, on one thread. Prices are whole ticks and an index into an array. Three levels of bits find the best price. Orders are linked in time order. The core allocates everything at the start.
**Rejected.** A tree of prices: right for a wide range that is mostly empty. It was not timed here. Locks and several threads: they would wait for each other.
**Cost.** One instrument for each program, prices from 1 to 262,143 ticks, and about 110 MB for each copy of the book. The program has two, one for repair.

### 19. A command is logged before anybody hears of its result (`venue.hpp`)
**Problem.** The exchange can die between matching and answering.
**Choice.** Log, match, then answer. Each trader's commands are numbered 1, 2, 3. Only the next number is taken. After any break the trader logs in, says which report it has last, and sends again under the same number.
**Rejected.** Remembering answers for a while and comparing contents: "a while" is a guess. Answering first and logging later: quicker, and wrong after a crash.
**Cost.** A trader has one line of commands. A restart reads the whole log. On two machines, "logged" means that both have it, so the answer waits for the second one (28).

### 20. Every start is a new session with a name
**Problem.** After a power cut the log may lack its end. The same change numbers were given to other changes, and followers kept wrong prices and called them good.
**Choice.** Each start writes a mark in the log and names the session before it. A later name is always higher, so a late packet from an old session is ignored. For that the mark must be on the disk before the exchange speaks. Followers and traders who know more than the log are told so. A follower that knew the session before, and is not past the start of the new one, keeps its book.
**Rejected.** A session only when damage is found: the loss may not show. A list of old sessions to ignore (tried): a late packet could put the live one on it.
**Cost.** One disk sync at each start. And on one machine the exchange admits a loss, it does not prevent it. On two, a takeover is a new session as well (29).

### 21. Prices on two multicast lines, with a repair service beside them (`feed.hpp`)
**Problem.** One slow listener must not hold up the others, and packets get lost.
**Choice.** Each packet is sent on line A and line B. Changes are numbered and carry totals, not differences. A follower uses the first copy, waits 0.2 ms for the other line, and then asks the repair thread. That thread has its own book, built from the log.
**Rejected.** A TCP stream for each listener: the work grows with their number. Repair on the trading thread: a flood of questions would slow orders.
**Cost.** Everything is sent twice, and the book is kept twice.

### 22. "Good" prices are judged by when they were sent
**Problem.** A slow follower that works through old packets hears something all the time and looks fresh.
**Choice.** A price is good if no known change is missing, the last command is complete, and the newest packet was sent less than 100 ms ago. Clocks are compared by timing a question, which gives a bound on the safe side.
**Rejected.** "Heard from lately" (tried): that is the problem above. Clocks set by a time service: they can be wrong without a sign.
**Cost.** Good prices are sometimes called old. A change that nobody has mentioned yet cannot be known.

### 23. A replaced program never comes back
**Problem.** A trader's program hangs, a new one takes over, the old one wakes up.
**Choice.** Each start of a program has a name. Its first login goes into the log. From then on the one before it is refused, on any connection and after any restart.
**Rejected.** "The newest connection wins" (tried): the old program reconnected and threw out its replacement.
**Cost.** Names are kept for ever. A program that hung before its first login looks new when it wakes up, and wins.

### 24. A round of turns has a fixed length (`venue_net.hpp`)
**Problem.** Five hundred busy connections, each with a fair turn, made one honest order wait up to a tenth of a second.
**Choice.** All turns together last 200 microseconds, with at least one message each. Whoever waited longest goes first. A connection that is not logged in is closed. One that does not read is not served. It is cut off after 5 seconds, or after 50 ms once 64 MB wait in all.
**Rejected.** A fixed turn for each (tried): fair, and still slow. A thread for each connection: the core would need a lock.
**Cost.** 250 logged-in programs that never pause still slow an order to 1 or 2 ms.

## The pair

### 25. Two copies and a small third voter (`pair.hpp`)
**Problem.** Losing the machine must not lose a record that somebody has seen. And silence looks the same whether the partner died or the cable was cut.
**Choice.** A record is released once both copies have it on disk, or one copy alone after it has written that down (26). To lead takes two votes of three. The third is a witness that keeps no records. The shape is old: two copies and a witness, with Raft's elections.
**Rejected.** Two machines alone: both may act, and then there are two logs. Three full copies (plain Raft): the better known way, and it needs a third machine with all the data. A lease: it needs clocks that can be trusted, and a program can freeze between the check and the act.
**Cost.** One rule that Raft does not need (26). When two of three are gone it stops, unless the last one had written "only me" and the witness had stored it.

### 26. A note says who may lead
**Problem.** The witness has no log, so it cannot tell whether a candidate has everything.
**Choice.** Before a leader releases anything alone it writes "only me", and the witness stores it. When the partner has caught up, it writes "either". A voter refuses a copy that its note rules out, unless that copy shows a newer note.
**Rejected.** The witness counts records: a count does not say which ones. Never releasing alone: then one lost machine stops the service.
**Cost.** If the only copy that the note allows is gone, the pair stops until it is back, and says so. If its disk is lost, that is for good. There is no command to force it.

### 27. Store first, then speak, also after a restart
**Problem.** A killed witness read back a note that was never synced, and confirmed it. Then the power went.
**Choice.** Nothing is said that rests on bytes that are not synced. A restarted node syncs what it found before it says anything. A replaced disk gets a random name and counts for nothing until a leader has filled it and the witness has confirmed the leader's note anew.
**Rejected.** Letting an empty disk join like a slow follower (tried): it had forgotten its votes, and once it was elected and all released records were lost.
**Cost.** Each batch waits for two disks. The exchange can leave that out with `--store memory`. Then a machine that was restarted cannot know what it forgot, so it counts as a replaced disk. No new rule was needed. If both lose power, the exchange stays down.

## The exchange on two machines

### 28. Copy the orders, not the results, and apply only what is final (`safe.hpp`)
**Problem.** A trader was told "you traded", and then the machine that said it is destroyed.
**Choice.** The leader puts each order at the end of the pair's log. When the pair releases it, both machines match it, to books that were equal before. Only then is anybody told. The same log gives the same results, so the other machine needs no step to rebuild the book when it takes over. `SafeVenue` is one Node made of `Pair` and `VenueNode`, and the simulator runs it as it is.
**Rejected.** Copying results: there is more to copy, and then two things have to agree. Answering first and copying later: quicker, and untrue if the machine dies in between.
**Cost.** An answer waits for the other machine. Measured with both on one laptop: 111 µs and not 50 if both only have it in memory, 16 ms if both have it on the disk. Both must run the same version of the matching code, and nothing checks that.

### 29. A takeover is a new session, although the design first said no
**Problem.** The first design said: released orders are the same on both machines, so change numbers carry on, and nobody has to know that the machine changed. The numbers do carry on. Two other things do not. The new machine has another clock, and followers judge the age of a price by the clock of whoever sent it. And a winner has every released order in its log, but does not know yet which of the last ones were released. A trader could hold a report about one of them, and be told that it does not exist.
**Choice.** The winner writes a session mark into the pair's log and says nothing before that mark is released. Then everything before it is released too. Raft's leaders do the same with an entry of their own term. Followers see the new name, compare clocks again, and keep their book.
**Rejected.** Followers that go on with the old machine's clock. Planted as a bug, it made old prices pass for good, but only after thousands of random runs (32). Speaking as soon as the vote is won: planted too, and found within hundreds.
**Cost.** The mark has to be stored as safely as an order before the first answer can leave. A follower that missed two takeovers in a row starts again from a snapshot.

### 30. An old leader may talk, but its prices say when it surely led
**Problem.** A leader that is cut off does not know it. All it can say is true, because it was released. But it may be old, and a price called good must not be old.
**Choice.** Each message of a leader carries its time. When another node confirms it in the same term, no later leader existed at that moment. Prices carry that time and not the time now, so after 100 ms without a confirmation followers stop calling them good. Raft calls this a read index.
**Rejected.** A lease, "I lead for the next 100 ms": the program can freeze between looking at the clock and speaking. This is a statement about the past, so a freeze cannot make it false. Forbidding it to talk: it cannot know when.
**Cost.** A confirmation from a replaced disk must not count, because that machine may have led and forgotten it. The first version missed that, and a reviewer showed old prices called good. And the clock has to go on while a computer sleeps. On Linux the usual one does not, so another is used there. A virtual machine that is paused could still break it.

## Testing

### 31. Decisions are Nodes, and Nodes run in a pretend world (`node.hpp`, `sim*.hpp`)
**Problem.** The worst bugs need several accidents in the right order, and real programs cannot repeat them.
**Choice.** Code that decides gets a `World` with `now`, `send`, `wake_at`, `append` and `flush`. The simulator gives it a pretend one where time, loss, kills and power cuts follow a seed. A failing run is cut down to the shortest list of faults.
**Rejected.** Only killing real programs: that is done as well, but it is slow and never the same twice. A model checker such as TLA+: it checks the design and not this code. It would be a good next step for the pair.
**Cost.** The recorder and the market data engine are not Nodes. They are tested only with real programs. What the pretend world leaves out it cannot find: full disks, changed messages, slow lines, threads.

### 32. A guarantee needs a test that fails when it is broken
**Problem.** Tests that pass prove little. In the first version 19 of 40 planted bugs went unnoticed.
**Choice.** Plant bugs one at a time and look at what catches them: 107 in the simulator, 64 in the pair and 41 in the exchange on two machines. All were noticed but one, a follower that keeps the old machine's clock after a takeover (29). That takes 13,217 random runs, and the script allows 5,000. `tests/pair_bugs.py`, `tests/safe_bugs.py` and `tests/sim_planted.py` keep the lists. The clean code has to pass first, or every plant would seem to be caught. `sim_planted.py` checks that by itself. Before the other two, run `make sim`, `tests/pair.py` and `tests/safe.py`.
**Rejected.** Counting covered lines: a line can run without anybody checking what it did.
**Cost.** Machine time: about ten minutes for the simulator's 107 bugs, about as long or longer for the 41 of the exchange on two machines, and well over an hour for the pair's 64 on a busy laptop. And somebody has to think of the bugs.

## Known weak places

- On two machines the exchange holds its whole log in memory and never trims its journal. Copying 18 million records to a replaced machine took more than 20 seconds in one test. In another, on a very busy laptop, a machine that only came back with 4.5 million was not level after 20 seconds. One batch is on its way at a time, so on disk the full speed depends on how many orders wait: 57,000 a second with 1,024 of them, 122,000 with 16,384. What limits the second number was not found out.
- The exchange has no checkpoint, no passwords and one instrument. It keeps every report to every trader in memory, 80 bytes each, so a restart gets slower and the program larger all day.
- The cost of a whole order leaves out exchange fees. With fees another exchange can be the cheapest. The browser part of Flux has them.
- If one of the two machines is down and the other is then destroyed, what it told meanwhile is gone.
- A change deep in a large Coinbase book moves up to 128 KB in memory.
- The live tests use a fake exchange that speaks only Kraken's format. The other three formats rest on unit tests and one recording.
- Every number here comes from one macOS laptop, with both machines on it. On Linux the tests run in CI, and no speed was measured there. Core pinning for Linux is written and nothing tests it.
- Power cuts were imitated, on a copied disk image, in the simulator, and by taking away what was never synced.
