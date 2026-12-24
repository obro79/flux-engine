#!/usr/bin/env python3
"""Breaks the simulator in one place at a time and checks that tests/sim_self.cpp
notices. Run from engine/: python3 tests/sim_planted.py

Works on a copy, never on your files. A line that is no longer in the source is
reported, so this list cannot go stale quietly."""
import concurrent.futures, os, pathlib, shutil, subprocess, sys, tempfile

SIM, FAULTS, SEARCH = "sim.hpp", "sim_faults.hpp", "sim_search.hpp"
BUGS = [
    # The sixteen that the first self-test let through.
    ("a freeze in the middle of work does nothing", SIM, "cur_ = std::max(cur_, f.until);", ""),
    ("a lost machine keeps its clock", SIM, "      new_clock(m, id, when);\n", ""),
    ("waiting messages survive a death", SIM, "    m.inbox.clear();\n", ""),
    ("messages wait for a dead machine", SIM, "if (!m.node || m.inbox.size() >= kInbox)", "if (!m.node) return push(t_ + kMs, Arrive, e.who, e.index);\n        if (m.inbox.size() >= kInbox)"),
    ("drift never ends", SIM, "e.what == Begin ? f.amount : 0", "f.amount"),
    ("faults run past the active time", FAULTS, "std::min(plan.active, f.at + 100 * kUs + i64(below(u64(most))))", "f.at + 100 * kUs + i64(below(u64(most)))"),
    ("nobody stays dead", FAULTS, "< plan.stays_dead)", "< 0)"),
    ("the damaged end is not cut off", SIM, "if (m.mend) m.disk", "if (false) m.disk"),
    ("no fault aims at a flush", FAULTS, "luck / 16 % 4 == 0", "false"),
    ("holes are all or nothing", FAULTS, "mix(luck, 3, i / 512)", "mix(luck, 3)"),
    ("a flush takes no time", SIM, "    cur_ += 50 * kUs;\n", ""),
    ("faults do not follow each other", FAULTS, "same_machine = roll < 2", "same_machine = false"),
    ("shrink only drops one at a time", SEARCH, "out.shortest && size < int(out.faults.size())", "false && size < 1"),
    ("shortest is claimed after giving up", SEARCH, "        out.shortest = false;\n", ""),
    ("shrink takes any failure", SEARCH, ".failure == failure; };", ".failure != \"\"; };"),
    ("faults are not made shorter", SEARCH, "tries < 12", "tries < 0"),
    # What the attacker found, and what was fixed with it.
    ("only the first 7 calls can be the last", FAULTS, "return size ? size + u32(mix(luck) % size) : 0;", "return u32(luck % 8);"),
    ("nothing dies while starting", SIM, "      m.armed = e.index;\n", "      if (!m.node) return;\n      m.armed = e.index;\n"),
    ("a kill for good waits for ever", SIM, "push(f.until == kNever ? t_ + 100 * kMs : std::max(t_, f.until), End", "if (f.until != kNever) push(std::max(t_, f.until), End"),
    ("a waiting fault blocks the next", SIM, "if (m.armed != kNone) strike(e.who);", "if (m.armed != kNone) return;"),
    ("a busy machine dodges its end", SIM, "e.at = until, plan(e);", "e.at = until, e.order = order_++, plan(e);"),
    ("a second kill shortens the first", SIM, "m.up_at = std::max(m.up_at, f.until);", "m.up_at = f.until;"),
    ("wake() comes early", SIM, "      if (local(m, t_) < m.wake) return;", "      "),
    ("power loss while down is skipped", SIM, "    if (lost) {", "    if (lost && was_up) {"),
    ("the story goes back in time", SEARCH, "  std::stable_sort(", "  if (false) std::stable_sort("),
    ("shortest without a failure", SEARCH, "  if (!fails(all)) return out;\n", "  fails(all);\n"),
    ("shrink runs once", SEARCH, "out.tries++, run_twice(", "out.tries++, run_once("),
    ("--seed runs once", SEARCH, "run_twice(s, *o.seed, faults, true, &trace)", "run_once(s, *o.seed, faults, &trace)"),
    ("nothing is run twice", SEARCH, "seed % 64 == 0", "false"),
    ("seed 0 cannot fail", SEARCH, "if (!p.failure.empty() && p.failed_seed", "if (p.failed_seed && p.failed_seed"),
    ("no threads is a pass", SEARCH, "if (!runs || threads < 1)", "if (!runs)"),
    ("no runs is a pass", SEARCH, "if (!runs || threads < 1)", "if (threads < 1)"),
    # One or two for each promise in the comment at the top of sim.hpp.
    ("a killed program loses its storage", SIM, "    m.life++;\n    m.busy = when;", "    m.disk.clear(), m.flushed = 0;\n    m.life++;\n    m.busy = when;"),
    ("flushed data is lost too", FAULTS, "size_t loose = disk.size() - flushed;", "flushed = 0;\n  size_t loose = disk.size();"),
    ("nothing is ever lost with a machine", FAULTS, "switch (mix(luck) % 4)", "switch (1)"),
    ("a fault needs no message to match its way", FAULTS, "link(from, to) ||", "link(from, to) || link(to, from) ||"),
    ("a cable is only cut one way", FAULTS, "what == Split && link(to, from)", "false"),
    ("links do not keep their order", SIM, "at = std::max(at, last_[self_ * m_.size() + to] + 1), last_", "last_"),
    ("slow machines are not slow", SIM, "cost += faults_[i].amount, ", ""),
    ("a frozen machine goes on", SIM, "m.busy = std::max(t_, f.until);", ""),
    ("everyone agrees on the time", SIM, "kSec + i64(mix(seed_, id, 0xC10C + m.life) % u64(1'000'000 * kSec))", "when"),
    ("faults do not strike together", FAULTS, "same_moment = roll == 2", "same_moment = false"),
    ("anyone may be killed", FAULTS, "    while (f.what >= Kill && !(plan.mortal >> f.a & 1));", "    while (false);"),
]


def attempt(bug, work):
    name, file, old, new = bug
    here = work / str(BUGS.index(bug))
    shutil.copytree("src", here / "src")
    path = here / "src" / file
    text = path.read_text()
    if text.count(old) != 1:
        return name, f"NOT PLANTED, its line is there {text.count(old)} times"
    path.write_text(text.replace(old, new))
    build = subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-pthread", "-O1", "-w", f"-I{here}/src", "tests/sim_self.cpp", "-o", here / "self"], capture_output=True, text=True)
    if build.returncode:
        return name, "DOES NOT COMPILE\n" + build.stderr[:600]
    try:
        run = subprocess.run([here / "self"], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return name, "caught, it never ends"
    finally:
        shutil.rmtree(here)
    said = (run.stderr.strip().splitlines() or ["?"])[0]
    return name, "caught: " + said if run.returncode else "NOT CAUGHT"


with tempfile.TemporaryDirectory(prefix="sim_planted") as work, concurrent.futures.ThreadPoolExecutor(4) as pool:
    results = list(pool.map(lambda b: attempt(b, pathlib.Path(work)), BUGS))
for name, what in results:
    print(f"{name:42} {what}")
bad = sum(not what.startswith("caught") for _, what in results)
print(f"{len(BUGS) - bad} of {len(BUGS)} planted bugs caught")
sys.exit(bad != 0)
