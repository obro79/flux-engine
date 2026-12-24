// Checks the simulator itself: a pretend world that skips a fault would make
// every other result here worthless.
//
// tests/sim_planted.py breaks the simulator in one place at a time and runs this
// file, which has to fail each time. Sixteen of those bugs once got through:
//   in links()     queued messages survive a death, messages wait for a dead machine
//   in storage()   holes cover all or nothing, the damaged end is not cut off
//   in machines()  a freeze during work does nothing, a lost machine keeps its
//                  clock, drift never ends, a flush takes no time
//   in chances()   faults run past the active time, nobody stays dead, no fault
//                  aims at a flush, faults never follow each other
//   in shrinks()   only one fault at a time is dropped, "shortest" is claimed after
//                  giving up, any failure will do, faults are not made shorter
#include <sys/wait.h>

#include <set>

#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)

namespace {
constexpr i64 kS = 100 * kMs;
// A fault on one machine, at a chosen moment.
Fault hit(Trouble what, NodeId who, i64 at, i64 until, u32 calls_later = 0, bool at_flush = false, u64 luck = 1) {
  return {what, who, who ^ 1, at, until, 0, luck, at_flush, calls_later};
}

struct Seen {
  std::vector<std::string> got, stored;
  std::vector<size_t> before;  // How many messages it had when each life began.
  std::vector<i64> wakes;
  i64 longest = 0;  // One wake(), by its own clock.
};
// Every millisecond: notes the time, stores a line, sends its number.
struct Probe : Node {
  Probe(Seen& s, bool talks, bool flushes = false) : seen(s), talk(talks), flush(flushes) {}
  Seen& seen;
  bool talk, flush;
  u32 n = 0;
  void start(World& w, std::string_view stored) override {
    seen.stored.emplace_back(stored);
    seen.before.push_back(seen.got.size());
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
    seen.longest = std::max(seen.longest, w.now() - seen.wakes.back());
    w.wake_at(w.now() + kMs);
  }
};
// a talks, b listens.
struct World2 {
  Seen a, b;
  Sim sim;
  World2(std::vector<Fault> f, bool flushes = false, std::string* trace = nullptr, u64 seed = 7, std::function<size_t(std::string_view)> mend = {})
      : sim(seed, std::move(f), trace) {
    sim.add("a", [this, flushes] { return std::make_unique<Probe>(a, true, flushes); }, std::move(mend));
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
i64 widest(const std::vector<i64>& v) {
  i64 gap = 0;
  for (size_t i = 1; i < v.size(); i++) gap = std::max(gap, std::abs(v[i] - v[i - 1]));
  return gap;
}

struct Burst : Node {  // Many messages at the same moment.
  void start(World& w, std::string_view) override {
    for (int i = 0; i < 100; i++) w.send(1, std::to_string(i));
  }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World&) override {}
};

int links() {
  World2 calm({});
  calm.run(kSec);
  CHECK(calm.a.got.empty() && calm.b.got.size() > 850 && strays(calm.b.got) == 0 && calm.sim.counts().lost == 0);
  Seen in_order;
  Sim burst(1, {});
  burst.add("burst", [] { return std::make_unique<Burst>(); });
  burst.add("b", [&] { return std::make_unique<Probe>(in_order, false); });
  while (burst.step(kSec)) {}
  CHECK(in_order.got.size() == 100 && strays(in_order.got) == 0);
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
  // Messages that wait for a busy program die with it, and so do those that
  // arrive while it is down. b is slow, so many wait when it is killed.
  World2 down({{Slow, 1, 0, 0, 3 * kS, 3 * kMs, 1}, hit(Kill, 1, 3 * kS, 5 * kS)});
  down.run(kSec);
  CHECK(down.sim.lives(1) == 2 && down.b.before[1] > 30 && down.b.before[1] < 120);
  size_t sent_by_then = size_t(std::count_if(down.a.wakes.begin(), down.a.wakes.end(), [&](i64 t) { return t - down.a.wakes[0] < 5 * kS - 5 * kMs; }));
  CHECK(size_t(std::stoi(down.b.got[down.b.before[1]])) >= sent_by_then);
  return 0;
}

int storage() {
  size_t gone = 0, whole = 0, cut = 0, holes = 0, partly = 0, middle = 0;
  for (u64 luck = 0; luck < 400; luck++) {
    // A killed program keeps every byte it stored.
    World2 k({{Kill, 0, 1, kS, 2 * kS, 0, luck}});
    k.run(3 * kS);
    CHECK(k.a.stored.size() == 2 && k.a.stored[1].size() / 16 >= 90 && k.a.stored[1].find('\0') == std::string::npos);
    CHECK(k.a.stored[1].size() % 16 == 0);
    // Stored but never sent: it died between the two.
    size_t lines = k.a.stored[1].size() / 16;
    middle += std::none_of(k.b.got.begin(), k.b.got.end(), [&](auto& s) { return size_t(std::stoi(s)) == lines; });
    // A lost machine keeps what was flushed, here the first 50 lines. It is all
    // the same whether the program was up, or had been killed a moment before.
    for (bool down : {false, true}) {
      World2 p({hit(Kill, 0, down ? kS : kSec, 3 * kS), {Power, 0, 1, kS + kS / 2, 2 * kS, 0, luck}}, true);
      p.run(4 * kS);
      CHECK(p.a.stored.size() == 2 && p.sim.counts().faults[Power] == 1);
      auto& s = p.a.stored[1];
      size_t hole = s.find('\0'), lost = size_t(std::count(s.begin(), s.end(), '\0')), most = down ? 1400 : 2100;
      CHECK(s.size() >= 800 && (hole == std::string::npos || hole >= 800));
      gone += s.size() == 800, cut += s.size() % 16 != 0, holes += lost > 0;
      partly += lost > 0 && lost < s.size() - 800;
      whole += s.size() > most && s.size() % 16 == 0 && !lost;
    }
  }
  CHECK(gone > 100 && whole > 100 && cut > 100 && holes > 100 && partly > 50 && middle > 20);
  World2 mended({hit(Kill, 0, kS, 2 * kS)}, false, nullptr, 7, [](std::string_view s) { return std::min<size_t>(s.size(), 10); });
  mended.run(3 * kS);
  CHECK(mended.a.stored.size() == 2 && mended.a.stored[1] == "0123456789");
  return 0;
}

int machines() {
  World2 frozen({hit(Freeze, 0, kS, 5 * kS)});
  frozen.run(kSec);
  CHECK(widest(frozen.a.wakes) > 390 * kMs && widest(frozen.a.wakes) < 410 * kMs && frozen.a.stored.size() == 1 && frozen.a.longest == 0);
  for (u32 calls = 1; calls < 8; calls++) {  // In the middle of its work, which then seems to take that long.
    std::string trace;
    World2 stuck({hit(Freeze, 0, kS, 5 * kS, calls)}, false, &trace);
    stuck.run(kSec);
    CHECK(stuck.a.longest > 390 * kMs && stuck.a.longest <= 400 * kMs && stuck.a.stored.size() == 1);
    auto lines = lines_by_time(trace);  // Told in order, though it did not happen to be written so.
    CHECK(lines.size() > 1000 && std::is_sorted(lines.begin(), lines.end(), [](auto x, auto y) { return x.substr(0, 11) < y.substr(0, 11); }));
  }
  World2 slow({{Slow, 0, 1, 0, kSec, 9 * kMs, 1}});
  slow.run(kSec);
  CHECK(slow.a.wakes.size() > 80 && slow.a.wakes.size() < 120);
  World2 flushes({}, true);
  flushes.run(kSec);
  CHECK(flushes.a.longest == 50 * kUs);
  // A clock 10% fast sees 1.1 s go by in one. Its timers fire early.
  World2 drift({{Drift, 0, 1, 0, kSec, 100'000, 1}});
  drift.run(kSec);
  i64 fast = drift.a.wakes.back() - drift.a.wakes.front(), right = drift.b.wakes.back() - drift.b.wakes.front();
  CHECK(fast > 1080 * kMs && fast < 1105 * kMs && right > 980 * kMs && right < 1001 * kMs);
  drift.run(2 * kSec);  // Over at one second, and the clock is as good as b's again.
  CHECK(std::abs((drift.a.wakes.back() - drift.a.wakes.front() - fast) - (drift.b.wakes.back() - drift.b.wakes.front() - right)) < 5 * kMs);
  CHECK(std::abs(drift.a.wakes[0] - drift.b.wakes[0]) > kSec);  // Never the same time to begin with.
  // A program that comes back finds the clock where it should be. A machine does not.
  World2 program({hit(Kill, 0, kS, 2 * kS)}), machine({hit(Power, 0, kS, 2 * kS)});
  program.run(kSec), machine.run(kSec);
  CHECK(program.sim.lives(0) == 2 && widest(program.a.wakes) < 110 * kMs);
  CHECK(machine.sim.lives(0) == 2 && widest(machine.a.wakes) > kSec);
  return 0;
}

// Makes 40 calls in its start and in each wake.
struct Long : Node {
  void start(World& w, std::string_view) override { wake(w); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World& w) override {
    for (int i = 0; i < 40; i++) w.append("x");
    w.wake_at(w.now() + kMs);
  }
};
// Notes how much too early it is woken. Every message moves its alarm.
struct Sleeper : Node {
  i64 due = 0, early = 0;
  u64 wakes = 0;
  void set(World& w, i64 in) { w.wake_at(due = w.now() + in); }
  void start(World& w, std::string_view) override { set(w, kMs); }
  void receive(World& w, NodeId, std::string_view) override { set(w, 20 * kMs); }
  void wake(World& w) override { wakes++, early = std::max(early, due - w.now()), set(w, kMs); }
};
int moments() {
  std::set<size_t> working, starting;
  for (u64 seed = 1; seed <= 5000; seed++) {
    // The second kill comes while it is down from the first, so it dies as it starts.
    Sim sim(seed, {{Kill, 0, 1, 5 * kMs + i64(mix(seed) % u64(20 * kMs)), kS, 0, mix(seed, 1)}, {Kill, 0, 1, kS - 1, kSec, 0, mix(seed, 2)}});
    for (int i = 0; i < 2; i++) sim.add("long", [] { return std::make_unique<Long>(); });
    while (sim.deaths() < 1 && sim.step(kS / 2)) {}
    if (sim.deaths()) working.insert(sim.disk(0).size() % 40);
    while (sim.lives(0) < 2 && sim.step(kSec / 2)) {}
    if (sim.deaths() == 2) starting.insert(sim.disk(0).size() % 40);
  }
  CHECK(working.size() == 40 && starting.size() == 40);

  // For good means for good, whatever the program does, and whatever else goes on.
  for (u64 luck = 0; luck < 200; luck++) {
    World2 never({{Kill, 0, 1, kS, kNever, 0, luck}});  // Here a never flushes.
    never.run(2 * kS + kMs);
    CHECK(!never.sim.node(0) && never.sim.lives(0) == 1);
    World2 busy({{Slow, 1, 0, 0, kSec, 3 * kMs, 1}, {Kill, 1, 0, kS, kNever, 0, luck}});  // b always has work, and makes no calls.
    busy.run(2 * kS + 10 * kMs);
    CHECK(!busy.sim.node(1) && busy.sim.lives(1) == 1);
  }
  World2 behind({hit(Freeze, 0, kS / 2, kSec, 0, true), hit(Kill, 0, kS, kNever)});  // A freeze is still waiting for a flush.
  behind.run(2 * kS);
  CHECK(!behind.sim.node(0));
  // Of two at once the longer one counts, whichever came first.
  for (i64 one : {2 * kS, 4 * kS}) {
    World2 longer({hit(Kill, 0, kS, one), hit(Kill, 0, kS + 1, 6 * kS - one)}), forever({hit(Kill, 0, kS, one), hit(Power, 0, kS + 1, kNever)});
    longer.run(4 * kS - 1), forever.run(kSec);
    CHECK(!longer.sim.node(0) && !forever.sim.node(0));
    longer.run(5 * kS);
    CHECK(longer.sim.node(0));
  }

  // wake() is never early, on a fast clock or a slow machine, and still comes.
  for (u64 seed = 1; seed <= 50; seed++) {
    Seen a;
    Sim sim(seed, {{Slow, 1, 0, 0, kSec, 3 * kMs, 1}, {Drift, 1, 0, 0, kSec, 100'000, 1}, {Cut, 0, 1, kSec, 2 * kSec, 0, 1}});
    sim.add("a", [&] { return std::make_unique<Probe>(a, true); });
    sim.add("sleeper", [] { return std::make_unique<Sleeper>(); });
    while (sim.step(2 * kSec)) {}
    CHECK(sim.node<Sleeper>(1)->early <= 0 && sim.node<Sleeper>(1)->wakes > 10);
  }
  return 0;
}

// What a seed is turned into.
int chances() {
  Plan plan;
  plan.stays_dead = 500;
  plan.mortal = 0b011;
  size_t all = 0, kills = 0, at_flush = 0, deep = 0, good = 0, follow = 0, together = 0;
  std::array<size_t, kTroubles> kinds{};
  for (u64 seed = 1; seed <= 2000; seed++) {
    auto faults = make_faults(seed, plan, 3);
    size_t for_good = 0;
    for (auto& f : faults) {
      CHECK(f.at >= 0 && f.at < plan.active && f.until > f.at && f.a != f.b && (f.what < Kill || f.a < 2));
      CHECK(f.until <= plan.active || (f.until == kNever && (f.what == Kill || f.what == Power)));
      kinds[f.what]++, all++;
      for_good += f.until == kNever;
      if (f.what >= Kill && f.what <= Freeze) kills++, at_flush += f.at_flush, deep += f.calls_later >= 64;
      auto soon = [&](i64 after) { return f.at >= after && f.at - after < 64 * kMs; };
      follow += std::any_of(faults.begin(), faults.end(), [&](auto& x) { return &x != &f && x.a == f.a && x.until != kNever && soon(x.until); });
      together += std::any_of(faults.begin(), faults.end(), [&](auto& x) { return &x != &f && soon(x.at); });
    }
    CHECK(for_good <= 1);
    good += for_good;
  }
  for (size_t n : kinds) CHECK(n > all / 50);
  CHECK(at_flush > kills / 5 && at_flush < kills / 3 && deep > kills / 20 && good > 500);
  // By chance alone, 1 in 100 would follow another fault on their machine and 4 in
  // 100 would start just after another one.
  CHECK(follow > all / 6 && together > all / 5);
  plan.stays_dead = 0;
  for (u64 seed = 1; seed <= 2000; seed++)
    for (auto& f : make_faults(seed, plan, 3)) CHECK(f.until != kNever);
  return 0;
}

Scenario talk(std::string name, std::function<void(Sim&)> judge) {
  Scenario s{std::move(name), 2, {}, {}, {}};
  s.plan.active = kSec;
  s.body = [judge](Sim& sim) {
    std::array<Seen, 2> seen;
    sim.add("a", [&] { return std::make_unique<Probe>(seen[0], true); });
    sim.add("b", [&] { return std::make_unique<Probe>(seen[1], false); });
    while (sim.step(2 * kSec)) {}
    judge(sim);
  };
  return s;
}
Scenario needs_two() {
  return talk("needs two faults", [](Sim& sim) { sim.check(sim.lives(1) < 2 || !sim.counts().faults[Cut], "both happened"); });
}
Scenario leaks() {  // Its nodes read something real.
  Scenario s{"reads something real", 2, {}, {}, {}};
  s.body = [](Sim& sim) {
    struct Leak : Node {
      void start(World& w, std::string_view) override {
        static std::atomic<u64> real{0};
        w.send(0, std::to_string(real++));
      }
      void receive(World&, NodeId, std::string_view) override {}
      void wake(World&) override {}
    };
    for (int i = 0; i < 2; i++) sim.add("leak", [] { return std::make_unique<Leak>(); });
    while (sim.step(kSec)) {}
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
  Tally a = search(needs_two(), 1, 5000, 1), b = search(needs_two(), 1, 5000, 8);
  CHECK(!a.failure.empty() && a.failed_seed == b.failed_seed && a.failure == b.failure);
  CHECK(search(leaks(), 1, 200, 2).failure == "the same seed gave two different runs");
  return 0;
}

int shrinks() {
  Scenario s = needs_two();
  Tally t = search(s, 1, 5000, 8);
  auto all = faults_of(s, t.failed_seed);
  Shrunk k = shrink(s, t.failed_seed, all, t.failure);
  CHECK(k.faults.size() == 2 && k.shortest && (k.faults[0].what == Cut) != (k.faults[1].what == Cut));
  CHECK(run_once(s, t.failed_seed, k.faults).failure == t.failure);
  for (auto& f : k.faults) CHECK(f.until - f.at < 5 * kMs);  // Shorter ones do not fail. b must miss a message.
  // Too many to try every choice: still cut down, but nothing is claimed.
  std::vector<Fault> many(21, {Repeat, 0, 1, 0, kSec, 500, 1});
  many.push_back({Cut, 0, 1, kS, 2 * kS, 0, 1}), many.push_back(hit(Kill, 1, 3 * kS, 4 * kS));
  k = shrink(s, 1, many, "both happened");
  CHECK(k.faults.size() == 2 && !k.shortest);

  // Fails with a Cut, a Repeat and a Delay together, or a Slow alone. Dropping one
  // at a time, last one first, stops at the three. A Cut alone fails another way.
  Scenario trap = talk("a trap", [](Sim& sim) {
    auto n = sim.counts().faults;
    int three = !!n[Cut] + !!n[Repeat] + !!n[Delay];
    sim.check(three != 3 && !(n[Slow] && !three), "this one");
    sim.check(three != 1 || !n[Cut], "another");
  });
  std::vector<Fault> four{{Cut, 0, 1, kS, 2 * kS, 0, 1}, {Repeat, 0, 1, 0, kSec, 999, 1}, {Delay, 0, 1, 0, kSec, kMs, 1}, {Slow, 0, 1, 0, kSec, kMs, 1}};
  k = shrink(trap, 1, four, "this one");
  CHECK(k.faults.size() == 1 && k.faults[0].what == Slow && k.shortest);
  CHECK(!shrink(trap, 1, four, "this one", 6).shortest);       // Gave up before trying them all.
  CHECK(!shrink(trap, 1, four, "something else").shortest);    // Never failed that way.
  // Every list fails when a node is not repeatable, so the shortest has nothing in it.
  k = shrink(leaks(), 1, {hit(Kill, 0, kS, 2 * kS)}, "the same seed gave two different runs");
  CHECK(k.faults.empty() && k.shortest);
  return 0;
}

// The exit code of a whole program that explores `s`.
int explored(const Scenario& s, std::vector<const char*> args) {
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
int options() {
  Scenario good = talk("fine", [](Sim&) {}), bad = talk("broken", [](Sim& sim) { sim.check(false, "broken"); });
  CHECK(explored(good, {"--runs", "100"}) == 0 && explored(bad, {"--runs", "100"}) == 1);
  CHECK(explored(bad, {"--first", "0", "--runs", "1"}) == 1 && explored(bad, {"--seed", "0"}) == 1);
  CHECK(explored(leaks(), {"--seed", "1"}) == 1);
  // Looking at nothing is not a pass.
  CHECK(explored(good, {"--threads", "0"}) == 2 && explored(good, {"--runs", "0"}) == 2 && explored(good, {"--runs"}) == 2);
  return 0;
}
}  // namespace

int main() {
  name_seed_on_crash();
  int bad = links() + storage() + machines() + moments() + chances() + repeatable() + shrinks() + options();
  if (!bad) printf("simulator checks passed\n");
  return bad;
}
