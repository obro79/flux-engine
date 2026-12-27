#!/usr/bin/env python3
"""Breaks the simulator in one place at a time and checks that tests/sim_self.cpp
notices. Run from the top folder: python3 tests/sim_planted.py [WORD, to try only the names with it]

First the code as it is has to pass. Otherwise every break would seem noticed.
Works on copies, never on your files. A line that is no longer in the source is
reported, so this list cannot go stale quietly."""

import concurrent.futures
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

# "file: what breaks", then the text that is taken out and what is put in its place.
PLANTS = r"""
sim.hpp: a freeze in the middle of work does nothing
-clock = f.until, hit_
+hit_
sim.hpp: a lost machine keeps its clock
-      new_clock(m, id, time());
+
sim.hpp: waiting messages survive a death
-    m.inbox.clear();
+
sim.hpp: messages wait for a dead machine
-if (!m.node || m.inbox.size() >= kInbox) return
+if (!m.node) return push(t_ + kMs, Arrive, e.who, e.index);
+        if (m.inbox.size() >= kInbox) return
sim.hpp: drift never ends
-, push(f.until, NewSpeed, f.a);
+;
sim_faults.hpp: faults run past the active time
-std::min(plan.active, at + 100 * kUs + i64(below(u64(most) + 1)));
+at + 100 * kUs + i64(below(u64(most) + 1));
sim_faults.hpp: nobody stays dead
-< plan.stays_dead)
+< 0)
sim.hpp: the damaged end is not cut off
-if (m.mend) m.disk
+if (false) m.disk
sim_faults.hpp: no fault aims at a flush
-mix(luck, AtFlush) % 4 == 0
+false
sim_faults.hpp: holes are all or nothing
-mix(f.luck, WhichSectors, i / 512)
+mix(f.luck, WhichSectors)
sim.hpp: a flush takes no time
-    cur_ += 50 * kUs;
+
sim_faults.hpp: faults do not follow each other
-same_machine = roll < 2
+same_machine = false
sim_search.hpp: shrink only drops one at a time
-out.shortest && size < int(out.faults.size())
+false && size < 1
sim_search.hpp: shortest is claimed after giving up
-        out.shortest = false;
+
sim_search.hpp: shrink takes any failure
-.failure == failure; };
+.failure != ""; };
sim_search.hpp: faults are not made shorter
-tries < 12
+tries < 0

sim_faults.hpp: only the first 7 calls can be the last
-size + u32(which % size)
+u32(which % 8)
sim.hpp: nothing dies while starting
-      m.armed = e.index;
+      if (!m.node) return;
+      m.armed = e.index;
sim.hpp: a kill for good waits for ever
-      push(f.until == kNever ?
+      if (f.until != kNever) push(false ?
sim.hpp: a waiting fault blocks the next
-if (m.armed != kNone) strike(e.who);
+if (m.armed != kNone) return;
sim.hpp: a busy machine dodges its end
-e.at = until, plan(e);
+e.at = until, e.order = order_++, plan(e);
sim.hpp: a second kill shortens the first
-m.up_at = std::max(m.up_at, when);
+m.up_at = when;
sim.hpp: wake() comes early
-      if (local(m, t_) < m.wake) return;
+
sim.hpp: power loss while down is skipped
-    if (lost) {
+    if (lost && was_up) {
sim_search.hpp: the story goes back in time
-  std::stable_sort(
+  if (false) std::stable_sort(
sim_search.hpp: shortest without a failure
-  if (!fails(all)) return out;
+  fails(all);
sim_search.hpp: shrink runs once
-out.tries++, run_twice(
+out.tries++, run_once(
sim_search.hpp: --seed runs once
-run_twice(s, *o.seed, faults, true, &trace)
+run_once(s, *o.seed, faults, &trace)
sim_search.hpp: nothing is run twice
-seed % 64 == 0
+false
sim_search.hpp: seed 0 cannot fail
-if (!p.failure.empty() && p.failed_seed
+if (p.failed_seed && p.failed_seed
sim_search.hpp: no threads is a pass
-if (!runs || threads < 1)
+if (!runs)
sim_search.hpp: no runs is a pass
-if (!runs || threads < 1)
+if (threads < 1)

sim.hpp: a killed program loses its storage
-    m.life++;
-    m.busy = time();
+    m.disk.clear(), m.flushed = 0;
+    m.life++;
+    m.busy = time();
sim_faults.hpp: flushed data is lost too
-size_t loose = disk.size() - flushed;
+flushed = 0;
+  size_t loose = disk.size();
sim_faults.hpp: nothing is ever lost with a machine
-if (!loose || f.left == Everything) return;
+return;
sim_faults.hpp: a fault does not care which way a message goes
-link(from, to) ||
+link(from, to) || link(to, from) ||
sim_faults.hpp: a cable is only cut one way
-what == Split && link(to, from)
+false
sim.hpp: links do not keep their order
-at = std::max(at, last_[self_ * m_.size() + to] + 1), last_
+last_
sim.hpp: slow machines are not slow
-cost += faults_[i].amount, hit_
+hit_
sim.hpp: a frozen machine goes on
-    freeze(id, m.node ? m.busy = t_ : m.up_at);  // If it is down, it starts when the freeze is over.
+    m.armed = kNone;
sim.hpp: everyone agrees on the time
-kSec + i64(mix(seed_, id, 0xC10C + m.life) % u64(1'000'000 * kSec))
+when
sim_faults.hpp: faults do not strike together
-same_moment = roll == 2
+same_moment = false
sim_faults.hpp: anyone may be killed
-what == Lie || what == Rot ? liar : plan.mortal & some;
+what == Lie || what == Rot ? liar : some;

sim_faults.hpp: the place of death decides what is lost
-mix(luck, WhatIsLeft)
+mix(luck, WhichCall)
sim_faults.hpp: the place of death decides where the cut is
-mix(f.luck, WhereCut)
+mix(f.luck, WhichCall)
sim_faults.hpp: the length of the work decides the place in it
-some_calls(mix(luck, HowLong), mix(luck, WhichCall))
+some_calls(mix(luck, HowLong), mix(luck, HowLong))
sim_faults.hpp: a machine lost at a flush always loses it all
-Left(mix(luck, WhatIsLeft) % 4)
+Left(at_flush ? 0 : mix(luck, WhatIsLeft) % 4)
sim_faults.hpp: what is cut tells what has holes
-mix(f.luck, WhichSectors, i / 512) & 1
+mix(f.luck, WhereCut) >> (i / 512) & 1
sim.hpp: a fault's luck does not change which messages it hits
-u64 mine = mix(luck, f.luck);
+u64 mine = mix(luck);
sim.hpp: leaving out a fault rerolls the others
-u64 mine = mix(luck, f.luck);
+u64 mine = mix(luck, i, f.luck);
sim.hpp: traffic on one link rerolls another
-u64 nth = sent_[self_ * m_.size() + to]++;
+u64 nth = sent_[0]++;
sim.hpp: a freeze can strike after its end
-if (f.until > clock) note
+note
sim.hpp: a node that throws is a pass
-      check(false, "a node threw: " + std::string(e.what()));
+
sim.hpp: a node that never settles is a pass
-if (++counts_.events > most_events) return
+if (++counts_.events > ~0ull) return
sim.hpp: what survives a loss is not on the disk
-      m.flushed = m.disk.size();
-      if (!m.disk.starts_with
+      if (!m.disk.starts_with
sim.hpp: a repeated message arrives with the first
-at + i64(mix(luck) % u64(20 * kMs))
+at + 1
sim_faults.hpp: a seed never cuts a whole cable
-below(3) == 0
+below(3) == 9
sim.hpp: nobody gets a last look
-      if (before_loss) before_loss(id);
+
sim.hpp: the last look comes too late
-      if (before_loss) before_loss(id);
-      const std::string promised = m.told > m.flushed ? m.disk.substr(0, m.told) : "";
-      lose_unflushed(m.disk, m.flushed, f);
+      const std::string promised = m.told > m.flushed ? m.disk.substr(0, m.told) : "";
+      lose_unflushed(m.disk, m.flushed, f);
+      if (before_loss) before_loss(id);
sim.hpp: death comes just after an append
-    call();
-    if (u32 i = suffers(Full, self_, cur_); i != kNone) {
+    m_[self_].disk += record, call(), m_[self_].disk.resize(m_[self_].disk.size() - record.size());
+    if (u32 i = suffers(Full, self_, cur_); i != kNone) {
sim.hpp: death comes just after a flush
-    call(true);
-    cur_ += 50 * kUs;
+    cur_ += 50 * kUs;
+    m_[self_].flushed = m_[self_].disk.size();
+    call(true);
sim.hpp: a send is not a place to die
-    call();
-    if (to >=
+    if (to >=
sim.hpp: drift does not move an alarm that is set
-        return plan_wake(e.who);
+        return;
sim.hpp: the end of one drift ends another
-if (faults_[i].what == Drift && faults_[i].touches
+if (faults_[i].what == Drift && faults_[i].at == t_ && faults_[i].touches
sim.hpp: a lost machine's clock stops drifting
-    m.clock_true = when;
+    m.clock_true = when, m.ppm = 0;
sim.hpp: messages die with their sender
-if (!m.node || m.inbox.size()
+if (!m.node || !m_[pool_[e.index].from].node || m.inbox.size()
sim.hpp: messages are altered
-pool_[i].text = text;
+pool_[i].text = text, pool_[i].text[0] ^= order_ % 100 == 0;
sim.hpp: the wrong sender is named
-pool_[i].from = self_;
+pool_[i].from = 1;
sim.hpp: a queue never fills up
-kInbox = 4096
+kInbox = 1 << 20
sim.hpp: the true time stands still while a node works
-self_ == kNone ? t_ : cur_
+t_
sim.hpp: a failed story goes on
-if (!trace_ || !failure_.empty()) return;
+if (!trace_) return;
sim.hpp: a node that does not exist is ignored
-return check(false, "sent to a node that does not exist");
+return;
sim.hpp: a fault for a node that does not exist is ignored
-throw std::logic_error("a fault names a node that was never added")
+f.a = 0, f.b = 1
sim.hpp: a restart does not get everything it stored
-image = m.disk]
+image = m.disk.substr(0, m.flushed)]
sim.hpp: a new life does not count
-m.life++, m.lives++;
+m.life++;
sim.hpp: faults that changed nothing are counted
-      if (f.what >= Kill || !f.touches(self_, to, cur_)) continue;
+      if (f.what >= Kill) continue;
+      hit_[i] = true;
+      if (!f.touches(self_, to, cur_)) continue;
sim_faults.hpp: too many faults
-below(u64(plan.most) + 1); more
+below(u64(plan.most) + 1) + 1; more
sim_faults.hpp: a fault of a kind that was ruled out
-while (!(kinds >> what & 1));
+while (false);
sim_faults.hpp: every run uses every kind
-plan.kinds & u32(below(1u << kTroubles));
-  if (below(2)) kinds &= u32(below(1u << kTroubles));
+plan.kinds;
sim_faults.hpp: short faults are rare
-plan.longest >> below(15)
+plan.longest
sim_faults.hpp: very short faults divide by zero
-i64(below(u64(most) + 1))
+i64(below(u64(most)))
sim_faults.hpp: clocks only run fast
-i64(below(2 * u64(plan.max_drift) + 1)) - plan.max_drift
+i64(below(u64(plan.max_drift) + 1))
sim_faults.hpp: early places are rare
-u32 size = (1u << how_long % 8) / 2;
+u32 size = how_long % 128;
sim_faults.hpp: two machines may stay dead
-until = kNever, lost_one = true
+until = kNever
sim_search.hpp: a number may have a tail
- && stopped == end
+
sim_search.hpp: a number may be too big
- && v <= 1'000'000'000'000'000'000
+
sim_search.hpp: a run of nothing is a pass
-  sim.check(sim.counts().events, "nothing happened in this run");
+
sim_search.hpp: the search stops early
-(seed = next++) < first + runs &&
+(seed = next++) < first + runs / 2 &&
sim_search.hpp: any failing seed will do
-p.failed_seed == bad.load()
+p.failed_seed != first
sim_search.hpp: a fault is printed one call off
-std::to_string(f.calls_later + 1)
+std::to_string(f.calls_later)
sim_search.hpp: a crash does not name its seed
-    (void)!write(2, b, 49);
+
sim.hpp: a freeze is taken back by the next fault
-      if (m.busy > t_) return put_off(e, m.busy);  // That was a freeze. It lasts until its end.
+
sim.hpp: a freeze while it is down is forgotten
-m.node ? m.busy = t_ : m.up_at);
+m.busy = t_);
sim.hpp: work that never ends is not noticed
-if (++calls_ > most_events)
+if (false)
sim.hpp: "flush 3" means flush 1
-(f.at_flush && !flushing) || m.calls_left-- > 0
+(f.at_flush && !flushing) || (!f.at_flush && m.calls_left-- > 0)
sim.hpp: mending counts as flushing
-m.flushed = std::min(m.flushed, m.disk.size());
+m.flushed = m.disk.size();
sim.hpp: the digest ignores what was stored
-    digest_ = mix(digest_, crc32(record.data(), record.size()));
+
sim.hpp: the digest ignores when
-    digest_ = mix(digest_, u64(t_), id);
+    digest_ = mix(digest_, id);
sim.hpp: a busy machine's clock goes back when a drift begins
-i64 from = std::max(t_, m.busy);
+i64 from = t_;
sim_faults.hpp: holes are 64 bytes
-mix(f.luck, WhichSectors, i / 512)
+mix(f.luck, WhichSectors, i / 64)
sim_faults.hpp: delays are always tiny
-amount = kMs + i64(below(500)) * kMs;
+amount = kMs;
sim_faults.hpp: all faults share one luck
-mix(seed, 0x10C4, n++)
+mix(seed, 0x10C4)
sim_search.hpp: faults chosen by hand are ignored
-s.aim ? s.aim(seed) :
+
sim_search.hpp: two ways to fail count as one run
-one.digest != two.digest || one.failure != two.failure
+one.digest != two.digest
sim_search.hpp: the story goes on after it failed
-last.find("FAILED") != last.npos
+false
sim_search.hpp: a crash with no stack left says nothing
-    lend_stack();
+
sim_search.hpp: --seed does not tell the story
-for (auto line : lines_by_time(trace)) printf(
+if (false) for (auto line : lines_by_time(trace)) printf(

sim_faults.hpp: an altered message is only ever cut short
-if (mix(luck, HowAltered) % 4 == 0)
+if (true)
sim_faults.hpp: an altered message is never cut short
-if (mix(luck, HowAltered) % 4 == 0)
+if (false)
sim_faults.hpp: never more than one wrong bit
-mix(luck, HowAltered, 1) % 3; more
+0; more
sim_faults.hpp: only the first bytes are ever altered
-first = mix(luck, WhichBits) % bits
+first = mix(luck, WhichBits) % 8
sim_faults.hpp: what was never safe goes bad too
-(flushed + 511) / 512, near
+(disk.size() + 511) / 512, near
sim_faults.hpp: only the end of a disk goes bad
-? sectors : std::min<size_t>(sectors, 4)
+? std::min<size_t>(sectors, 4) : std::min<size_t>(sectors, 4)
sim_faults.hpp: a bad place is always zeros
-how == 1 ? '\0' :
+true ? '\0' :
sim_faults.hpp: nothing shows a lie or a bad sector
-const bool now_seen = (before == Lie || before == Rot) && plan.kinds >> reveals & 1;
+const bool now_seen = false;
sim_faults.hpp: a lie is shown by a fault that was ruled out
-(before == Lie || before == Rot) && plan.kinds >> reveals & 1
+(before == Lie || before == Rot)
sim_faults.hpp: everybody gets a disk that lies
-u32 kinds = kEverything & ~kBrokenWord;
+u32 kinds = kEverything;
sim_faults.hpp: clocks only jump ahead
-(below(2) ? 1 : -1)
+1
sim_faults.hpp: any disk may lie
-what == Lie || what == Rot ? liar :
+what == Lie || what == Rot ? liars :
sim_faults.hpp: anybody may run wild
-what == Wild ? plan.wild & some :
+what == Wild ? some :
sim.hpp: an altered message arrives as it was
-put(odd ? other : text)
+put(text)
sim.hpp: what the other end drops arrives all the same
-if (!noticed) push(
+push(
sim.hpp: only the message is altered, never its checksum
-pack ? pack(self_, to, text) : std::string(text) : other, mine)
+std::string(text) : other, mine), other = pack ? pack(self_, to, other) : other
sim.hpp: both copies of a repeated message are altered
-% u64(20 * kMs)), Arrive, to, put(text));
+% u64(20 * kMs)), Arrive, to, put(odd ? other : text));
sim.hpp: a repeat does not save an altered message
-(noticed && !twice)
+noticed
sim.hpp: a disk that lies keeps it all
-i != kNone) return void(m.liar = i);
+i != kNone) m.liar = i;
sim.hpp: a lie takes from a killed program too
-    end(id);
-    if (lost) {
+    end(id);
+    if (!lost && m.told > m.flushed) m.disk.resize(m.flushed);
+    if (lost) {
sim.hpp: nobody can tell that the disk lied
-    m.told = m.disk.size();
-    if (u32 i = suffers(Lie, self_, cur_); i != kNone) return void(m.liar = i);
-    m.flushed = m.told;
+    if (u32 i = suffers(Lie, self_, cur_); i != kNone) return void(m.liar = i);
+    m.flushed = m.told = m.disk.size();
sim.hpp: a lie counts though nothing was lost
-return void(m.liar = i);
+return void((m.liar = i, hit_[i] = true));
sim.hpp: an old promise is kept for ever
-        m.told = m.flushed;
+
sim.hpp: a disk never goes bad
-      if (f.what == Rot) push(f.at, Spoil, f.a, i);
+
sim.hpp: a full disk takes a whole record
-WhereFull, m_[self_].disk.size()) % record.size());
+WhereFull, m_[self_].disk.size()) % record.size() + record.size());
sim.hpp: a full disk takes nothing at all
-if (!record.empty()) m_[self_].disk +=
+if (false) m_[self_].disk +=
sim.hpp: a flush never finds the disk full
-i != kNone && m.flushed < m.disk.size()) full(i);
+i != kNone && false) full(i);
sim.hpp: a flush with nothing to do finds the disk full
-i != kNone && m.flushed < m.disk.size()) full(i);
+i != kNone) full(i);
sim.hpp: nobody starts a program again that had no room
-      start_again(id, time() + 100 * kMs);
+
sim.hpp: a jump leaves the alarm where it was
-    note("clock jumps", id);
-    plan_wake(id);
+    note("clock jumps", id);
sim.hpp: a jump never comes in the middle of work
-    if (f.what == Jump) return jump(self_, cur_);
+    if (f.what == Jump) return;
sim.hpp: a jump takes time
-return jump(self_, cur_);
+return cur_ += 50 * kMs, jump(self_, cur_);
sim.hpp: a program runs wild for ever
-faults_[i].a == id && t >= faults_[i].at && t < faults_[i].until) return i;
+faults_[i].a == id && t >= faults_[i].at && (what == Wild || t < faults_[i].until)) return i;
"""


