# How this engine was built

AI agents wrote the code, the tests and the documents in `engine/`, this page included.
The commits carry the student's name because the agents worked on the student's laptop. It does not mean that the student wrote them.

This page does not claim that the student can explain the code. A line below that is still blank has not been done:

> **[STUDENT, FILL IN]** Files I have rewritten from memory: \_\_\_\_\_\_\_\_
>
> **[STUDENT, FILL IN]** Since: \_\_\_\_\_\_\_\_

What the student decided: to rebuild an existing market data project in C++, with speed and recovery as the aim.
To say yes when the agents proposed the other parts (the exchange, the pair, the simulator and the break-it page). And when to publish and merge.
The agents made the designs and chose what to test. All this was said in a chat that is not in the repository, so a reader can not check it.

The pace can be checked: 260 commits, 45 of them merges, from 7:56pm PT on December 23 to 1:22pm PT on December 24, 2026. They added about 23,000 lines, 7,100 of them in `src/`.
Nobody can check that much by reading in that time. So the question is what else was done to find out where it was wrong.

## How the work was organised

```
 student: the aim
    │
    ▼
 one agent writes a part ───► another agent gets the code and the writer's own report
    ▲                            │ tries to break what the report promises, and leaves tests that fail
    │                            │ often plants bugs in a copy, to see if the tests notice
    └────── what it found ◄──────┘
    │ fixed, or written down as a limit
    ▼
 one branch for all parts ───► tests run again there ───► student: publish, merge
```

The reviewers were AI agents too, and so was the one that put the parts together. Nothing in the chat or in the history shows that a person reviewed the code.

Most fixes came with a test, but not all. The quicker sorting of connections in the exchange was only measured.
And not everything was fixed. For example, a trader's program that hangs before its first login still wins when it wakes up, although another has replaced it (`src/venue.hpp` says so).

## What the reviews found

| Part | Review reports | Broke a promise | Other real bugs | Smaller things | Bugs planted by reviewers | Not noticed by the tests |
|---|---|---|---|---|---|---|
| Market data engine | 9 | 27 | 25 | 35 | 153 | 53 |
| Exchange | 3 | 7 | 6 | 10 | 54 | 11 |
| Two copies of one log (the pair) | 3 | 4 | 10 | 14 | 20 | 16 |
| Failure simulator | 3 | 9 | 6 | 12 | 111 | 67 |
| Break-it page | 3 | 7 | 14 | 12 | 46 | 29 |
| Exchange on two machines | 2 | 2 | 2 | 7 | 36 | 15 |
| **All** | **23** | **56** | **63** | **90** | **420** | **191** |

**How this was counted.** Commits: `git rev-list --count 69cadd1..ab22e70`, and the same with `--merges`. Lines: `git diff --shortstat 69cadd1 ab22e70 -- engine`.
The table was added up from the 23 reports. They are not in this repository, so the table can not be checked from here. Some of their failing tests are in its history, for example in `dbcb17a`, `a2172b9` and `43d6f61`.

- The reviewer chose the column. Every finding in the first two was marked as shown with a run. A promise can be one made by a test or a document.
- Two reviewers sometimes found the same thing, and then it counts twice.
- Planted bugs are from the 15 reports that gave both numbers. 17 of the simulator's 111 were planted in the exchange, to see if the simulator finds them.
- Not every one of the 191 is a hole: some change nothing that matters, and some reviewers ran only the nearest tests.

## Four bugs worth knowing

**A takeover had to be a new session.** Both machines apply the same orders in the same order, so the design said that a price follower could go on after a takeover as if nothing had happened.
But the follower judges the age of a price by the sender's clock, and the new machine has a different clock. Old prices could have passed for good ones. Now the new machine starts a new session, and the follower compares clocks again.

**Old records came back after a power cut.** A new log file could get the disk space of a deleted one, and after an imitated power cut it showed whole records from the deleted file.
Their checksums were right, because they had been good records once. In the reviewer's test, where old files were deleted while everything ran, 8 of 8 copies of the disk failed to start again. Now a file is filled with zeros and saved before it gets its name, so every file is written twice.

**A fix made the simulator worse.** After it, one random number chose both the moment when a machine died and what its disk lost, so most combinations never came up.
One planted bug took 9,376 runs to find (the middle of 9 tries). Before the fix it was 285. With a separate number for each question it was 341.

**A fix that could make a follower deaf.** After a power cut the exchange gave old change numbers to new changes, and followers kept wrong prices. The first fix gave each start its own session name, and a follower remembered old names to ignore.
A late packet could make it ignore the live session for good. The simulator showed it before that version was committed, so the history does not have it. `DESIGN.md` lists it as tried and rejected.

## What went wrong with working this way

- **Tests that failed only on a busy machine.** All agents shared one laptop. A flood test failed in 6 of 11 tries, and in 1 of 3 with the older code. On a less busy machine all 10 tries passed, 5 with each. Several tests now wait for an event and not for a fixed time.
- **Agents broke each other's build.** One moved a field in `shared.hpp` (`2a460d5`) while another wrote a test that used it (`8544437`). After the merge `make check` failed for everyone who started from there, until `0a9b520`.
- **Numbers that did not repeat.** The exchange was first reported at 2.1 million commands a second. A second measurement gave 1.6 million.
- **Claims that were false until somebody checked.** One check of the README and the design notes found 16 that were wrong or said too much. A report said that every planted bug was caught. A reviewer then planted 38, and 14 got through.
- **Checks go stale.** `tests/safe_bugs.py` lists 41 planted bugs. Since the merge `3e906a0` one of them does not compile, so a full run stops there and the 15 after it are not tried.
  Since `ab22e70` another is no longer noticed in 5,000 runs of each part: the follower that keeps the old machine's clock, which is the first bug above. Before that commit it was found in run 2,726. Both were still so in the afternoon of December 24.
- **The last fixes were not reviewed.** What was changed after the last review of each part has been tested, but has had no review of its own.

## What I would do differently

> **[STUDENT, FILL IN]** \_\_\_\_\_\_\_\_
