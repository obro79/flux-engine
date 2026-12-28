# Handoff, December 28, 2026

Work moves to another computer. This file is only on the branch `handoff`. Delete it before anything here goes to `next` or `main`.

## Start

```bash
git clone -b handoff https://github.com/obro79/flux-engine && cd flux-engine
make -j8 && make check
```

Needs a C++20 compiler and Python 3.14 (Apple's `python3` is too old for some tests: `brew install python`, and `/opt/homebrew/bin` first in PATH). No other libraries.
The other project, Flux (Python), is finished: `main` = `python-first` = `a6ec1b3`, all checks green.

## Branches

| Branch | Commit | State |
|---|---|---|
| `main` | `609cdd7` | Old. Waits for a decision to bring `next` over |
| `next` | `784de4f` | Everything that is done. Its tests passed on the laptop. GitHub: **13 of 18 jobs green, 5 red** for four reasons, see below: [run 52395346486](https://github.com/obro79/flux-engine/actions/runs/52395346486) |
| `handoff` | this one | `next`, plus the disk fix (not finished), plus the fix for gcc |

Every other branch on GitHub is from an earlier step. Seven have commits that are not in `next` as they are, and nobody checked for this note whether their content came in another way: `core-review`, `every-order`, `fees`, `linux-checks`, `live-fixes`, `snapshots-linux`, `snapshots-review`.

## 1. First: make `next` green

- **gcc (ubuntu-latest).** `tests/snapshot_files.cpp` has its own `operator new`, and gcc 15 takes the `free()` in it for a mistake. The last code commit on this branch forbids inlining there. No gcc was at hand, so this is **not proven**. Cherry-pick it to `next` and see.
- **any bytes at all.** `build/fuzz_itch` ended with a failed `MUST` in `many_messages` (`tests/fuzz_itch.cpp`, called from line 96) after some seconds. Cause unknown: the reader of ITCH, or the simple model in the test. This job was green on `8566ada`, but it tries random bytes, so the fault may be older. The run keeps no artifact with the input. To find it again: Linux, or `brew install llvm`, then `make fuzz`. Keep the bytes as a new file in `tests/fuzz_seeds/itch`.

- **two machines (both Linux jobs; the Mac passed).** `tests/nasdaq_day.py bytes` changes one byte at a time in what a client heard, and the judge must notice. One of 984 changes got NOT KNOWN from the judge that looks from outside, where BROKEN was expected: `heard Q byte 3`. In ITCH that is the first byte of the tracking number of a cross. Both jobs name the same byte with different seeds, so it is probably not chance. Not looked into.
- **gateway (ubuntu-latest).** `tests/nasdaq_breaks.py full` (part of `make real-disk`, Linux only). With the disk full, a gateway ended by itself with `write messages: No space left on device`, and the test stopped, because at that point it accepts only a gateway that it killed (`was_killed` in `tests/nasdaq_trade.py`). To find out: may a gateway end there? The messages are written by a thread of their own since `9b73b8a` (changed in `c053c12`), which may have changed when it ends. Not looked into.

Pushes to `handoff` start no checks. Only `next`, `main` and pull requests do.

## 2. Then: finish the disk fix

**The fault.** One piece of the real day (11:37 to 11:48) was not accepted in five of five runs, also at 10 times its speed: trading stopped for 1.2 to 4.9 seconds, and 1 is allowed. Nothing was lost.

**The cause, as far as it is shown.** With `--store memory` nothing is forced to the disk, but the thread that trades still called `write()` for its journal, and that call waits while the disk takes in something large, such as a snapshot. Both copies share the disk of one laptop, so both stood still at once.

**The fix.** Commits `c165c6b` and `7b4bbbd`: that thread copies its bytes into a mapped file (`src/pair_tail.hpp`, `--tail-mb`, 128), and another thread moves them into the journal. Old files are deleted on another thread too. DESIGN.md section 8 has the reasoning.

**The runs of that piece at 10 times its speed.** Only runs count in which the player itself was on time:

| Program | Files on | Result |
|---|---|---|
| before | memory disk | accepted twice, longest stop 558 and 561 ms, no wait for files over 304 ms |
| before | disk | not accepted, 1,662 ms, single waits for files up to 489 ms |
| an earlier state of the fix | disk | accepted once, 581 ms |

Nine more runs do not count, because the player was late or the laptop napped. In two of those, earlier states of the fix still stood still for about 2 seconds, so **the fix is likely, not proven**. The version on this branch has **not run on that piece at all**: its runs did not start, because the disk was too full.

**Tests.** Passed on this branch: `build/shelf`, `build/snapshot_files`, `safe.py stuck disk_full lied synced swapped --store memory`, `safe.py kill lied synced --kills 3`. Failed on a very busy laptop, before the last changes to this branch: `safe.py forget --store memory` (a machine took 373 MB, over its limit). On `next` it passed that day. Look at that one first: the tail is mapped memory and may count.

**Still to do, in this order:**
1. `safe.py forget steady narrow --store memory` on a quiet machine. If the tail is what counts, the limit in the test has to name it.
2. The piece three times with the fix and three times without, in turns, on a quiet machine with the lid open. Then its neighbour once, and `day/scenarios/busy-open.txt` three times each.
3. `make check`, `make sim`, `make every-order`, `make gateway`, `safe.py --kills 10`, `pair.py`, and the new bugs in `safe_bugs.py`.
4. Merge into `next`, push, wait until GitHub is green.

## 3. Where the real day stands

- The whole day went through the two copies in 41 pieces with kills. **39 are accepted, no confirmed order was lost in any run.** The exchange started anew between pieces, so it never ran a whole day in one life.
- Not accepted: the piece above, and the hours after the close, where only the player was late.
- The open to 9:35 at 10 times its speed: 4 of 6 runs accepted, before the disk fix.
- In Nasdaq's published formats, all stocks at 10 times the speed work only on a quiet laptop. The gateway's one main thread is the limit.

To make the tape of that piece again from the day's file (about 0.5 GB; a run says itself how much room it needs, and 20 GB free is comfortable):

```bash
gzip -dc 12302019.NASDAQ_ITCH50.gz > pipe &      # after: mkfifo pipe
build/day cut --from 04:00 --to end --split 09:20,16:00:10 --most 15000000 --only 10 --out day.tape < pipe
```

The piece is the second half of `day.tape.10`.

## 4. Known and left alone

- If only a gateway dies, its exchange goes on leading, and nobody can trade through Nasdaq's formats until that gateway is back. To change that is a design decision.
- A copy whose disk needs over 0.2 seconds for each sync may never catch up under full load (DESIGN.md).
- `nasdaq_day.py chance` fails now and then on a busy laptop, with the player about 15% late.
- The speed of the made-up whole day (`day/scenarios/busy-day.txt`) has to be measured before it goes into TESTS-AND-SPEED.md.

## Decision for the owner

`next` to `main`, once it is green.

## Rules that are easy to break

- The file from Nasdaq, its prices and anything computed from them never go into a commit.
- Say "speaks Nasdaq's published formats", never "certified", "compatible" or "connected to Nasdaq".
- Never weaken a test to make it pass. A run with a late player says nothing about the exchange.
