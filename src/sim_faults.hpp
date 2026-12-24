// What can go wrong in the pretend world, and how a seed becomes a list of it.
#pragma once
#include <algorithm>
#include <array>
#include <climits>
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
struct Fault {
  Trouble what;
  NodeId a, b;    // The node, or the link from a to b. b may be kAnyone: the machine's own cable.
  i64 at, until;  // kNever: it stays that way.
  i64 amount;     // Chance per thousand, nanoseconds, or parts per million.
  u64 luck;       // This fault's own randomness.
  bool touches(NodeId from, NodeId to, i64 t) const {
    auto link = [&](NodeId x, NodeId y) { return a == x && (b == y || b == kAnyone); };
    return t >= at && t < until && (link(from, to) || (what == Split && link(to, from)));
  }
};

// What may go wrong, and how badly. A protocol's assumptions are stated here.
struct Plan {
  i64 active = 10 * kSec;  // Faults start and end inside this.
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
    Fault f{};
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
    u64 pair = out.empty() || out.back().until >= plan.active ? 7 : below(8);
    if (pair < 3) f.at = std::min(plan.active - 1, (pair < 2 ? out.back().until : out.back().at) + i64(below(u64(kMs) << below(7))));
    if (pair < 2 && (f.what < Kill || plan.mortal >> out.back().a & 1)) f.a = out.back().a;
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
    out.push_back(f);
  }
  std::sort(out.begin(), out.end(), [](auto& x, auto& y) { return x.at < y.at; });
  return out;
}
}  // namespace flux::sim
