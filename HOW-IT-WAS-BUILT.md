# How this engine was built

The student who owns this repository chose the goal and the direction, and made the decisions listed below.
AI agents wrote nearly all of the code, the tests and the documents, this page included.
The student is learning it by rewriting the core from memory, and only what is filled in here has been done:

> **[STUDENT, FILL IN]** Files I have rewritten from memory: \_\_\_\_\_\_\_\_
>
> **[STUDENT, FILL IN]** Since: \_\_\_\_\_\_\_\_

What the student decided: to turn down three other project ideas. To rebuild an existing market data project around a C++ engine,
aiming for throughput and recovery that a trading firm could rely on. To have no trading bots. To have all the parts built. And when to publish and merge.

The git history shows the pace: 260 commits, 45 of them merges, from 7:56pm PT on December 23 to 1:22pm PT on December 24, 2026.
Nobody reads that much code in that time. So the question is what was done to find out where it was wrong.

## How the work was organised

```
 student: goal, direction
    │
    ▼
 one agent writes a part ───► another agent gets the code and its promises, but not the talk behind them
    ▲                            │ tries to break each promise, and leaves tests that fail
    │                            │ plants bugs in a copy, to see if the tests notice
    └────── what it found ◄──────┘
    │ fixed, each time with a test that fails without the fix
    ▼
 one branch for all parts ───► the checks run again there ───► student: publish, merge
```

An agent's "done" counted for nothing by itself. But the reviewers were AI agents too, and so was the one that put the parts together.
A few fixes have no test that fails without them. One is the quicker sorting of connections in the exchange, which was only measured.

## What the reviews found

| Part | Rounds of review | Broke a promise | Other real bugs | Smaller things | Bugs planted by reviewers | Not noticed by the tests |
|---|---|---|---|---|---|---|
| Market data engine | 4 | 27 | 25 | 35 | 153 | 53 |
| Exchange | 3 | 7 | 6 | 10 | 54 | 11 |
| Two copies of one log (the pair) | 3 | 4 | 10 | 14 | 20 | 16 |
| Failure simulator | 3 | 9 | 6 | 12 | 111 | 67 |
| Break-it page | 3 | 7 | 14 | 12 | 46 | 29 |
| Exchange on two machines | 1 | 2 | 2 | 7 | 24 | 9 |
| **All** | **17** | **56** | **63** | **90** | **408** | **185** |

**How this was counted.** Commits: `git rev-list --count 69cadd1..ab22e70`, and the same with `--merges`. The rest was added up from 23 review reports.
They are not in this repository. Their failing tests are in its history, for example `dbcb17a`, `a2172b9` and `43d6f61`.
The reviewer chose the column, and had shown every finding in the first two with a run. A promise can be one made by a test or a document.
Two reviewers sometimes found the same thing, and then it counts twice. Planted bugs are from the 14 reports that gave both numbers.
Not every one of the 185 is a hole: some change nothing that matters, and some reviewers ran only the nearest tests.

## Four bugs worth knowing

**A takeover had to be a new session.** Both machines apply the same orders in the same order, so the design said that a price follower could go on after a takeover as if nothing had happened.
But the follower judges the age of a price by the sender's clock, and the new machine has a different clock. Old prices could have passed for good ones. Now the new machine starts a new session, and the follower compares clocks again.

**Old records came back after a power cut.** A new log file could get the disk space of a deleted one, and after an imitated power cut it showed whole records from the deleted file.
Their checksums were right, because they had been good records once. In the reviewer's test 8 of 8 copies of the disk failed to start again. Now a file is filled with zeros and saved before it gets its name, so every file is written twice.

**The simulator tried less than it seemed to.** One random number chose both the moment when a machine died and what its disk lost, so most combinations never came up, although every run looked random.
One planted bug took 9,376 runs to find (the middle of 9 tries). With a separate number for each question the middle was 341.

**A fix that could make a follower deaf.** After a power cut the exchange gave old change numbers to new changes, and followers kept wrong prices. The fix gave each start its own session name, and a follower kept a list of old names to ignore.
A late packet could put the live session on that list, and then the follower ignored the exchange for good. The simulator showed it. The list is gone.

## What went wrong with working this way

- **Tests that failed only on a busy machine.** All agents shared one laptop. A flood test failed in 6 of 11 tries, and in 1 of 3 with the older code. On a quieter machine all 10 tries passed. Several tests now wait for an event and not for a fixed time.
- **Agents broke each other's build.** One moved a field in `shared.hpp`. A test that another had written no longer compiled, and `make check` failed for everyone who started from that commit, until `0a9b520`.
- **Numbers that did not repeat.** The exchange was first reported at 2.1 million commands a second. A second measurement gave 1.6 million.
- **Claims that were false until somebody checked.** One check of the README and the design notes found 16 that were wrong or said too much. A report said that every planted bug was caught. A reviewer then planted 38, and 14 got through.
- **Checks go stale.** `tests/safe_bugs.py` lists 41 planted bugs. On December 24, after a late change to the code, one of them no longer compiled. Another, the follower that keeps the old machine's clock, was no longer noticed.
- **The last fixes were not reviewed.** What was changed after the last round for each part has been tested, but has had no review of its own.

## What I would do differently

> **[STUDENT, FILL IN]** \_\_\_\_\_\_\_\_
