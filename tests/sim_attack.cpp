// Attacks on the simulator's own promises (src/sim.hpp, src/sim_search.hpp).
// Every part prints what it measured. A part that FAILS is a promise that does
// not hold at 8f939c6. Run all: build/sim_attack
#include <set>

#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;

namespace {
int failed = 0;
void expect(bool ok, const char* promise, const std::string& saw) {
  printf("%-6s %s\n       saw: %s\n", ok ? "ok" : "FAILED", promise, saw.c_str());
  failed += !ok;
}
std::string num(u64 n) { return std::to_string(n); }

// "It can die between any two calls to the World." One wake makes 40 calls.
struct Long : Node {
  void start(World& w, std::string_view) override { w.wake_at(w.now() + kMs); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World& w) override {
    for (char i = 0; i < 40; i++) w.append(std::string(1, char('0' + i)));
    w.wake_at(w.now() + kMs);
  }
};
void every_moment() {
  std::set<size_t> places;
  u64 died = 0;
  for (u64 seed = 1; seed <= 20'000; seed++) {
    Sim sim(seed, {{Kill, 0, 1, 5 * kMs + i64(mix(seed) % u64(20 * kMs)), kSec, 0, mix(seed, 9)}});
    sim.add("long", [] { return std::make_unique<Long>(); });
    sim.add("other", [] { return std::make_unique<Long>(); });
    while (!sim.deaths() && sim.step(kSec / 2)) {}
    if (sim.deaths()) died++, places.insert(sim.disk(0).size() % 40);
  }
  std::string saw = num(died) + " kills, only at these of the 40 places:";
  for (size_t p : places) saw += " " + num(p);
  expect(places.size() == 40, "a program can die between any two calls to the World", saw);
}

struct Quiet : Node {  // Sends, never flushes.
  void start(World& w, std::string_view) override { wake(w); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World& w) override { w.send(1, "x"), w.wake_at(w.now() + kMs); }
};
// A fault "for good" aimed at a flush, on a program that never flushes.
void for_good() {
  u64 alive = 0;
  for (u64 luck = 0; luck < 1000; luck++) {
    Sim sim(1, {{Kill, 0, 1, 10 * kMs, kNever, 0, luck}});
    sim.add("a", [] { return std::make_unique<Quiet>(); });
    sim.add("b", [] { return std::make_unique<Quiet>(); });
    while (sim.step(10 * kSec)) {}
    alive += sim.node(0) != nullptr;
  }
  expect(!alive, "a program killed for good is dead 10 s later", num(alive) + " of 1000 were never killed");
}

// node.hpp: "Calls wake() at or after this time. A newer call replaces an older one."
struct Sleeper : Node {
  i64 due = 0, early = 0;
  void start(World& w, std::string_view) override { set(w, kMs); }
  void set(World& w, i64 in) { w.wake_at(due = w.now() + in); }
  void receive(World& w, NodeId, std::string_view) override { set(w, 100 * kMs); }
  void wake(World& w) override { early = std::max(early, due - w.now()), set(w, kMs); }
};
void alarms() {
  i64 worst = 0;
  for (u64 seed = 1; seed <= 200; seed++) {
    Sim sim(seed, {{Slow, 1, 0, 0, kSec, 3 * kMs, 1}});
    sim.add("a", [] { return std::make_unique<Quiet>(); });
    sim.add("sleeper", [] { return std::make_unique<Sleeper>(); });
    while (sim.step(kSec))
      if (auto* n = sim.node<Sleeper>(1)) worst = std::max(worst, n->early);
  }
  expect(worst <= 0, "wake() never comes before the time last asked for", "a wake " + num(u64(worst) / 1000) + " us too early");
}

// "A machine loses power." It may already have a dead program on it.
struct Writer : Node {
  void start(World& w, std::string_view) override { w.wake_at(w.now() + kMs); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World& w) override { w.append("0123456789abcdef"), w.wake_at(w.now() + kMs); }
};
void power_while_down() {
  u64 kept = 0;
  for (u64 luck = 0; luck < 400; luck++) {
    Sim sim(1, {{Kill, 0, 1, 50 * kMs, 500 * kMs, 0, 16}, {Power, 0, 1, 200 * kMs, 300 * kMs, 0, luck}});
    sim.add("a", [] { return std::make_unique<Writer>(); });
    sim.add("b", [] { return std::make_unique<Quiet>(); });
    while (sim.step(400 * kMs)) {}
    kept += sim.counts().faults[Power] == 0;
  }
  expect(!kept, "a machine can lose power while its program is down", num(kept) + " of 400 power cuts did nothing");
}

Scenario fails_always() {
  Scenario s{"always fails", 2, {}, {}, {}};
  s.body = [](Sim& sim) { sim.check(false, "broken"); };
  return s;
}
void seed_zero() {
  Tally t = search(fails_always(), 0, 1, 1);
  expect(!t.failure.empty(), "a failure is reported, whatever its seed", num(t.runs) + " run of a check that always fails, failures reported: " + (t.failure.empty() ? "none" : "one"));
}
void no_threads() {
  const char* a[]{"x", "--threads", "0", "--runs", "100"};
  Options o(5, const_cast<char**>(a));
  Tally t = search(fails_always(), o.first, o.runs, o.threads);
  expect(!t.failure.empty(), "--threads 0 does not pass without running anything", num(t.runs) + " runs, reported as " + (t.failure.empty() ? "passed" : "failed"));
}

// "No shorter list fails" must be true when it is printed.
struct Leak : Node {
  static inline std::atomic<u64> real{0};
  void start(World& w, std::string_view) override { w.send(0, std::to_string(real++)); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World&) override {}
};
void shrinks_honestly() {
  Scenario s{"reads something real", 2, {}, {}, {}};
  s.body = [](Sim& sim) {
    for (int i = 0; i < 2; i++) sim.add("leak", [] { return std::make_unique<Leak>(); });
    while (sim.step(kSec)) {}
  };
  Tally t = search(s, 1, 2000, 2);
  auto all = faults_of(s, t.failed_seed);
  Shrunk k = shrink(s, t.failed_seed, all, t.failure);
  auto twice = [&](const std::vector<Fault>& f) { return run_once(s, t.failed_seed, f).digest != run_once(s, t.failed_seed, f).digest; };
  expect(!(k.shortest && !k.faults.empty() && twice({})), "'no shorter list fails' is only said when it is so",
         "'" + t.failure + "', " + num(all.size()) + " faults cut to " + num(k.faults.size()) + ", shortest=" + (k.shortest ? "true" : "false") + ", yet no faults at all fails too: " + (twice({}) ? "yes" : "no"));
}

// "to catch a node that is not repeatable (it read a real clock, or a pointer's value)"
struct Pointer : Node {
  void start(World& w, std::string_view) override { w.send(0, std::to_string(reinterpret_cast<uintptr_t>(this))); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World&) override {}
};
void pointers() {
  Scenario s{"sends a pointer", 2, {}, {}, {}};
  s.body = [](Sim& sim) {
    for (int i = 0; i < 2; i++) sim.add("p", [] { return std::make_unique<Pointer>(); });
    while (sim.step(kSec)) {}
  };
  Tally t = search(s, 1, 20'000, 8);
  expect(!t.failure.empty(), "a node that uses a pointer's value is caught", num(t.runs) + " runs, " + (t.failure.empty() ? "nothing reported" : "reported at seed " + num(t.failed_seed)));
}
}  // namespace

int main() {
  every_moment(), for_good(), alarms(), power_while_down(), seed_zero(), no_threads(), shrinks_honestly(), pointers();
  printf("%d promises broken\n", failed);
  return failed != 0;
}
