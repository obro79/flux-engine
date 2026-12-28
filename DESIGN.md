# Design decisions

Eleven decisions worth arguing about, with what broke where something did, and then one line for each of the others.
"Tried" means that it was built and dropped. Everything else was rejected by argument, without building or timing it.
File names are in `src/`. Who made these designs and reviewed them: [how it was built](HOW-IT-WAS-BUILT.md).

**The log:** [1](#1-the-log-is-the-truth-and-a-record-appears-all-at-once) · [2](#2-a-file-is-whole-and-on-the-disk-before-it-has-a-name) · [3](#3-the-disk-is-asked-once-a-second) · [4](#4-damage-is-never-stepped-over)
**The exchange:** [5](#5-one-thread-matches-and-a-price-is-found-in-at-most-eight-steps) · [6](#6-log-first-answer-second-and-every-start-is-a-new-session)
**Market data:** [7](#7-readers-never-hold-up-the-engine)
**Two copies:** [8](#8-two-copies-and-a-witness-not-plain-raft) · [9](#9-a-takeover-is-a-new-session-and-an-old-leader-cannot-pass-old-prices-for-good)
**Nasdaq's formats:** [11](#11-nasdaqs-formats-are-spoken-by-a-program-beside-the-exchange-that-reads-its-log)
**Testing:** [10](#10-decisions-run-in-a-pretend-world-and-the-tests-are-tested)

## 1. The log is the truth, and a record appears all at once

`log.hpp`, `disk.hpp`. A program can die at any moment and take its memory with it. So each input is first written to one numbered log, a write-ahead log, and everything else is worked out from it. Code that decides may not read a clock, a random number or an address. The time is written into the log with the input and read from there.

Other programs read the log while it is written, and they must never see half a record. The file is mapped into memory. The record is copied in, and its first eight bytes, the length and the checksum, are stored last in one atomic step (a release store, which readers load with acquire). Zero there means "not finished". The operating system owns those pages, so they survive `kill -9`.

A `write()` for each record would cost a system call per message, and a reader could see part of one. A queue in shared memory makes the writer wait or drop something when it is full, and a reboot empties it. A database is made for finding and changing rows, and here records are only added and read in order.

The price: a mapped file on a full disk kills the program that writes to it, so space is set aside first. And a long log makes a long restart. The engine has checkpoints for that, and the exchange has snapshots, on one machine and on two.

## 2. A file is whole and on the disk before it has a name

`disk.hpp`. This one was found by a test and not by thinking. The first version only reserved the space for a new file. In a test that imitated power cuts while old files were deleted, nothing started again (`e332803`). The new files had been given the space of deleted ones, and showed their old records. The checksums were right, because those had been good records once.

Now a new file is filled with zeros, forced to the disk, and only then renamed to its log name. A page lost in a power cut reads as zeros, so a file full of zeros has not been used yet, and a file with no bytes, or one that is missing where the log goes on, is damage. (Two copies with `--store memory` leave it in the drive's cache, because after a power cut they do not trust these files. See 8.) Another thread makes three files ahead, so the writer hardly ever waits for one.

A mark at the start of each page would work too, but every reader would have to know about it. The price of the zeros is that every file is written twice.

## 3. The disk is asked once a second

`log.hpp`, `venue.cpp`. Forcing data all the way to the disk takes about 5 ms on the laptop, because macOS has to empty the drive's own cache too. Once for each record would mean 200 records a second. Once for each group would be safe, and every answer would wait those 5 ms.

So another thread does it once a second (`--sync-ms`). A killed program loses nothing, because the pages belong to the operating system. A power cut can lose about the last second. For market data that is a small loss. For an exchange it means that an answered order can vanish. The exchange on one machine does not hide it: a trader who knows more than the log is told so (6). To lose nothing in a power cut, wait for the disk before each answer. The two copies do that with `--store disk` (8).

One detail is easy to get wrong. The page in use cannot be saved without stopping whoever writes to it, so it is left for the next time. The exchange therefore saves twice in each second. The recorder saves once, so its last page can wait almost two.

## 4. Damage is never stepped over

`log.hpp`, `book.hpp`. A bad record in the middle of a log is tempting to skip. The result would be a book that lacks one change and looks fine. So a reader stops there and says so, and the engine drops that log and goes on with the other one. Books follow the same rule. After a wrong checksum, a hole in the numbers or crossed prices, a book is unusable until the next full list.

What broke: each worker skips the contents of messages that belong to others, and at first it did not check them either. But it does use the time and the number of every record. One flipped bit in such a time went unseen by every worker that did not own the message, so a dead log could pass for a live one (`37745fd`). Now the header has a checksum of its own that every reader checks, and the contents have another for whoever uses them.

The price: if both logs are damaged, the engine stops. And a harmless change in an exchange's format makes its books disappear. A checksum finds accidents, not somebody who edits the file.

## 5. One thread matches, and a price is found in at most eight steps

`match.hpp`. Who came first must have one answer, so there is one thread: one command in, events out. It serves many stocks, up to 16,383. No order depends on another stock, so more cores means more programs, each with its own stocks, log, ports and price lines. If one of them dies, the others do not notice.

It used to be one stock for each core, with room for a million orders, a table to find them by number, and a place in an array for each price. That was 110 MB, whether anybody traded it or not. The table was most of it. Now the orders of all stocks share one array and one table. Prices with orders hang on pages of 16 places, and a page exists only where prices part. A stock with one price on a side needs no page, and an empty one takes 8 bytes. Orders at one price are linked in time order. Prices run from 1 to 2^30 - 1 ticks, because the wide range costs nothing until somebody uses it.

Two versions were built, and ran in turns. The other one keeps each stock's prices sorted in a balanced tree of small nodes.

| Rough: a busy laptop, medians of 3 rounds | Pages | Tree |
|---|---|---|
| A command, one stock | 0.32 µs | 0.31 µs |
| A command, 8,000 stocks | 0.69 µs | 0.57 µs |
| The largest command, 1,000 trades at 1,000 prices: half are done in | 0.33 ms | 0.51 ms |
| The same: 99% are done in | 0.75 ms | 0.77 ms |
| Memory with nothing in it | 17 MB | 1 MB |
| Memory for 4,194,304 orders, as awkward as can be | 606 MB | 356 MB |

We took the pages, because they have less that can go wrong: nothing is split, joined or balanced, and the table of orders never grows. The speeds do not decide it. The averages are close. A large command holds up everybody, and there the pages are usually faster, but the slowest one in a hundred takes as long with either. The tree needs less memory. Pages of 64 places could take up to 352 bytes for each order, and 16 places are as fast, so now it is 152 at most.

The core sets aside all its room at the start, but the system hands out memory only when it is first used. So memory follows the fullest the books have been, and it is not given back. The program holds four copies of the books: for trading, for repair, and both again for snapshots. All stocks share the room, so one trader can fill it for everybody. Nothing stops that, and nothing did before.

The table that finds an order by its number chains orders in the same place. The place comes from a secret, odd factor, so nobody can choose numbers that all meet. Locks and several threads would mostly wait for each other, because nearly every new order has to look at the best price.

## 6. Log first, answer second, and every start is a new session

`venue.hpp`. The exchange can die between matching an order and answering it. It logs, matches, and then answers. Each trader numbers their commands 1, 2, 3, and only the next number is taken. After a break the trader logs in, says which report they have last, and sends the command again under the same number. So it is done once, whether or not it was done before the crash.

The danger: after a power cut the log may lack its end. The exchange would then give the same change numbers to other changes, and price followers would keep wrong prices and call them good. A list of old sessions to ignore would not do, because a late packet could put the live one on it. So each start writes a mark with a name that is higher than any in the log, and the exchange waits for the disk before it speaks. If a disk lied and lost that mark, the next name may be lower than the lost one, but it is not the same one: it leaps ahead by a piece of the clock (`57f6a68`). The first try looked at the clock twice, took the second time for a jump, and so named every session up to a second ahead (fixed in `91ac6b1`). A follower that heard the lost name then calls no price good until it is started again. (If that save fails, it only prints a warning and goes on. The log of the two copies ends the program instead, which is safer.)

The price: one wait for the disk at each start. And the exchange on one machine admits a loss, it does not prevent it.

## 7. Readers never hold up the engine

`shared.hpp`. Other programs read the engine's answers from shared memory. With a mutex, a reader that is paused while holding it stops the engine. So each slot is a seqlock: one writer, and a version number that is odd during a write. A reader that sees the number change tries again.

The data is copied as relaxed atomic words. The writer has a release fence after the odd number and a release store at the end. The reader has an acquire load before the copy and an acquire fence after it. Plain bytes would be a data race in C++, even though bad copies are thrown away. No bug led to this choice. It is here because it is easy to write in a way that works on Intel and fails on ARM. One test reads two million times against a writer. `make tsan` runs a stress test under a thread sanitizer.

The price: a reader sees the newest answer, not each one, and it may have to try again.

## 8. Two copies and a witness, not plain Raft

`pair.hpp`. One machine is not enough if an order must survive the loss of that machine. Two are not enough either. Silence looks the same whether the other one died or the cable was cut, and if both go on there are two logs. So a third one votes.

**What this is.** It is primary and backup, an old idea, with Raft's election to pick the primary and a witness that stores which copies count.

**What is Raft here.** Terms, one vote in each term, and a leader that needs two votes of three.

**What is not.** In plain Raft all three machines keep the log, and a voter compares the end of its log with the candidate's. Here the third, the witness, has no log. Instead, each of the three keeps a small note that says which copy may lead: "either" or "only this one". A leader writes "only me" when it wins and whenever the other falls silent. It writes "either" again once the other has everything that may have been released. A voter refuses a copy that its note rules out, unless that copy shows a newer note that allows it.

**Why.** Only to do without a third machine that holds all the data. One kind of Raft witness keeps just the number and term of each entry. It would work as well, and it is better understood. But while one copy is away, that kind has to store something for every batch. The note is stored only when the permission changes. Apart from that moment, no order waits for the witness.

**What that costs, and it is a lot.**
- When the copy that follows dies, every answer waits for about 0.2 seconds, until the leader gives up on it and the witness has stored "only me". Raft with three machines goes on with the third.
- After one loss, plain Raft still has every committed entry on two machines. This has it on one. After 0.2 seconds of silence the leader goes on alone, and what it says then rests on one disk.
- If the only copy that the note allows is gone, the exchange stops, even if that copy had told nobody anything new. If its disk is lost, that is for good. There is no command to force it.
- The rule is not Raft's, so Raft's proofs do not cover it. There is an argument in the comments at the top of `pair.hpp`, random tests, and a check of every order of events for small cases. That is not a proof. With a third machine to spare, plain Raft is the better choice.

What broke the promise was mostly about disks.

*A witness forgot.* The first rules did not cover a witness that is killed, reads back a note that was never forced to the disk, confirms it, and then loses power (`fe11198` rebuilt them). Now nothing is said that rests on bytes that are not on the disk, also after a restart. (`--store memory` leaves the disk out on purpose. Then a machine that restarts counts as one with an empty disk, and if both copies lose power the exchange stays down. So `safe` does not ask the drive to empty its cache then, but for one small note at its start. That would hold up all other writes, and it once did so for each file of the released log and each snapshot. The witness still asks for it, because its votes and notes must stay, and so does `nasdaq_gate` for each block of its messages and each state: it has a promise of its own to keep. So beside a gateway the drive is asked up to once a second, and what that costs at full speed was not measured. When the same folder is used with `--store disk` later, all of it is forced once, before it counts.)

*An empty disk.* A machine with a new disk has forgotten its votes. If it is let in like a slow follower, it can win and lose everything. So what an empty disk stores does not count until the witness has confirmed that leader again, and it may not vote or lead until a leader has filled it (`76f9161`).

*What if a copy cannot remember everything?* Until December 25 each copy kept the whole log in memory and on its disk, so it stopped after about 28 million orders. A Nasdaq day has about 250 million. Now each copy takes snapshots of what it has worked out from final records, as the exchange on one machine does. Then it forgets those records, in memory and on the disk. A copy that comes back and lacks something that is forgotten gets the snapshot and then the rest, while trading goes on.
  - *Why nothing is lost.* A copy "has" a record if it is in its log or in a snapshot that is safe on its own disk. A snapshot has final records only, and those are the same on both copies for good. So every argument about who has what still holds, with that wider meaning. This is rules 8 and 9 in `pair.hpp`.
  - *One way in.* A copy that has received a snapshot stores it whole, then writes in one piece that its log now begins there. And then it starts again, as after a kill. So a snapshot is read in one place only, and a kill at any moment leaves the old state or the new one.
  - *Never take back what is there.* A late piece of an old snapshot could wipe out newer records. So a copy takes a snapshot only if its own log does not have the last record in it.
  - *Two ways to start.* A disk can spoil a file. So the last two snapshots are kept, and all of the log after the older one. The journal names each snapshot with its size and checksum. A file that it does not name, or another one under that name, is never read.
  - *How much disk.* A machine keeps two snapshots, the journal and the released log since the older of them, and up to `--keep-mb` more of the released log for outside readers (1,024 if not given). A snapshot is taken when a file of that log is full (`--file-mb`, 64), at most every `--snapshot-ms`, and only once the log has grown by as much as the last snapshot weighs, or by an eighth of `--max-mb`. So all snapshots together weigh no more than the log. Before, a full book was written out again for every file. Once half of `--max-mb` is orders that no snapshot covers, one is taken at once, in the middle of a file too. Without that rule the exchange could stop for good: with its memory full it took no orders, without orders the file never got full, and only a full file brought the snapshot that makes room. Most of a snapshot is reports: 88 bytes each, and `--keep-reports` for each trader (100,000), so up to 9 MB for a busy one. Both machines should get the same settings. Two things can add to that. When a machine finds its released log wrong, or gets a snapshot, it writes that log anew and keeps the old files in `R.old-N`: the first ones ever and the last ones. And when orders come faster than they can be copied, the journal can grow to about five times the orders that wait.
  - *What was found on the way.* The released log survives a kill, so the thread that takes snapshots could be ahead of the program that had just started, and offered it a snapshot of records which that did not know to be final. The machine ended. `safe.py chaos` found it, after it had passed several times. The simulator could not: its machines had no released log of their own. Once they had one, it found that after a disk had lied the released log could keep old records that the journal had replaced, and nobody noticed. Now the machine stops ("a disk that lied", below).
  - *What it costs.* A snapshot of a full book is large, and the copy that gets one is silent while it starts again with it. If both snapshots on a disk are bad, that machine refuses to start and needs a new disk. A new version of the program that reads snapshots differently can not go on from old ones, and the start of the log is gone. So change versions between two days, with new folders.

*A late word from a disk that is gone.* A confirmation sent before the disk was replaced could arrive after the leader had learned that the new disk is empty. Then the leader took the old disk for back, and an order that was final could be replaced by another. Hundreds of thousands of random runs had not found it. `make every-order` runs the real code through every order of events within small limits, and found it in 7 seconds (`b0faabb`, fixed in `1711783`).

*A disk that lied.* If a disk says that a vote is saved and a power cut takes it, a copy can win a term that already has a leader. Then one number and one term can belong to two different orders. Each copy took its own for the one of the other, for ever, and said nothing. The loss cannot be prevented, because no program can know that its disk forgot. The silence could be: each message of a leader now carries a running checksum of its log, and a copy whose log differs stops (`d8dce3e`). It could also happen after a restart. A copy no longer knew what it had released, and let the other one write new orders over old ones. Its released log kept the old ones, so its price service told something else than the exchange. Now it reads that log first, and stops (`7949171`).
A snapshot was a way around that: it takes the place of all records before it, and nobody compared what was forgotten. So each copy keeps a short list of who began to lead at which record, with the running checksum there. The list is never forgotten, and it comes with each snapshot. Two logs that part do so where one has a new leader, so the lists differ, and a copy that had released something else stops. Somebody then has to look at both logs. With a new disk the copy that stopped follows the other one. A new disk for the other one instead does not help: the notes allow nobody else to lead, so the exchange stays down. What only the stopped copy has is in its released log, and putting that right with the traders is work for people.

*A length that nobody checked.* A message between the machines had a checksum, but one wrong bit in its length made the other end wait for up to 64 MB. All that arrived meanwhile counted as a sign of life, so it was deaf for hours and nobody hung up. The length has a checksum of its own now (`0c87feb`). Answers about prices had the same fault (`91ac6b1`).

*A clock that was looked at twice.* A repair for a leader that hears nobody read the time twice in one step. On Linux the second time is always a little later, and the leader never went on alone. The pretend clock stood still within a step, so no simulation could see it. Now one of them moves at every look (`cc6a6e7`).

*A leader that slept.* When both copies stood still for more than 0.4 seconds, because their disk held them up, the leader found that it had heard nobody for so long, gave up the lead, and an election came on top of the pause. It had counted its own sleep as the silence of the others. Now, if the witness was well when the leader last looked at its clock, the leader listens for 0.1 seconds more before it gives up. It does so once, until it hears the witness again, so a machine that never gets enough time still gives up. Meanwhile it may do nothing that it may not do in any other silence: it releases nothing alone, and its prices keep their old time. With both copies stopped for 420 to 900 ms, prices came back at once in 20 of 20 tries, and before in 8 of 20. In the others about 200 ms were added (in memory, load 3 to 5). Letting it release or vouch for prices while it listens is planted as a bug, and found within a few runs. A copy that follows and has slept can still ask for votes as soon as it wakes. That election takes a few milliseconds.

## 9. A takeover is a new session, and an old leader cannot pass old prices for good

`safe.hpp`. Orders are copied, not results. The leader puts an order into the shared log. Once it is final, the leader matches it and answers. The other copy already has the order in its log, and matches it when it hears that it is final. The same orders in the same order give the same book, so at a takeover it has only the last few orders left to match, and nothing to rebuild. Copying results would mean copying more, and then two things have to agree.

So it looks as if nobody has to know about a takeover. That is wrong in two ways. A price follower judges the age of a price by the sender's clock, and the new leader has a different clock. And a new leader has every final order in its log, but does not yet know which of the last ones were final, so it could deny a report that a trader holds. So it first writes a mark into the log and says nothing until the mark is final. Raft's leaders do the same with an entry of their own term.

A leader that was cut off does not know it. What it says is true, but it may be old. So while there are two copies, its prices do not carry the time now. They carry the last moment at which it surely led: when it sent the newest message that another node has confirmed. (A leader that goes on alone may use the time now, because the witness has stored that no other copy may lead.) After 100 ms without that, followers stop calling them good. A lease ("I lead for the next 100 ms") fails if the program freezes between looking at the clock and speaking. This is a statement about the past, so a freeze cannot make it false.

What broke: a confirmation is worth nothing if it comes from a machine that has forgotten. One with an empty disk confirmed the leader it had itself replaced, and that leader's old prices passed for good (`0d9bcf7`, fixed in `61e2bbe`).

*A connection that outlived the lead.* A copy that lost the lead kept its order connections. If it led again soon, it took the rest of what they carried, and that went ahead of orders that had been dropped in between. The numbers protect the order of each trader, not the order between traders who share a connection. Now it hangs up on everybody when it loses the lead (`tests/sim_player.cpp` shows it). The same can happen without any takeover: the shared log can be full for a moment and have room again for the next order. So a connection is closed as soon as one of its orders is not taken, and its owner sends again from there.

*A version that nobody said.* Both copies must run the same matching code, or the same orders give different books, and nothing would show it. A machine from before there were stocks read a stock as something else and traded on. So the first word on each connection is a version, and any other one is refused (`96f6a0b`). Whoever changes the rules of matching has to raise that number. No test can remind them. A merge is such a change too: two branches had each raised it from 3 to 4 for a change of their own, so version 4 meant two different programs, and after the merge it had to be 5.

The price: each answer waits for the other copy. And both have to be updated together, so there is no update without a pause.

## 10. Decisions run in a pretend world, and the tests are tested

`node.hpp`, `sim*.hpp`. The worst bugs need several accidents in the right order, and real programs cannot repeat them. So the code that decides for the exchange and the two copies has no sockets, files or clocks. It gets a `World` with `now`, `send`, `wake_at`, `append` and `flush`, and a few more for snapshots. The simulator hands it a pretend one, where delays, losses, kills and power cuts follow a seed. A run that fails is cut down to a short list of faults.

Tests that pass prove little, so ten scripts plant bugs, about 800 in all, one at a time, and see if a test fails: `sim_planted.py`, `pair_bugs.py`, `safe_bugs.py`, `snapshot_bugs.py`, `player_bugs.py`, `judge_planted.py`, `day.py bugs`, `every_order_bugs.py`, `nasdaq_bugs.py` and `nasdaq_more_bugs.py`, all in `tests/`. The first line of each `tests/*_bugs.txt` says how many were tried in the recorded runs, and the rest what noticed each. Some lists have grown since, so their newest bugs have no recorded run. For the two scripts of the gateway ([11](#11-nasdaqs-formats-are-spoken-by-a-program-beside-the-exchange-that-reads-its-log)), no run is recorded. CI does not run any of them. Some plants that reviewers got past the tests are in [how it was built](HOW-IT-WAS-BUILT.md#what-the-reviewers-found).

What broke was the simulator itself. After one fix, a single random number chose both the moment when a machine died and what its disk lost, so most combinations never came up (`b7e232f`). A simulator can go blind like that and still report no failures, so bugs are planted in it too.

The price: the recorder and the market data engine are not built this way, so the simulator does not cover them. They have unit tests and tests on the real programs. The pretend world has no limit on how much a line carries, and no threads. Its disks can be full, lie or go bad, and its clocks can jump, but its orders are never altered, only lost. So `tests/every_order.cpp` goes the other way for the two copies: small cases, but every order of events, on the same code ([8](#8-two-copies-and-a-witness-not-plain-raft)).

## 11. Nasdaq's formats are spoken by a program beside the exchange, that reads its log

`nasdaq_gate.cpp`, `nasdaq/gate.hpp`, `nasdaq/edge.hpp`, `nasdaq/rules.hpp`, `nasdaq/saved.hpp`. The exchange also speaks Nasdaq's published formats: orders in OUCH 5.0 over SoupBinTCP, and every order and trade in ITCH 5.0 over MoldUDP64. Both send numbered messages, and message 5,000 has to be the same after a restart, after a takeover and on either machine.

So they are not made when something happens. They are made from the log. One `nasdaq_gate` runs beside each exchange program and reads the log on its machine, with two copies the one of final records. It has its own book, works out what each record did, and puts the messages into one stream for each account and one for the public. The order of the log is the only order, and nothing that is said can be untrue later, because it was final before it was read. The times in the messages, the name of the session and the numbers of orders and trades come out of the log too.

The other way was to do this inside the exchange, as one more thing that it says. An answer would have two hops less. But then a mistake in this code stops the exchange, and on both machines, as both do the same with the same record. Beside it, a mistake stops gateways, and the exchange and its own traders go on. And the promises about crashes stay as they are: the gateway knows nothing that is not from the log, so there is nothing new to agree on.

How many gateways a mistake stops depends on where it is. What a client sends is first read by the gateway that he is connected to. A mistake there costs that one, and it starts again with nothing lost. But what follows the log is the same code on both machines, and it reads the same records. If it dies of one, both die, and again at every start.

What broke: just that. An `Account` command whose text had the wrong size made a trader an account for the core, and the gateway did not know his firm. His next order that wanted its firm shown stopped both gateways for good. No gateway writes such a record, but every program on the machine can. A day whose name had a space in it did the same. Now what makes no sense is left out, and a text counts only if it gives the very command that it stands behind (`15b1904`). `tests/fuzz_outside.cpp` puts any command with any text into the log, and whoever follows it has to live. That is a test and not a proof, so this is still the [weakest place](#known-weak-places) of the design.

What the exchange did need is a few commands of its own (`Wish` in `match.hpp`), because the rules differ. Our traders count 1, 2, 3, and a hole is refused. OUCH allows holes and ignores lower numbers. Our replace can keep its place. In OUCH it always goes to the back. Each message is one command in the log, a replace too, so no trade can come between the two halves. The original message goes into the log behind its command, because parts of it are repeated in the answer.

*Order and loss.* With holes allowed, an order that got lost can not be sent again once a later one has used a higher number. So everything a gateway says goes over one connection, in order. If anything on it is lost, or the lead is, every client is cut off and what they had sent is thrown away. After the login they hear what was done, and send the rest again. A client is let in only when the exchange on that machine leads, and the gateway has read its log to the end.

A leader that is cut off can believe for a while that it leads, and the other one is already further. A client that comes back from there names the session and asks for a message that this machine does not have. The gateway hangs up, and the client goes back to the other machine. `sim_nasdaq` found this one: at first such a client was let in, and heard that the stream was shorter than what it knew. `tests/nasdaq_bugs.py` breaks the gateway one line at a time to see that the tests notice.

*The time.* It comes out of the log as well, or the two machines would not say the same. The last message from a gateway says what time it was, and the exchange's clock counts on from there. That clock begins at the start of the computer, so the one of the other machine can be days ahead or behind. At first that showed: after a takeover the first order in our own format was days ahead, and as time never goes back, so was the rest of the day. Now the time goes on from where it was when another exchange program takes over. It is late by as long as the change took, until the gateway has said what time it is. That is the first thing it writes on each new connection.

A clock that is wrong is believed. If a machine whose clock is an hour ahead leads for a moment, the time of the day is an hour ahead from then on. As it never goes back, all messages have the same time until the other clock is there. Orders and trades go on. The log can not tell such a clock from an exchange that was down for an hour, so there is no limit that would be right. The next gateway to lead sees that the newest message is from later than its own clock says, and prints it. Only times from before the day, or later than a message can hold, are not believed.

*The day.* It is in the log as well. `Day` names the session, `List` gives a stock its name, `Account` says which trader uses OUCH, and then `OpenDay` and `EndDay`. The first gateway whose exchange leads writes what its setup file has and the log does not. In ITCH the public hears: start of messages, directory and "trading" for each stock, start of system hours, start of market hours. A stock that is added at noon is one more `List`, and is announced before its first order. The end is the same backwards, and every waiting OUCH order is canceled.

A log holds one day. The next one needs new folders, for the exchange too, and a gateway that finds a day that is over says so. To begin another day in the same log, the core would have to forget its accounts and their numbers, and the gateway its streams, both at the same record. A day that starts with nothing can not get that wrong. The price: what waits overnight in our own format goes too.

An account lasts as long as its day, also when its line is gone from the setup. Its firm and its user name can not go to somebody else before the next day, or a firm could trade with itself. Its orders stay as well. The gateway does not cancel them, because the other machine may just have an older setup. Whoever has the setup puts the line back with a new password, logs in, and sends a mass cancel.

The end of the session is not in the log. Each gateway ends its streams some time after the end of the day, by its own clock. So the log can go on after that, with a question or an order that came to the other machine. At first that stopped the program: a stream that is over takes no more. Now such an answer is kept behind the end, where nobody hears of it. If it were left out, two gateways would keep different things, because each has its own clock. Before a gateway ends the session it listens to nobody any more, and waits until what it had taken has its answer. If the exchange is lost just then, there is none, and nobody can log in again to ask.

*The log forgets, the gateway does not.* The exchange deletes log files that its snapshots replace. At first the gateway needed the log from its first record, so it could not run beside such an exchange. Now it keeps two things. One file has the messages of all streams since the morning, in blocks of 256, each with a checksum. A state says what the gateway was after one record: its book, its orders, and which blocks are whose. When it reads the first record of a new log file, a copy of the program (`fork`) forces the messages onto the disk, then the state, and only then gives it its name. The two newest states stay. A gateway that starts takes the newest state whose record is still in the log, and reads on from there. As the log is the same on both machines, so is the file, byte for byte, as far as both have read. Each gateway saves when it has time, so the two states of one are mostly not those of the other. If both saved after the same record, they saved the same.

That is also how a gateway gets help. One that was away for too long, whose disk is new, or that finds a damaged block, asks the gateway of the other machine for its newest state and for those blocks that it lacks or that have the wrong checksum. If the log on its own machine begins after that state, it asks for a newer one, which the other gateway then makes. Until it has everything its port stays closed, and clients go to the other machine.

At first it noticed that messages were gone only when a client asked for one of them. A gateway whose file was empty opened without a word. If the other machine then died, nobody had those messages any more. Now each start reads all that its state names, which takes about a second for each GB. If something is missing and the other gateway says nothing for a second, it opens with what it has and says so. And both may lack something at once. So a gateway also answers while it searches itself. Before, each waited for the other.

Two locks lie in its folder. A gateway that is alive has both. The copy that saves has only one, so whoever starts can tell a second gateway, which ends after a few seconds, from a dead one that still saves, which is waited for. And a gateway rests between two saves for as long as the last one took. It once looked at that only when the next one was due, and a quiet hour counted as an hour of saving. Then the log went past the limit below before there was a new state.

A checksum only says that a state is what somebody wrote, not that it makes sense. At first a gateway believed any state whose checksum was right, so one written by a mistake would have stopped it at every start, and what another gateway sent could push out our own good state. Now a state is tried before it counts. If it makes no sense it is deleted, and the one before it is used. `tests/fuzz_state.cpp` and `tests/fuzz_give.cpp` look for more of these (`2abff40`).

The exchange knows nothing of this. It does not wait for a gateway, and does not ask what one has read. It only keeps the last `--keep-mb` of old log files for whoever reads from outside, 1,024 MB unless told otherwise. That is the limit: a dead gateway costs so much disk and no more. We thought about a file in which the gateway says how far it is, and a log that waits for it. But that needs the same limit for a gateway that never comes back, and then the file only makes the disk emptier on good days. The limit counts from the last saved state, and not from the moment the gateway died. If both gateways are away for longer than that, or the only one is, the messages of the day can not be continued. The gateway says so and stays closed. With another gateway it goes on asking that one, as it may come back with the day.

The released log of a machine is written again if it is wrong, for example after a power cut that left a hole in it. That took the old part away on both machines, and with it the day of both gateways. Now what lies before the snapshot stays, if it leads to the same record. The exchange, its own traders and its log are not touched by that.

What bounds a day: on the disk the messages, once, because clients may ask for each of them until the evening; two states; and the limit above. In memory the orders that wait now, 20 bytes for each 256 messages, and a few constant buffers. An order that comes and goes unfilled leaves 145 bytes of messages, two for its owner and two for the public. So a day of 250 million such orders needs about 36 GB for the messages, and about 80 MB in memory to know where they are. That is worked out, not run: the longest run had 3 million orders. With one million of them waiting, the program had 114 MB, a state had 61 MB and took 0.2 s to make and save. The gateway stood still for 2.6 ms of that, for the `fork`. Starting from it took 0.1 s (one run on a laptop with a load of 38 on its 10 cores).

`sim_nasdaq` kills the gateway at each step of saving and copying, forgets the log at many speeds, takes disks away, damages bytes on them, and compares every message with the one made from the whole log. The real programs go through the same in `tests/nasdaq_forgets.py`. That found one more: the log of a machine that came back with a snapshot begins with a hole, and the gateway took that for a log in which nothing had happened yet, and waited for ever. The first repair looked only at later files, and a snapshot at the end of the first one brought it back.

*What it costs.* Two hops more for each order. On a virtual machine with 4 cores half of the answers took 1.4 times as long as in our own format, on a day of 300 stocks, and 1.5 times as long passed until all orders of that day were done, if they came at once and nobody waited (`tests/nasdaq_cost.py`, two copies in memory, medians of three turns). A first measurement said four times, and that was mostly not the gateway. The day was played at once, and OUCH has a connection for each account. Nobody promises an order between two connections, so the player has to wait for the answer of one account before the other may go on. Thousands of answers then come one after the other, and what is measured is the time of one answer. In our own format all traders share a connection, and nobody waits.

*Thousands of stocks at once.* The gateway has one thread, and that is its limit, not the number of accounts or stocks. In the first minute of thousands of stocks the largest single part of its work was to write the messages to its file, and when the disk was slow nobody got an answer. Now a thread of its own writes them, many at once (`gate_files.hpp`). What waits for the disk can be read from memory, and the copy that saves the state (a `fork`, which has the memory and not the thread) writes that part itself before the state counts. A kill takes what still waits. Nothing is lost by that: a state never names a message that is not in the file, and the rest is made again from the log, under the same numbers. If the disk is full, the gateway stops at its next message, as before. With `--store memory` the gateway also no longer asks the drive to empty its cache. The exchange had stopped doing that before, but each gateway still did it for every state, and held up the journals of the exchange beside it. So after a power cut its newest states can be gone or damaged. It sees that by the checksums, and needs the log or the other gateway. What is left: its own book and the messages take half of the thread, and orders coming in a fifth. A second thread for either would be a large change, and was not made. The speeds are in [TESTS-AND-SPEED.md](TESTS-AND-SPEED.md#speed).

What was the gateway's: while any order was on its way it looked at the log again and again, without a pause. With 4 cores for all programs, that core was the one that the leading exchange needed, and answers came late in groups. Now the exchange says when something new is in the log. The gateway waits awake for at most 0.15 ms after it has sent an order, lets others go first, and then sleeps. If the word of the exchange does not come, it looks every millisecond, and that is how it reads on a machine that does not lead. It also asked every socket in each round whether there was something, and a call for nobody is not free. With both gone, half of the answers on that day take 0.8 of the time from before. The slowest in a hundred are where it is still far behind: they took 3 to 10 times as long as in our own format, depending on the hour, and before the change 4 to 22 times. There the gateways, both copies, the witness and the player share 4 cores. What they wait for was not taken apart further.

While a gateway is down, its exchange leads on and nobody can reach it. Something has to start it again.

## The others, one line each

**Log and restart**
- Another program saves the engine's checkpoints (`tool.cpp`). `fork()` would make the first writes afterwards slow, on the live path.
- When several threads rebuild from one log, all must end at the same record, or they start over. A barrier was tried and did not see a log being repaired.
- Old log files are deleted only when no worker still reads them. Deleting by checkpoint alone took files from a slow engine.

**Market data**
- Two recorders and two copies of every book. For each market the engine takes the copy that is alive and whole, then the one that is further by the exchange's own time. Bitfinex sends none, so there it is the copy that missed nothing.
- Prices and sizes are 64-bit whole numbers, sums use 128 bits. Kraken's checksum is over the digits, so floating point is out.
- Each saved answer names the last record it used from each log, so `tool verify` can work it out again.
- Workers share the work by asset and pass nothing to each other. BTC is 22 percent of the work, so no split can be more than 4.5 times as fast.
- When overloaded, the engine applies every message and answers less often: up to 512 records from each log, then one answer for each asset that changed.
- An idle worker sleeps for 50 µs at a time. `--spin yes` keeps a core busy instead. It is off by default, because on a crowded machine two spinning programs take turns, and lose to sleeping.

**The exchange**
- Prices go out twice, on two multicast lines. A follower waits 0.2 ms for the other line, then asks a repair thread that has its own book.
- Who joins late gets the prices of all stocks in parts of up to 4,096, and asks for each. One answer could be 128 MB, and nobody else would be answered meanwhile. The parts are from different moments. A change says what is waiting at a price now, not by how much that differs. So the follower uses every change since the first part, and calls nothing good before it is past the last. If the exchange starts again and its log ends before the last part, the follower takes a new snapshot: that part may hold a price that never was. And if so many orders move ahead of the parts that twice the room is not enough, it begins again.
- A cancel under the wrong stock does nothing, and the answer names the right one. So a program that lost its reports can still find and cancel all its orders.
- A price is good if it was sent less than 100 ms ago, not if something was heard lately. Otherwise a slow follower that reads old packets looks fresh. When there is more to tell than fits in one packet, the first says since when it is out of date. The same if released orders still wait to happen, on a slow machine that was flooded.
- A trader's program that was replaced stays out for good. "The newest connection wins" was tried, and the old program threw out its replacement (`d8b61d1`).
- All connections together get turns of 200 µs, and whoever waited longest goes first. A fixed turn for each was tried, and a crowd slowed everybody's orders (`d8b61d1`).

## Known weak places

- Nothing that speaks Nasdaq's formats here has ever talked to Nasdaq. The documents were the only thing to compare with, read twice ([what we do with each rule](NASDAQ-ORDERS.md)).
- With one exchange program and no second copy, a power cut can take the last second of the log, and with it the last messages of `nasdaq_gate`. A client can then know more messages than there are.
- Both gateways read the same log with the same code. A mistake that depends on a record stops both at that record, at every start, and nobody can trade in Nasdaq's formats until the program is repaired. The exchange goes on, and the repaired gateway reads on from there with nothing lost. Mistakes of that kind were found and repaired ([11](#11-nasdaqs-formats-are-spoken-by-a-program-beside-the-exchange-that-reads-its-log)).
- A machine whose clock is ahead, and that leads for a moment, stops the time in Nasdaq's messages until the other clock is as far. The gateway says so and goes on.
- If the gateways of both machines are away for longer than `--keep-mb` of log, or the only one of a single exchange is, nobody can trade in Nasdaq's formats until the next day, which begins in new folders. The same if a block of messages is damaged on both machines and the start of the log is gone: whoever asks for it makes the gateway start again.
- A machine that comes back needs the gateway of the other one until it has copied the day. If that one dies before, the port stays closed until it is back.
- That a gateway survives a power cut is only shown for a pretend disk. The real one is told to sync in the same order, and a test looks at that order.
- Nothing limits how much one account sends. A question is one byte, and becomes a command in the log and an answer that is kept.
- `nasdaq_gate` has room for 512 connections. If it is full, whoever has waited longest without a login has to go. So somebody who opens hundreds at once can push out an honest client in the moment before its login.
- A gateway that is started again after the end of the day keeps the session open once more, for as long as at first, also for clients who were told that it is over.
- A mass cancel, and the end of the day, are one command each and walk through all books. Nobody else is served meanwhile.
- The exchange does not check who says that he is the gateway, just as it does not check who logs in as trader 5. Its port is on the loopback interface, and every program on the machine is trusted. The passwords of OUCH are checked by the gateway.
- The two copies cannot serve traders on another computer. Order ports and prices stay on the loopback interface (`venue_net.hpp`), and only the link between the copies takes an address.
- With two copies, a machine holds orders for a copy that is away only up to `--behind-mb`, or seven eighths of `--max-mb` if that is less. A copy that was away for longer gets a snapshot. If orders come so fast that this fills up again while the snapshot is sent and read, it gets another one, and may never catch up. Give it more memory then. And a machine that has just caught up can have more in memory than `--max-mb`. If it has to lead at that moment, it takes no order until its first snapshot is stored.
- A copy that comes back has to be faster than the traders. It gets 1 MB at a time and says when that is on its disk. If its disk needs longer than `--quiet-ms` (200) for each of these, the leader takes it for gone every time, and the two may never agree under full load. The leader says "leading ALONE" all the while, and one disk has the newest orders. Tried with about 20,000 orders a second and syncs that were slowed down on purpose, at load 6 to 7: with 100 ms it was level after 3 seconds, with 190 ms after 6, and with 300 ms not after 24 seconds, when it was as far behind as after 4. In another try it came closer, and the two had not agreed after 61. A copy that stands still for seconds now and then does catch up (`safe.py slow_back`).
- A program that reads the released log from outside has to keep up. What is older than the last two snapshots stays only up to `--keep-mb`. A program that is further behind stops and says that a file is missing.
- With two copies, only one batch is on its way at a time. If they wait for the disk, full speed depends on how many orders are waiting ([speed](TESTS-AND-SPEED.md#speed)).
- A trader's program that hangs before its first login looks new when it wakes up, and wins over its replacement.
- The live tests use a fake exchange that speaks only Kraken's format. The other three formats rest on unit tests and one recording.
- No speed on this page was measured on Linux, but for the ratios in [11](#11-nasdaqs-formats-are-spoken-by-a-program-beside-the-exchange-that-reads-its-log).
- Power cuts were imitated. A drive that lies about what it saved exists only in the simulator.
- If a disk lies, a copy that forgot can still win an election against one that remembers, because the witness has no log to compare. The other copy could warn it. It does not.
- Nothing limits how many orders one trader sends. A flood does not stop the others, but it fills the log.
