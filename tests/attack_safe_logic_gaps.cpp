// Four mistakes that sim_safe does not notice, each with faults aimed at it. All four
// parts pass today, and each fails when its line of src/ is changed as described.
#define main sim_safe_main
#include "sim_safe.cpp"
#undef main

namespace {
// 1. safe.hpp, knows_more: `>` instead of `>=`. The old leader copied an order and never
// heard that it arrived. The other machine wins and tells the trader what became of it.
// That report bears the OLD leader's session, because the order comes before the new mark.
// Then the trader is back at the old leader, which has no such report. It must be sent on,
// and not be told that the exchange has lost its log. That stops it for good.
std::vector<Fault> told_in_the_old_session(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), back = t + 260 * kMs + some(seed, 2, 100 * kMs), end = t + kSec;
  return {{Cut, 5, 4, t - 20 * kMs, t, 0, 1},  // Its answers are lost, but the orders arrive.
          {Split, 4, 5, t, end, 0, 1},
          {Split, 4, 6, t, end, 0, 1},
          {Delay, 6, 4, t - 150 * kMs, t, 450 * kMs, mix(seed, 5)},  // So the old leader believes for longer.
          {Cut, 0, kAnyone, t, back, 0, 1},  // No new orders, whose reports would bear the new session.
          {Split, 8, 4, t, back, 0, 1},
          {Split, 8, 5, back, end, 0, 1}};
}
// 2. pair.hpp, sure_at(): without `alone() &&`. The leader freezes, the other one takes
// over, and a follower hears only the old one. When that wakes up it speaks before it
// looks at the pair. In that moment the witness still agrees, but to "either".
std::vector<Fault> speaks_before_it_looks(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), end = t + 400 * kMs + some(seed, 2, 400 * kMs);
  std::vector<Fault> f{{Freeze, 4, 0, t, end, 0, 1, false, 0}};
  for (NodeId line : {1u, 2u, 3u}) f.push_back({Cut, 5, line, t, end + 200 * kMs, 0, 1});
  return f;
}
// 4. pair_log.hpp, cut(): without `newest_[...] = ...n - 1;`. The lead changes twice. The old
// leader took orders that nobody else has. The other one wins and has them dropped, but
// no trader reaches it. Then it dies, and the first one leads again. It must take the
// same orders once more. If it still counts them, their traders wait for ever.
std::vector<Fault> dropped_and_back(u64 seed) {
  i64 t = kSec + some(seed, 1, 500 * kMs), level = t + 280 * kMs + some(seed, 2, 60 * kMs), dies = level + 60 * kMs + some(seed, 3, 40 * kMs), end = dies + 800 * kMs;
  std::vector<Fault> f{{Split, 4, 5, t, level, 0, 1}, {Split, 4, 6, t, level, 0, 1}, {Kill, 5, 0, dies, end, 0, 1, false, 0}};
  for (NodeId trader : {8u, 9u, 10u, 11u}) f.push_back({Split, 5, trader, t, end, 0, 1});
  return f;
}
// 3. safe.hpp, look(): without `mine_ = 0;`. A machine that lost the lead goes on welcoming
// traders and drops their orders, until it hears of the next session. sim_safe looks at the
// traders only after everything has healed. Here the old leader stays cut off, and 1.5
// seconds later every trader must have all its answers from the other one.
Scenario cut_off_for_long() {
  Scenario s = scenario("gap 3, traders at a machine that is cut off for long", 0);
  s.aim = [](u64) { return std::vector<Fault>{{Split, 4, 5, kSec, 60 * kSec, 0, 1}, {Split, 4, 6, kSec, 60 * kSec, 0, 1}}; };
  s.body = [](Sim& sim) {
    sim.describe = words;
    Truth truth(sim);
    sim.add("pacer", [] { return std::make_unique<Pacer>(); });
    for (auto relay : {"line A", "line B", "repair"}) sim.add(relay, [] { return std::make_unique<Relay>(); });
    for (NodeId i : {0u, 1u}) sim.add("machine " + std::to_string(i), [i] { return std::make_unique<Machine>(i, pair::Config{}, true); });
    sim.add("witness", [] { return std::make_unique<Witness>(); });
    sim.add("follower", [&] { return std::make_unique<Watcher>(truth); });
    for (NodeId i = 0; i < 4; i++) sim.add("trader " + std::to_string(kWho[i]) + "ab"[i == 3], [&, i] { return std::make_unique<Clicker>(truth, kWho[i], u32(sim.lives(kTrade + i)), sim.seed() * 4 + i, i == 3 ? 20 : 0); });
    while (sim.step(kSec + 1500 * kMs)) truth.look();
    for (u16 t = 1; t <= 3; t++) sim.check(truth.done[t] == kOrders, "a trader is stuck at a machine that no longer leads");
  };
  return s;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  Options o(n, a);
  int failed = 0;
  for (auto& s : {aimed("gap 1, told more in the old session", told_in_the_old_session), aimed("gap 2, speaks before it looks", speaks_before_it_looks), cut_off_for_long(), aimed("gap 4, dropped, and it leads again", dropped_and_back)}) failed += explore(s, o);
  return failed;
}
