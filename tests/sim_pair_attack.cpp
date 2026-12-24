// Second attack on the pair's rules. sim_pair replaces one disk per run. Here any
// restart of either copy may come with a blank disk, as often as it likes, and
// some of the blank disks are replaced again while they are being filled.
#define main sim_pair_main
#include "sim_pair.cpp"
#undef main

namespace {
Scenario many_disks(int per_thousand, bool aimed) {
  Scenario s = scenario(Nothing);
  s.name = aimed ? "pair, disks replaced again while filling" : "pair, any restart may bring a blank disk (" + std::to_string(per_thousand) + " in 1000)";
  s.body = [plan = s.plan, per_thousand](Sim& sim) {
    sim.describe = words;
    Watch watch;
    u64 name = 0;
    auto mend = [&](NodeId i, std::string_view stored) -> size_t {
      if (i < 2 && sim.lives(i) && i64(mix(sim.seed(), 0xB1A + i, sim.lives(i)) % 1000) < per_thousand) return watch.replaced = true, 0;
      sim.check(!pair::damaged(stored), "a power cut was mistaken for damage");
      return pair::whole(stored);
    };
    auto make = [&](NodeId i) {
      pair::Config c;
      if (i < 2 && sim.lives(i) && sim.disk(i).empty()) c.blank = ++name, watch.replaced = true;
      return std::make_unique<Pair>(i, c);
    };
    for (NodeId i = 0; i < 3; i++) sim.add("node " + std::to_string(i), [&make, i] { return make(i); }, [&mend, i](std::string_view stored) { return mend(i, stored); });
    for (NodeId c : kClients) sim.add("client " + std::to_string(c), [c] { return std::make_unique<Client>(c); });
    while (sim.step(plan.active + plan.calm)) watch.look(sim);
    if (sim.failure().empty()) watch.look(sim), watch.finish(sim);
  };
  if (aimed) s.aim = [](u64 seed) {
    auto r = [&](u64 k, i64 n) { return i64(mix(seed, k) % u64(n)) * kUs; };
    i64 t = 500 * kMs + r(1, 1'000'000), again = t + 10 * kMs + r(2, 60'000), dies = again + r(3, 120'000);
    return std::vector<Fault>{{Kill, 1, 0, t, t + 5 * kMs, 0, mix(seed, 4)},      {Delay, 1, 0, t - 20 * kMs, again, 150 * kMs, mix(seed, 5)},
                              {Delay, 0, 1, t, again, 150 * kMs, mix(seed, 6)},   {Kill, 1, 0, again, again + 2 * kMs, 0, mix(seed, 7)},
                              {Kill, 0, 1, dies, dies + 2 * kSec, 0, mix(seed, 8)}, {Split, 0, 2, dies - r(9, 100'000), dies, 0, 1}};
  };
  return s;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  Options o(n, a);
  return explore(many_disks(700, true), o) + explore(many_disks(300, false), o) + explore(many_disks(60, false), o);
}
