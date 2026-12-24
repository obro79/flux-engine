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

enum Trouble : u8 { Lose, Repeat, Delay, Cut, Split, Kill, Power, Freeze, Slow, Drift, kTroubles };
inline constexpr std::array<const char*, kTroubles> kTroubleName{"lose messages", "repeat messages", "delay messages", "cut one way",  "cut both ways",
                                                                 "kill program",  "lose machine",    "freeze machine", "slow machine", "drift clock"};
inline constexpr NodeId kAnyone = ~NodeId(0);

// From 0 to 127. First a size, 1, 2, 4 up to 64, then a place inside it. So a
// place early in a short piece of work is as likely as one deep in a long one.
inline u32 some_calls(u64 luck) {
  u32 size = luck % 8 ? 1u << (luck % 8 - 1) : 0;
  return size ? size + u32(mix(luck) % size) : 0;
}
struct Fault {
  Trouble what;
  NodeId a, b;    // The node, or the link from a to b. b may be kAnyone: the machine's own cable.
  i64 at, until;  // kNever: it stays that way.
  i64 amount;     // Chance per thousand, nanoseconds, or parts per million.
  u64 luck;       // This fault's own randomness.
  // The moment a kill, a lost machine or a freeze strikes: just before the World
  // call that many calls from `at`, or 0 for at once. With at_flush only calls to
  // flush() count, because just before one is where most storage bugs hide.
  // A fault that does not say leaves it to its luck.
  bool at_flush = luck / 16 % 4 == 0;
  u32 calls_later = at_flush ? 0 : some_calls(luck);
  bool touches(NodeId from, NodeId to, i64 t) const {
    auto link = [&](NodeId x, NodeId y) { return a == x && (b == y || b == kAnyone); };
    return t >= at && t < until && (link(from, to) || (what == Split && link(to, from)));
  }
};
struct Counts {
  std::array<u64, kTroubles> faults{};  // Faults that really changed something.
  u64 messages = 0, lost = 0, repeated = 0, late = 0, events = 0;
  void operator+=(const Counts& o) {
    for (size_t i = 0; i < kTroubles; i++) faults[i] += o.faults[i];
    messages += o.messages, lost += o.lost, repeated += o.repeated, late += o.late, events += o.events;
  }
};

// What a lost machine leaves behind. Flushed bytes stay. Of the rest: nothing, all,
// a part cut at any byte, or some of its 512-byte sectors and zeros for the others.
inline void lose_unflushed(std::string& disk, size_t flushed, u64 luck) {
  size_t loose = disk.size() - flushed;
  if (!loose) return;
  switch (mix(luck) % 4) {
    case 0: disk.resize(flushed); break;
    case 1: break;
    case 2: disk.resize(flushed + mix(luck, 2) % loose); break;
    case 3:
      for (size_t i = flushed; i < disk.size(); i++)
        if (mix(luck, 3, i / 512) & 1) disk[i] = 0;
  }
}

// What may go wrong, and how badly. A protocol's assumptions are stated here.
struct Plan {
  i64 active = 10 * kSec;  // Faults start and end inside this, except one that is for good.
  i64 calm = 5 * kSec;     // Then everything heals, so "it finishes" can be checked too.
  int most = 10;           // Faults per run.
  u32 kinds = (1u << kTroubles) - 1;
  u32 mortal = ~0u;        // Bit per node: may it be killed, frozen, slowed or drift?
  i64 longest = 3 * kSec;  // One fault.
  i64 max_drift = 1000;    // Parts per million, either way.
  int stays_dead = 0;      // Chance per thousand that a killed node never returns.
};

inline std::vector<Fault> make_faults(u64 seed, const Plan& plan, NodeId nodes) {
  u64 n = 0;
  auto below = [&](u64 k) { return mix(seed, 0xFA17, n++) % k; };
  // Each run uses only some kinds. Otherwise the loud ones hide the quiet ones.
  u32 kinds = plan.kinds & u32(below(1u << kTroubles));
  if (!kinds) kinds = plan.kinds;
  std::vector<Fault> out;
  bool lost_one = false;
  for (u64 left = below(u64(plan.most) + 1); left; left--) {
    Fault f{};  // Everything but its moment, which is worked out from its luck at the end.
    do f.what = Trouble(below(kTroubles));
    while (!(kinds >> f.what & 1));
    if (f.what >= Kill && !(plan.mortal & ((1ull << nodes) - 1))) continue;
    do f.a = NodeId(below(nodes));
    while (f.what >= Kill && !(plan.mortal >> f.a & 1));
    f.b = NodeId((f.a + 1 + below(std::max<u64>(nodes, 2) - 1)) % nodes);
    bool cable = f.what < Kill && below(3) == 0;
    // Lengths from a tenth of a millisecond up, short ones as likely as long ones.
    i64 most = plan.longest >> below(15);
    f.at = i64(below(u64(plan.active)));
    // The worst failures come together. One in four hits the machine that was
    // just hit, as it gets back on its feet. One in eight comes at the same
    // moment as the last one, wherever it falls: a shared power supply.
    if (!out.empty() && out.back().until < plan.active) {
      const Fault& last = out.back();
      u64 roll = below(8);
      bool same_machine = roll < 2, same_moment = roll == 2;
      if (same_machine || same_moment) f.at = std::min(plan.active - 1, (same_machine ? last.until : last.at) + i64(below(u64(kMs) << below(7))));
      if (same_machine && (f.what < Kill || plan.mortal >> last.a & 1)) f.a = last.a;
    }
    if (f.a == f.b) f.b = (f.a + 1) % nodes;
    if (cable) f.b = kAnyone;
    f.until = std::min(plan.active, f.at + 100 * kUs + i64(below(u64(most))));
    f.luck = mix(seed, 0x10C4, n++);
    switch (f.what) {
      case Lose:
      case Repeat: f.amount = 20 + i64(below(980)); break;
      case Delay: f.amount = kMs + i64(below(500)) * kMs; break;
      case Slow: f.amount = 100 * kUs + i64(below(20'000)) * kUs; break;
      case Drift: f.amount = i64(below(2 * u64(plan.max_drift) + 1)) - plan.max_drift; break;
      default: break;
    }
    if ((f.what == Kill || f.what == Power) && !lost_one && i64(below(1000)) < plan.stays_dead) f.until = kNever, lost_one = true;
    out.push_back({f.what, f.a, f.b, f.at, f.until, f.amount, f.luck});
  }
  std::sort(out.begin(), out.end(), [](auto& x, auto& y) { return x.at < y.at; });
  return out;
}
}  // namespace flux::sim
