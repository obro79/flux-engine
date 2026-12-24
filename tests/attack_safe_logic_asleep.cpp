// The clock of a computer that sleeps. now_ns() is CLOCK_MONOTONIC on Linux, which does
// not count the time asleep, and sim.hpp only knows clocks that are up to 0.1% wrong.
// The leader sleeps, the other machine takes over and trades. When the old one wakes up
// it can reach nobody yet. By its own clock it surely led a few milliseconds ago. A
// follower that compares the clocks in that moment calls prices good that are as old as
// the sleep was long. So "no clock has to be right and a freeze can not break it" is
// true only for a clock that goes on through the freeze.
#define main sim_safe_main
#include "sim_safe.cpp"
#undef main

namespace {
std::vector<Fault> asleep(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), end = t + 600 * kMs + some(seed, 2, 400 * kMs), found = end + 500 * kMs;
  return {{Drift, 4, 0, t - 10 * kUs, end, -999'000, 1},  // As good as stopped.
          {Freeze, 4, 0, t, end, 0, 1, false, 0},
          {Split, 4, 5, t, found, 0, 1},
          {Split, 4, 6, t, found, 0, 1},
          {Kill, 7, 0, end - 5 * kMs, end - kMs, 0, 1, false, 0},  // A follower that starts now,
          {Cut, 5, 1, t, found, 0, 1},                              // and hears only the old leader.
          {Cut, 5, 2, t, found, 0, 1}};
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  Options o(n, a);
  return explore(aimed("attack, the leader's clock stops while it sleeps", asleep), o);
}