def read_plants():
    for block in PLANTS.strip().replace("\n\n", "\n").split("\nsim"):
        head, *lines = ("sim" + block.removeprefix("sim")).split("\n")
        file, name = head.split(": ", 1)
        old = "\n".join(line[1:] for line in lines if line[0] == "-")
        new = "\n".join(line[1:] for line in lines if line[0] == "+")
        yield name, file, old, new


def attempt(plant, work, patience):
    """Builds and runs the self-test with one plant. None if it passed, or else what it said."""
    name, file, old, new = plant
    with tempfile.TemporaryDirectory(dir=work) as here:
        shutil.copytree("src", here + "/src")
        path = pathlib.Path(here, "src", file)
        text = path.read_text()
        if text.count(old) != 1 and name:
            return f"NOT PLANTED, its line is there {text.count(old)} times"
        path.write_text(text.replace(old, new) if name else text)
        build = [os.environ.get("CXX", "c++"), "-std=c++20", "-pthread", "-O1", "-w", f"-I{here}/src"]
        built = subprocess.run([*build, "tests/sim_self.cpp", "-o", here + "/self"], capture_output=True, text=True)
        if built.returncode:
            return "DOES NOT COMPILE\n" + built.stderr[:600]
        try:
            run = subprocess.run([here + "/self"], capture_output=True, text=True, timeout=patience)
        except subprocess.TimeoutExpired:
            return f"NO ANSWER in {patience:.0f} s"  # Not a catch: the machine may just be busy.
        if run.returncode:
            return "caught: " + (run.stderr.strip().splitlines() or ["?"])[0]


def main():
    word = " ".join(sys.argv[1:])
    plants = [p for p in read_plants() if word in p[0]]
    with tempfile.TemporaryDirectory(prefix="sim_planted") as work:
        began = time.monotonic()
        if said := attempt(("", "sim.hpp", "", ""), work, 600):
            why = said.removeprefix("caught: ")
            sys.exit(f"the self-test fails with nothing planted, so nothing can be learned: {why}")
        patience = 60 + 20 * (time.monotonic() - began)
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            said = list(pool.map(lambda p: attempt(p, work, patience) or "NOT CAUGHT", plants))
    for plant, what in zip(plants, said, strict=True):
        print(f"{plant[0]:52} {what}")
    caught = sum(what.startswith("caught") for what in said)
    print(f"nothing planted: passes. {caught} of {len(plants)} planted bugs caught")
    return caught != len(plants) or not plants


if __name__ == "__main__":
    sys.exit(main())
