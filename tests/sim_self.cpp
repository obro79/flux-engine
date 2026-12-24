// Checks the simulator itself: a pretend world that skips a fault would make
// every other result here worthless.
#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)

namespace {
struct Seen {
  std::vector<std::string> got, stored;
  std::vector<i64> wakes;
};
// Every millisecond: stores a line, sends its number, notes the time.
struct Probe : Node {
  Probe(Seen& s, bool talks, bool flushes = false) : seen(s), talk(talks), flush(flushes) {}
  Seen& seen;
  bool talk, flush;
  u32 n = 0;
  void start(World& w, std::string_view stored) override {
    seen.stored.emplace_back(stored);
    w.wake_at(w.now() + kMs);
  }
  void receive(World&, NodeId, std::string_view m) override { seen.got.emplace_back(m); }
  void wake(World& w) override {
    seen.wakes.push_back(w.now());
    if (talk) {
      w.append("0123456789abcdef");
      if (flush && ++n == 50) w.flush();
      w.send(1, std::to_string(seen.wakes.size()));
    }
    w.wake_at(w.now() + kMs);
  }
};
struct World2 {
  Seen a, b;
  Sim sim;
  World2(std::vector<Fault> f, bool flushes = false, std::string* trace = nullptr, u64 seed = 7) : sim(seed, std::move(f), trace) {
    sim.add("a", [this, flushes] { return std::make_unique<Probe>(a, true, flushes); });
    sim.add("b", [this] { return std::make_unique<Probe>(b, false); });
  }
  void run(i64 until) {
    while (sim.step(until)) {}
  }
};
size_t strays(const std::vector<std::string>& v) {
  size_t n = 0;
  for (size_t i = 1; i < v.size(); i++) n += std::stoi(v[i]) < std::stoi(v[i - 1]);
  return n;
}
constexpr i64 kS = 100 * kMs;

int links() {
  World2 calm({});
  calm.run(kSec);
  CHECK(calm.a.got.empty() && calm.b.got.size() > 850 && strays(calm.b.got) == 0 && calm.sim.counts().lost == 0);
  World2 lossy({{Lose, 0, 1, 0, kSec, 500, 1}});
  lossy.run(kSec);
  CHECK(lossy.b.got.size() > 350 && lossy.b.got.size() < 550 && strays(lossy.b.got) == 0);
  World2 again({{Repeat, 0, 1, 0, kSec, 999, 1}});
  again.run(kSec);
  CHECK(again.b.got.size() > 1700);
  World2 late({{Delay, 0, 1, 0, kSec, 10 * kMs, 1}});
  late.run(kSec);
  CHECK(strays(late.b.got) > 100);
  World2 wrong_way({{Cut, 1, 0, 0, kSec, 0, 1}});
  wrong_way.run(kSec);
  CHECK(wrong_way.b.got.size() == calm.b.got.size());
  World2 one_way({{Cut, 0, 1, 0, kSec, 0, 1}});
  one_way.run(kSec);
  CHECK(one_way.b.got.empty());
  World2 cable({{Split, 1, kAnyone, 0, kSec, 0, 1}});  // b's own cable is out.
  cable.run(kSec);
  CHECK(cable.b.got.empty());
  World2 both({{Split, 1, 0, kS, 5 * kS, 0, 1}});
  both.run(kSec);
  CHECK(both.b.got.size() > 450 && both.b.got.size() < 600);  // Healed afterwards.
  return 0;
}

int storage() {
  size_t gone = 0, whole = 0, cut = 0, holes = 0, middle = 0;
  for (u64 luck = 0; luck < 400; luck++) {
    // A killed program keeps every byte it stored.
    World2 k({{Kill, 0, 1, kS, 2 * kS, 0, luck}});
    k.run(3 * kS);
    CHECK(k.a.stored.size() == 2 && k.a.stored[1].size() / 16 >= 90 && k.a.stored[1].find('\0') == std::string::npos);
    CHECK(k.a.stored[1].size() % 16 == 0);
    // Stored but never sent: it died between the two.
    middle += k.a.stored[1].size() / 16 != size_t(std::stoi(*std::find_if(k.b.got.rbegin(), k.b.got.rend(), [&](auto& s) { return size_t(std::stoi(s)) <= k.a.stored[1].size() / 16; })));
    // A lost machine keeps what was flushed, here the first 50 lines.
    World2 p({{Power, 0, 1, kS, 2 * kS, 0, luck}}, true);
    p.run(3 * kS);
    CHECK(p.a.stored.size() == 2);
    auto& s = p.a.stored[1];
    size_t hole = s.find('\0');
    CHECK(s.size() >= 800 && (hole == std::string::npos || hole >= 800));
    gone += s.size() == 800, cut += s.size() % 16 != 0, holes += hole != std::string::npos;
    whole += s.size() > 1400 && s.size() % 16 == 0 && hole == std::string::npos;
  }
  CHECK(gone > 50 && whole > 50 && cut > 50 && holes > 50 && middle > 20);
  return 0;
}

int machines() {
  World2 frozen({{Freeze, 0, 1, kS, 5 * kS, 0, 16}});
  frozen.run(kSec);
  i64 gap = 0;
  for (size_t i = 1; i < frozen.a.wakes.size(); i++) gap = std::max(gap, frozen.a.wakes[i] - frozen.a.wakes[i - 1]);
  CHECK(gap > 390 * kMs && gap < 410 * kMs && frozen.a.stored.size() == 1);
  World2 slow({{Slow, 0, 1, 0, kSec, 9 * kMs, 1}});
  slow.run(kSec);
  CHECK(slow.a.wakes.size() > 80 && slow.a.wakes.size() < 120);
  // A clock 10% fast sees 1.1 s go by in one. Its timers fire early.
  World2 drift({{Drift, 0, 1, 0, kSec, 100'000, 1}});
  drift.run(kSec);
  i64 fast = drift.a.wakes.back() - drift.a.wakes.front(), right = drift.b.wakes.back() - drift.b.wakes.front();
  CHECK(fast > 1080 * kMs && fast < 1105 * kMs && right > 980 * kMs && right < 1001 * kMs);
  CHECK(std::abs(drift.a.wakes[0] - drift.b.wakes[0]) > kSec);  // Never the same time to begin with.
  for (size_t i = 1; i < drift.a.wakes.size(); i++) CHECK(drift.a.wakes[i] - drift.a.wakes[i - 1] >= kMs);  // Never early.
  World2 dead({{Kill, 1, 0, kS, kNever, 0, 16}});
  dead.run(kSec);
  CHECK(dead.sim.node(1) == nullptr && dead.sim.lives(1) == 1 && dead.b.got.size() < 110);
  return 0;
}

// Fails only when b was killed after some message from a was lost.
Scenario needs_two() {
  Scenario s{"needs two faults", 2, {}, {}, {}};
  s.plan.active = kSec;
  s.body = [](Sim& sim) {
    auto w = std::make_shared<std::array<Seen, 2>>();
    sim.add("a", [w] { return std::make_unique<Probe>((*w)[0], true); });
    sim.add("b", [w] { return std::make_unique<Probe>((*w)[1], false); });
    while (sim.step(2 * kSec)) {}
    sim.check(sim.lives(1) < 2 || !sim.counts().faults[Cut], "both happened");
  };
  return s;
}
int repeatable() {
  Plan plan;
  for (u64 seed = 1; seed <= 200; seed++) {
    auto faults = make_faults(seed, plan, 2);
    std::string one, two, other;
    World2 x(faults, true, &one, seed), y(faults, true, &two, seed), z(faults, true, &other, seed + 1);
    x.run(3 * kSec), y.run(3 * kSec), z.run(3 * kSec);
    CHECK(one == two && x.sim.digest() == y.sim.digest() && one.size() > 1000);
    CHECK(one != other && x.sim.digest() != z.sim.digest());
  }
  Scenario s = needs_two();
  Tally a = search(s, 1, 5000, 1), b = search(s, 1, 5000, 8);
  CHECK(a.failed_seed && a.failed_seed == b.failed_seed && a.failure == b.failure);
  Shrunk k = shrink(s, a.failed_seed, faults_of(s, a.failed_seed), a.failure);
  CHECK(k.faults.size() == 2 && k.shortest);
  CHECK((k.faults[0].what == Cut) != (k.faults[1].what == Cut));
  CHECK(run_once(s, a.failed_seed, k.faults).failure == a.failure);
  // A node that reads something real is caught.
  s.nodes = 1;
  s.body = [](Sim& sim) {
    static std::atomic<u64> real{0};
    sim.add("c", [] { static thread_local Seen seen; struct Leak : Probe { using Probe::Probe; void wake(World& w) override { w.send(0, std::to_string(real++)); } }; return std::make_unique<Leak>(seen, false); });
    while (sim.step(kSec)) {}
  };
  CHECK(search(s, 1, 200, 2).failure == "the same seed gave two different runs");
  return 0;
}
}  // namespace

int main() {
  name_seed_on_crash();
  int bad = links() + storage() + machines() + repeatable();
  if (!bad) printf("simulator checks passed\n");
  return bad;
}
