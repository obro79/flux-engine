# How this engine was built

**AI agents wrote nearly all of the code, the tests and the documents here, this page included.**
The student asked for all the parts to be built and chose the direction. The agents made the designs, wrote the code and reviewed it.

The commits carry the student's name because the agents worked on the student's laptop. That does not mean that the student wrote them.
Nothing here shows what the student can explain, and this page makes no claim about it.
What was asked and decided was said in a chat that is not in the repository, so a reader cannot check it.

The pace can be checked: 768 commits, 132 of them merges, from 7:56pm PT on December 23 to 4:23pm PT on December 27, 2026
(`git rev-list --count 469f0f8`, and the same with `--merges`. `git log` shows most times an hour later, because the laptop was at UTC-7, and some in UTC). That commit holds about 74,000 lines, 18,300 of them in `src/`.
A third of it was there after the first day (`371f7aa`: 238 commits, 25,000 lines). The snapshots, the many stocks, the gateway for Nasdaq's formats, the played days with their judges and the work on speed came after.
Nobody can check that much by reading it in that time. So the question is what else was done to find out where it was wrong.

## How the work was organised

```
 student: what to build
    │
    ▼
 one agent writes a part ───► another agent tries to break what the first one promises.
    ▲                            It leaves tests that fail, and plants bugs in a copy
    │                            to see if the tests notice
    └─── fixed, or written down as a limit ◄───┘
    │
    ▼
 all parts together ───► the tests run again
```

The reviewers were AI agents too, and so was the one that put the parts together. Nothing in the history shows that a person reviewed the code.

## What the reviewers found

Reviewers committed tests that failed, and the fixes came after. These commits are in this repository. `git show` prints each one
(`b3f99b4` has no parent here, so it prints the whole folder. Look at its `tests/attack_venue.py`):

| Commit | Part | What the reviewer left |
|---|---|---|
| `b3f99b4` | Exchange | Eight tests that failed |
| `34ed0c9`, `05ea54e` | The log and the engine | Eleven failing tests, and ten more from another reviewer |
| `e332803` | The log | After an imitated power cut, nothing started again |
| `6e4bd93` | Failure simulator | Six failing parts, after it had been repaired once |
| `cdc6fe8` | The log and the engine | A third review: ten tests that failed |
| `a1eebcd` | Two copies of one log | A returning copy could stop the service, and four planted bugs that no test noticed |
| `c71315f`, `dad6bdd` | Exchange as two copies | Five failing tests on the real programs, and three planted bugs that the simulator missed |
| `b0faabb` | Two copies of one log | A program that tries every order of events found a hole that hundreds of thousands of random runs had not |
| `3ec7d8f`, `bd6a3d1` | Nasdaq's formats | A second client, written from the documents alone, found six faults. Five of 18 more planted bugs had got past every test |
| `1edd9be` | Nasdaq's formats | One record in the log could stop the gateways of both machines for good (fixed in `15b1904`) |
| `b6281bc` | The judge of a day | Nine lies that it believed. From outside it still cannot see all of them, and now it says which (`9229f3c`) |
| `afa4e48` | Nasdaq's formats, two copies | A power cut could take the messages of the day from both gateways (fixed in `18f5cc6`) |

## Four bugs worth knowing

**Old records came back after a power cut.** A new log file could get the disk space of a deleted one, and then showed whole records from the deleted file.
Their checksums were right, because they had been good records once. Now a file is filled with zeros and saved before it gets its name ([design 2](DESIGN.md#2-a-file-is-whole-and-on-the-disk-before-it-has-a-name)).

**A program that had been replaced came back.** The rule was that the newest connection may trade (`cfcc123`). So when a hung program woke up and connected again,
it threw out its own replacement (`d8b61d1`). Now a replaced program stays out for good (`2f8c268`). One that hung before its first login still wins, and `src/venue.hpp` says so.

**An empty disk vouched for an old leader.** A machine with a new disk had forgotten that it once led. It confirmed the leader it had replaced, whose old prices then passed for good (`0d9bcf7`, fixed in `61e2bbe`).

**A fix made the simulator worse.** After it, one random number chose both the moment when a machine died and what its disk lost, so most combinations never came up (`b7e232f`).

## How it was made faster

For the open of 8,000 stocks an agent first looked where an order waits, then changed one thing at a time and ran the old and the new program in turns. Three changes stayed:
a connected socket for each price line (`e4b9d3b`), no emptying of the drive's cache where nothing is promised about a power cut (`a64c76a`), and less work for each order (`32a2120`).
Two ideas brought nothing and were dropped. One earlier change stayed although no gain could be measured: old files are deleted by another thread (`95a627c`).
What came out is in the [table of speeds](TESTS-AND-SPEED.md#speed), also that such a run is not accepted every time.

## What went wrong with working this way

- **Checks went stale.** The scripts that plant bugs look for a line of code. When it changes, the bug is no longer planted, or a test no longer notices it. That happened on the first day (`edb8753`) and again later (`7a2abf5`).
  In the recorded runs (`tests/*_bugs.txt`) every bug was noticed by some test. But the code has changed since. At `469f0f8`, 24 newer bugs had no recorded run, and neither had the 147 of the gateway.
- **Tests that failed only on a busy machine.** All agents shared one laptop, and several tests waited for a fixed time. Many commits since then make them wait for an event.
- **Agents broke each other's work.** One changed the shared memory layout (`f8f1519`) while another wrote a crash test that used it (`f717a1a`). `afff137` made the test build again.
- **The documents claimed too much.** Agents later checked the pages against the code, and what nobody could trace was taken out. That includes this page's own table of review counts,
  which said how many planted bugs the tests had missed at first. The reports behind it are not in this repository.
  On December 27 a review found it again: the table of speeds gave the typical wait at the open and left out that one order in a hundred waited over half a second, and this page still told of the first day only.
- **The last fixes were not reviewed.** What was changed after the last review of each part has been tested, but has had no review of its own.
- **Not everything was fixed.** The limits are in the [README](README.md#what-it-does-not-do) and under [known weak places](DESIGN.md#known-weak-places).
