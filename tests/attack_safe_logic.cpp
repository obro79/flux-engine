// Attacks on the reasoning in src/safe.hpp, in the world of tests/sim_safe.cpp.
// Each one is a list of faults aimed by hand, and fails today.
#define main sim_safe_main  // Its scenario and its checks, unchanged. Only the faults are new.
#include "sim_safe.cpp"
#undef main

namespace {
// Machine 0 leads and is cut off from both others. Machine 1 wins, trades, and is
// destroyed. Its replacement has a blank disk, so it has forgotten that it led after
// machine 0. Machine 0 reaches it, but still not the witness. The blank machine
// confirms machine 0's term, and sure_at() takes that as proof that nobody led later.
// A follower that starts now (or never heard machine 1) calls the old prices good.
std::vector<Fault> blank_forgot_it_led(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), dead = t + 300 * kMs + some(seed, 2, 60 * kMs), end = t + 1500 * kMs;
  return {{Split, 4, 6, t, end, 0, 1},
          {Split, 4, 5, t, dead, 0, 1},
          {Kill, 5, 0, dead, dead + kMs, 0, 1, false, 0},
          {Kill, 7, 0, dead + 5 * kMs, dead + 6 * kMs, 0, 1, false, 0}};
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  Options o(n, a);
  Scenario s = scenario("attack, a blank machine vouches for a leader it replaced", 0, 10);
  s.aim = blank_forgot_it_led;
  return explore(s, o);
}
