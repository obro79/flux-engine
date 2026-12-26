// What can go wrong in the pretend world, and how a seed becomes a list of it.
#pragma once
#include <algorithm>
#include <array>
#include <climits>
#include <string>
#include <vector>

#include "node.hpp"

namespace flux::sim {
inline constexpr i64 kUs = 1'000, kMs = 1'000'000, kSec = 1'000'000'000, kNever = LLONG_MAX;

inline u64 mix(u64 x) {  // splitmix64: every input bit changes every output bit.
  x += 0x9E3779B97F4A7C15;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EB;
  return x ^ (x >> 31);
}
inline u64 mix(u64 a, u64 b, u64 c = 0) { return mix(mix(mix(a) ^ b) ^ c); }

// First what happens to a link, then what happens to a machine. Of those, the ones up
// to Jump pick a moment in the middle of its work.
enum Trouble : u8 { Lose, Repeat, Garble, Delay, Cut, Split, Kill, Power, Freeze, Jump, Slow, Drift, Lie, Rot, Full, Wild, kTroubles };
inline constexpr std::array<const char*, kTroubles> kTroubleName{"lose messages", "repeat messages", "alter messages", "delay messages", "cut one way", "cut both ways",
                                                                 "kill program", "lose machine", "freeze machine", "clock jumps", "slow machine", "drift clock",
                                                                 "disk lies", "disk goes bad", "disk is full", "program runs wild"};
constexpr u32 only(std::initializer_list<Trouble> some) {
  u32 all = 0;
  for (Trouble t : some) all |= 1u << t;
  return all;
}
inline constexpr u32 kEverything = (1u << kTroubles) - 1;
// A disk or a clock that breaks its word. No code can keep every promise then, so only a
// scenario that says which ones are left has these.
inline constexpr u32 kBrokenWord = only({Lie, Rot, Jump});
inline constexpr NodeId kAnyone = ~NodeId(0);

// The questions a fault's luck answers. Each gets a number of its own, so that one
// answer says nothing about another: where a machine is lost must not decide what
// it loses. mix(luck, X) with one X may be used for one thing only.
enum Question : u64 { AtFlush, HowLong, WhichCall, WhatIsLeft, WhereCut, WhichSectors, HowAltered, WhichBits, WhereShort, WhichSector, HowSpoiled, WhereFull };
// What a lost machine still has of the bytes it never flushed.
enum Left : u8 { Nothing, Everything, CutShort, WithHoles };

// From 0 to 127. First a size, 1, 2, 4 up to 64, then a place inside it. So a
// place early in a short piece of work is as likely as one deep in a long one.
inline u32 some_calls(u64 how_long, u64 which) {
  u32 size = (1u << how_long % 8) / 2;
  return size ? size + u32(which % size) : 0;
}
struct Fault {
  Trouble what;
  NodeId a, b;    // The node, or the link from a to b. b may be kAnyone: the machine's own cable.
  i64 at, until;  // kNever: it stays that way.
  i64 amount;     // Chance per thousand, nanoseconds, parts per million, or how many messages at a time.
  u64 luck;       // This fault's own randomness. Also picks the messages it hits.
  // The moment a kill, a lost machine, a freeze or a jump strikes: just before the World
  // call that many calls from `at`, or 0 for at once. With at_flush only calls to
  // flush() count, because just before one is where most storage bugs hide.
  // A fault that does not say leaves it, and what is left, to its luck.
  bool at_flush = mix(luck, AtFlush) % 4 == 0;
  u32 calls_later = at_flush ? 0 : some_calls(mix(luck, HowLong), mix(luck, WhichCall));
  Left left = Left(mix(luck, WhatIsLeft) % 4);
  bool touches(NodeId from, NodeId to, i64 t) const {
    auto link = [&](NodeId x, NodeId y) { return a == x && (b == y || b == kAnyone); };
    return t >= at && t < until && (link(from, to) || (what == Split && link(to, from)));
  }
};
struct Counts {
  std::array<u64, kTroubles> faults{};  // Faults that really changed something.
  u64 messages = 0, lost = 0, repeated = 0, altered = 0, late = 0, events = 0;
  void operator+=(const Counts& o) {
    for (size_t i = 0; i < kTroubles; i++) faults[i] += o.faults[i];
    messages += o.messages, lost += o.lost, repeated += o.repeated, altered += o.altered, late += o.late, events += o.events;
  }
};

// What a lost machine leaves behind. Flushed bytes stay. Of the rest: nothing, all,
// a part cut at any byte, or some of its 512-byte sectors and zeros for the others.
inline void lose_unflushed(std::string& disk, size_t flushed, const Fault& f) {
  size_t loose = disk.size() - flushed;
  if (!loose || f.left == Everything) return;
  if (f.left == Nothing) disk.resize(flushed);
  if (f.left == CutShort) disk.resize(flushed + mix(f.luck, WhereCut) % loose);
  if (f.left == WithHoles)
    for (size_t i = flushed; i < disk.size(); i++)
      if (mix(f.luck, WhichSectors, i / 512) & 1) disk[i] = 0;
}

// What an altered message looks like: cut short, or with one to three wrong bits.
inline std::string alter(std::string bytes, u64 luck) {
  if (bytes.empty()) return bytes;
  if (mix(luck, HowAltered) % 4 == 0) return bytes.resize(mix(luck, WhereShort) % bytes.size()), bytes;
  const size_t bits = bytes.size() * 8, first = mix(luck, WhichBits) % bits;
  auto flip = [&](size_t bit) { bytes[bit / 8] = char(bytes[bit / 8] ^ 1 << bit % 8); };
  flip(first);
  for (u64 more = mix(luck, HowAltered, 1) % 3; more; more--)
    if (size_t bit = mix(luck, WhichBits, more) % bits; bit != first) flip(bit);
  return bytes;
}
// One 512-byte sector of what is safely on the disk goes bad: a wrong bit, zeros or
// nonsense. Half the time it is one of the last few. True if that changed anything.
inline bool spoil(std::string& disk, size_t flushed, const Fault& f) {
  if (!flushed) return false;
  const size_t sectors = (flushed + 511) / 512, near = mix(f.luck, WhichSector, 1) % 2 ? sectors : std::min<size_t>(sectors, 4);
  const size_t at = (sectors - 1 - mix(f.luck, WhichSector) % near) * 512, size = std::min<size_t>(512, flushed - at);
  const std::string before = disk.substr(at, size);
  const u64 how = mix(f.luck, HowSpoiled) % 3, bit = mix(f.luck, HowSpoiled, 1) % (size * 8);
  if (how == 0) disk[at + bit / 8] = char(disk[at + bit / 8] ^ 1 << bit % 8);
  for (size_t i = 0; how && i < size; i++) disk[at + i] = how == 1 ? '\0' : char(mix(f.luck, HowSpoiled, i + 2));
  return disk.compare(at, size, before) != 0;
}

// What may go wrong, and how badly. A protocol's assumptions are stated here.
struct Plan {
  i64 active = 10 * kSec;  // Faults start and end inside this, except one that is for good.
  i64 calm = 5 * kSec;     // Then everything heals, so "it finishes" can be checked too.
  int most = 10;           // Faults per run.
  u32 kinds = kEverything & ~kBrokenWord;
  u32 mortal = ~0u;        // Bit per node: may anything happen to it, and not only to its links?
  u32 liars = ~0u;         // Of those, whose disk may lie or go bad? One of them in each run, never two.
  u32 wild = 0;            // Bit per node: may its program run wild? Only some know how.
  i64 longest = 3 * kSec;  // One fault, plus a tenth of a millisecond.
  i64 max_drift = 1000;    // Parts per million, either way.
  i64 max_jump = kSec;     // Of a clock, either way.
  int stays_dead = 0;      // Chance per thousand that a killed node never returns.
};

inline std::vector<Fault> make_faults(u64 seed, const Plan& plan, NodeId nodes) {
  u64 n = 0;
  auto below = [&](u64 k) { return mix(seed, 0xFA17, n++) % k; };
  // Each run uses only some kinds, half of them or a quarter. Otherwise the loud ones hide the quiet ones.
  u32 kinds = plan.kinds & u32(below(1u << kTroubles));
  if (below(2)) kinds &= u32(below(1u << kTroubles));
  if (!kinds) kinds = plan.kinds;
  std::vector<Fault> out;
  bool lost_one = false;
  const u32 some = u32((1ull << nodes) - 1);
  auto one_of = [&](u32 allowed) {
    NodeId a;
    do a = NodeId(below(nodes));
    while (!(allowed >> a & 1));
    return a;
  };
  const u32 liars = plan.mortal & plan.liars & some, liar = liars ? 1u << one_of(liars) : 0;
  for (u64 more = below(u64(plan.most) + 1); more; more--) {
    Trouble what;
    do what = Trouble(below(kTroubles));
    while (!(kinds >> what & 1));
    // Nobody notices a lie before the power is gone, or a bad sector before the next start.
    const Trouble before = out.empty() ? kTroubles : out.back().what, reveals = before == Lie || below(2) ? Power : Kill;
    const bool now_seen = (before == Lie || before == Rot) && plan.kinds >> reveals & 1;
    if (now_seen) what = reveals;
    bool to_node = what >= Kill;  // Not to a link.
    const u32 whom = !to_node ? some : what == Wild ? plan.wild & some : what == Lie || what == Rot ? liar : plan.mortal & some;
    if (!whom) continue;
    NodeId a = one_of(whom);
    NodeId b = NodeId((a + 1 + below(std::max<u64>(nodes, 2) - 1)) % nodes);
    bool cable = !to_node && below(3) == 0;
    i64 at = i64(below(u64(plan.active)));
    // The worst failures come together. One in four hits the machine that was
    // just hit, as it gets back on its feet. One in eight comes at the same
    // moment as the last one, wherever it falls: a shared power supply.
    if (!out.empty() && out.back().until < plan.active) {
      const Fault& last = out.back();
      u64 roll = below(8);
      bool same_machine = roll < 2, same_moment = roll == 2;
      if (same_machine || same_moment) at = std::min(plan.active - 1, (same_machine ? last.until : last.at) + i64(below(u64(kMs) << below(7))));
      if (same_machine && whom >> last.a & 1) a = last.a;
    }
    if (now_seen) a = out.back().a, at = before == Lie ? out.back().at + i64(below(u64(out.back().until - out.back().at))) : std::min(out.back().until, plan.active - 1);
    if (a == b) b = (a + 1) % nodes;
    if (cable) b = kAnyone;
    // Lengths from a tenth of a millisecond up, short ones as likely as long ones.
    i64 most = plan.longest >> below(15), amount = 0;
    i64 until = std::min(plan.active, at + 100 * kUs + i64(below(u64(most) + 1)));
    if (what == Lose || what == Repeat || what == Garble) amount = 20 + i64(below(980));
    if (what == Delay) amount = kMs + i64(below(500)) * kMs;
    if (what == Slow) amount = 100 * kUs + i64(below(20'000)) * kUs;
    if (what == Drift) amount = i64(below(2 * u64(plan.max_drift) + 1)) - plan.max_drift;
    if (what == Jump) amount = (1 + i64(below(u64(plan.max_jump >> below(12)) + 1))) * (below(2) ? 1 : -1);
    if (what == Wild) amount = 10 + i64(below(100));
    if ((what == Kill || what == Power) && !lost_one && i64(below(1000)) < plan.stays_dead) until = kNever, lost_one = true;
    out.push_back({what, a, b, at, until, amount, mix(seed, 0x10C4, n++)});
  }
  std::sort(out.begin(), out.end(), [](auto& x, auto& y) { return x.at < y.at; });
  return out;
}
}  // namespace flux::sim
