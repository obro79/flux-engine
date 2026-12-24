// What the second review of the simulator found, kept as a slower and wider check
// than sim_self. Parts 1, 2, 3 and 5 failed before the repair. Every part prints
// what it saw, and the exit code is the number of parts that failed.
//   build/sim_attack
#include <sys/wait.h>

#include <map>

#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;

namespace {
int bad = 0;
void verdict(bool ok, const char* what) { printf("%s  %s\n\n", ok ? "ok    " : "FAILED", what), bad += !ok; }

// Eight World calls in each wake(): seven 16-byte lines, then a flush.
struct Batch : Node {
  void start(World& w, std::string_view) override { w.wake_at(w.now() + kMs); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World& w) override {
    for (int i = 0; i < 7; i++) w.append("0123456789abcdef");
    w.flush();
    w.wake_at(w.now() + kMs);
  }
};
// 1. Which kinds of loss go with which place in the work.
void loss_by_place() {
  std::map<size_t, std::array<int, 4>> seen;  // Unflushed lines -> none left, all left, cut, holes.
  for (u64 seed = 1; seed <= 200'000; seed++) {
    Sim sim(seed, {{Power, 0, 1, 5 * kMs, 20 * kMs, 0, mix(seed, 99)}});
    for (int i = 0; i < 2; i++) sim.add("batch", [] { return std::make_unique<Batch>(); });
    size_t had = 0;
    sim.before_loss = [&](NodeId) { had = sim.disk(0).size(); };
    while (!sim.deaths() && sim.step(30 * kMs)) {}
    size_t flushed = had / 112 * 112, loose = had - flushed;
    if (had && !loose && had % 112 == 0) loose = 0;
    auto left = sim.disk(0);
    if (!loose) continue;
    int kind = left.find('\0') != std::string_view::npos ? 3 : left.size() == flushed ? 0 : left.size() == had ? 1 : 2;
    seen[loose / 16][size_t(kind)]++;
  }
  printf("lines not flushed   none left  all left   cut  zeros   (200,000 lost machines)\n");
  int never = 0;
  for (auto& [lines, k] : seen) {
    printf("%17zu %11d %9d %5d %6d\n", lines, k[0], k[1], k[2], k[3]);
    for (int i = 0; i < 3; i++) never += lines < 7 && !k[size_t(i)];  // Before the 7 lines are done.
  }
  verdict(!never, "every kind of loss can happen at every place in the work");
}

// The same in terms of a bug: something that only goes wrong when the machine is
// lost after 5 of the 7 lines, and the 5th is cut.
Scenario torn_fifth(u32 kinds) {
  Scenario s{"the 5th of 7 lines is cut by a power loss", 2, {}, {}, {}};
  s.plan.active = kSec, s.plan.kinds = kinds;
  s.body = [](Sim& sim) {
    struct Counted : Batch {
      size_t& loose;
      explicit Counted(size_t& n) : loose(n) {}
      void start(World& w, std::string_view stored) override { w.flush(), loose = 0, Batch::start(w, stored); }
      void wake(World& w) override {
        for (int i = 0; i < 7; i++) w.append("0123456789abcdef"), loose++;
        w.flush(), loose = 0;
        w.wake_at(w.now() + kMs);
      }
    };
    std::array<size_t, 2> loose{};
    size_t had = 0;
    NodeId who = 9;
    sim.before_loss = [&](NodeId i) { who = i, had = sim.disk(i).size(); };
    for (size_t i = 0; i < 2; i++) sim.add("counted", [&, i] { return std::make_unique<Counted>(loose[i]); });
    while (sim.step(kSec + kMs)) {
      if (who < 2 && loose[who] == 5) sim.check(sim.disk(who).size() >= had || sim.disk(who).size() <= had - 16, "the fifth line was cut");
      who = 9;
    }
  };
  return s;
}

// 2. Looking at nothing, or at far less than asked, must not be a pass.
int explored(std::vector<const char*> args) {
  Scenario s{"broken at every seed from 2", 2, {}, {}, {}};
  s.body = [](Sim& sim) {
    for (int i = 0; i < 2; i++) sim.add("batch", [] { return std::make_unique<Batch>(); });
    while (sim.step(kMs)) {}
    sim.check(sim.seed() < 2, "broken");
  };
  fflush(stdout);
  pid_t child = fork();
  if (!child) {
    if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) _exit(99);
    args.insert(args.begin(), "sim");
    _exit(explore(s, Options(int(args.size()), const_cast<char**>(args.data()))));
  }
  int status = 0;
  waitpid(child, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// 3. Told in order: a check that fails inside a piece of work that was frozen half way.
void story_in_order() {
  struct Bad : Node {
    Sim& sim;
    i64 seen = 0;
    explicit Bad(Sim& s) : sim(s) {}
    void start(World& w, std::string_view) override { w.wake_at(w.now() + kMs); }
    void receive(World&, NodeId, std::string_view) override {}
    void wake(World& w) override {
      i64 mine = w.now(), real = sim.time();
      w.append("before");
      w.send(1, "x");
      printf("inside one wake(): its own clock moved %.3f ms, Sim::time() moved %.3f ms\n", double(w.now() - mine) / 1e6, double(sim.time() - real) / 1e6);
      seen = (w.now() - mine) - (sim.time() - real);
      sim.check(false, "checked after the freeze");
    }
  };
  std::string trace;
  Sim sim(3, {{Freeze, 0, 1, 100 * kUs, 700 * kMs, 0, 1, false, 1}}, &trace);
  sim.add("a", [&] { return std::make_unique<Bad>(sim); });
  sim.add("b", [] { return std::make_unique<Batch>(); });
  while (sim.step(kSec)) {}
  auto line = lines_by_time(trace);
  for (auto l : line)
    if (l.find("  a ") != std::string_view::npos || l.find("FAILED") != std::string_view::npos) printf("  %.*s\n", int(l.size()), l.data());
  verdict(!line.empty() && line.back().find("FAILED") != std::string_view::npos, "the failure is the last line of the story");
  verdict(sim.node<Bad>(0)->seen < kMs, "Sim::time() is the true time, also inside a node's work");
}

// 4. Promises under every kind of trouble at once.
struct Nap : Node {
  Nap(Sim& s, std::array<i64, 4>& w) : sim(s), worst(w) {}
  Sim& sim;
  std::array<i64, 4>& worst;
  i64 due = 0, asked = 0;
  u64 n = 0;
  void set(World& w) { asked = sim.time(), w.wake_at(due = w.now() + i64(mix(sim.seed(), n++, 5) % u64(30 * kMs))); }
  void start(World& w, std::string_view) override { set(w); }
  void receive(World& w, NodeId, std::string_view) override { w.append("r"), n % 3 ? set(w) : w.flush(); }
  void wake(World& w) override {
    worst[0] = std::max(worst[0], due - w.now());
    for (u64 i = mix(sim.seed(), n, 6) % 5; i--;) w.append("w");
    w.send(sim.node(1) == this ? 0 : 1, "hello");
    if (n % 5 == 0) w.flush();
    set(w);
  }
};
void promises() {
  Plan plan;
  plan.active = 2 * kSec, plan.stays_dead = 300, plan.longest = kSec, plan.most = 14, plan.max_drift = 200'000;
  std::array<i64, 4> worst{};
  u64 back = 0, asleep = 0;
  for (u64 seed = 1; seed <= 20'000; seed++) {
    auto faults = make_faults(seed, plan, 2);
    Sim sim(seed, faults);
    for (int i = 0; i < 2; i++) sim.add("nap", [&] { return std::make_unique<Nap>(sim, worst); });
    while (sim.step(plan.active + 200 * kMs)) {}
    std::array<u64, 2> then{sim.lives(0), sim.lives(1)};
    for (auto& f : faults)
      if (f.until == kNever && sim.node(f.a)) back++;
    std::array<u64, 2> n{};
    for (NodeId i = 0; i < 2; i++)
      if (sim.node(i)) n[i] = sim.node<Nap>(i)->n;
    while (sim.step(plan.active + kSec)) {}
    for (NodeId i = 0; i < 2; i++) {
      if (sim.node(i) && sim.lives(i) == then[i] && sim.node<Nap>(i)->n < n[i] + 5) asleep++;
      if (!sim.node(i) && std::none_of(faults.begin(), faults.end(), [&](auto& f) { return f.a == i && f.until == kNever; })) asleep++;
    }
  }
  printf("20,000 runs: earliest wake %.3f ms early, %llu alive after a kill for good, %llu never woken or never back\n", double(worst[0]) / 1e6, (unsigned long long)back, (unsigned long long)asleep);
  verdict(worst[0] <= 0 && !back && !asleep, "wakes are never early or lost, kills for good land, everyone else comes back");
}
// 5. Two drifts on one machine that overlap.
void drifts() {
  struct Clock : Node {
    i64 last = 0;
    void start(World& w, std::string_view) override { wake(w); }
    void receive(World&, NodeId, std::string_view) override {}
    void wake(World& w) override { last = w.now(), w.wake_at(w.now() + kMs); }
  };
  auto rate = [](std::vector<Fault> f) {
    Sim sim(1, std::move(f));
    for (int i = 0; i < 2; i++) sim.add("clock", [] { return std::make_unique<Clock>(); });
    while (sim.step(500 * kMs)) {}
    i64 a = sim.node<Clock>(0)->last;
    while (sim.step(900 * kMs)) {}
    return double(sim.node<Clock>(0)->last - a) / 400e6;
  };
  double alone = rate({{Drift, 0, 1, 200 * kMs, kSec, 100'000, 1}});
  double both = rate({{Drift, 0, 1, 100 * kMs, 300 * kMs, 100'000, 1}, {Drift, 0, 1, 200 * kMs, kSec, 100'000, 1}});
  printf("clock speed from 0.5 s to 0.9 s: %.3f with the long drift alone, %.3f when a short one overlaps its start\n", alone, both);
  verdict(both > 1.09, "a drift lasts until its own end");
}
}  // namespace

int main() {
  loss_by_place();
  for (u32 kinds : {1u << Power, (1u << kTroubles) - 1}) {
    constexpr u64 kMost = 1'000'000;
    std::vector<u64> took;
    for (u64 i = 0; i < 9; i++) {
      Tally t = search(torn_fifth(kinds), 1 + i * 1'000'000'000, kinds == 1u << Power ? kMost / 9 : kMost, 4);
      took.push_back(t.failure.empty() ? kNever : t.failed_seed - i * 1'000'000'000);
    }
    std::sort(took.begin(), took.end());
    printf("%s: runs until found, 9 tries, median %lld worst %lld (%lld means never)\n", kinds == 1u << Power ? "only lost machines" : "all kinds of trouble", (long long)took[4], (long long)took[8], kNever);
    verdict(took[8] < 20'000, "the search finds something that breaks when line 5 of 7 is cut by a power loss");
  }
  int none = explored({"--runs", "-1"}), one = explored({"--runs", "1e6"}), comma = explored({"--runs", "1,000"}), right = explored({"--runs", "1000"});
  printf("a scenario broken from seed 2 on: --runs 1000 exits %d, --runs -1 exits %d, --runs 1e6 exits %d, --runs 1,000 exits %d\n", right, none, one, comma);
  verdict(right == 1 && none == 2 && one == 2 && comma == 2, "looking at nothing, or at one run instead of a million, is not a pass");
  story_in_order();
  promises();
  drifts();
  printf("%d parts failed\n", bad);
  return bad;
}
