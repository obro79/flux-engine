// What the third review of the simulator found. Parts 1 to 4 fail on 8b202c9.
// Part 5 passes there: it checks promises that could be broken without sim_self,
// sim_attack or sim_log noticing. The exit code is the number of parts that failed.
//   build/sim_third
#include <sys/wait.h>

#include <map>
#include <set>

#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;

namespace {
int bad = 0;
void verdict(bool ok, const char* what) { printf("%s  %s\n", ok ? "ok    " : "FAILED", what), bad += !ok; }

// Wakes every millisecond, stores a line, sends it to node 1. Notes the true time
// and its own time before and after.
struct Worker : Node {
  struct Look {
    i64 real, own;
  };
  Sim& sim;
  std::vector<Look>& seen;
  int flush_every;
  int n = 0;
  Worker(Sim& s, std::vector<Look>& v, int f = 0) : sim(s), seen(v), flush_every(f) {}
  void look(World& w) { seen.push_back({sim.time(), w.now()}); }
  void start(World& w, std::string_view) override { w.append("0123456789abcdef"), look(w), w.wake_at(w.now() + kMs); }
  void receive(World& w, NodeId, std::string_view) override { look(w); }
  void wake(World& w) override {
    look(w);
    w.append("0123456789abcdef");
    if (flush_every && ++n % flush_every == 0) w.flush();
    w.send(1, "x");
    look(w);
    w.wake_at(w.now() + kMs);
  }
};
struct Run {
  std::array<std::vector<Worker::Look>, 2> seen;
  std::string trace;
  Sim sim;
  Run(std::vector<Fault> faults, int flush_every = 0, std::function<size_t(std::string_view)> mend = {}) : sim(3, std::move(faults), &trace) {
    sim.add("a", [this, flush_every] { return std::make_unique<Worker>(sim, seen[0], flush_every); }, std::move(mend));
    sim.add("b", [this] { return std::make_unique<Worker>(sim, seen[1]); });
  }
  void run(i64 until) {
    while (sim.step(until)) {}
  }
  bool worked(i64 from, i64 to) const {  // Did a do anything between these two moments?
    return std::any_of(seen[0].begin(), seen[0].end(), [&](auto& x) { return x.real > from && x.real < to; });
  }
};
Fault hit(Trouble what, i64 at, i64 until, u32 calls_later = 0, bool at_flush = false) { return {what, 0, 1, at, until, 0, 1, at_flush, calls_later}; }

// 1. A freeze that is told in the story and counted has to be one. When it still
// waits for its moment and a second fault comes, it "happens at once" and is then
// taken back by the second one. A freeze that waits for a restart is forgotten.
void freezes() {
  bool ok = true;
  for (Trouble next : {Freeze, Kill, Power}) {
    Run r({hit(Freeze, 10 * kMs, 500 * kMs, 0, true), hit(next, 20 * kMs, 30 * kMs)});
    r.run(kSec);
    bool early = r.worked(31 * kMs, 499 * kMs);
    printf("  frozen until 500 ms, then a second fault (%s) from 20 to 30 ms: %llu freezes counted, %s\n", kTroubleName[next],
           (unsigned long long)r.sim.counts().faults[Freeze], early ? "but it works from 30 ms on" : "and it stays frozen");
    ok &= !early;
  }
  Run r({hit(Kill, 10 * kMs, 100 * kMs), hit(Freeze, 20 * kMs, 500 * kMs), hit(Kill, 30 * kMs, 40 * kMs)});
  r.run(kSec);
  printf("  down until 100 ms, frozen from 20 to 500 ms, a kill at 30 ms that changes nothing: %s\n", r.worked(101 * kMs, 499 * kMs) ? "the freeze is forgotten" : "it stays frozen");
  verdict(ok && !r.worked(101 * kMs, 499 * kMs), "1. a freeze lasts until its end, whatever comes after it");
}

// 2. A frozen node's later lines are already written when another one fails.
void story() {
  Run r({hit(Freeze, 10 * kMs, 500 * kMs, 1)});
  while (r.sim.step(kSec)) r.sim.check(r.sim.time() < 20 * kMs, "broken");
  auto last = lines_by_time(r.trace).back();
  printf("  it failed at 20 ms. The last line of the story: %.*s\n", int(last.size()), last.data());
  verdict(last.find("FAILED") != last.npos, "2. the story ends where it failed");
}

// 3. What a drift adds to a clock may not depend on whether the machine is frozen.
void drift() {
  auto gained = [](std::vector<Fault> f) {
    Run with(f), without({});
    with.run(1500 * kMs), without.run(1500 * kMs);
    auto ahead = [](Run& r) { return r.seen[0].back().own - r.seen[0][0].own - (r.seen[0].back().real - r.seen[0][0].real); };
    return double(ahead(with) - ahead(without)) / 1e6;
  };
  Fault frozen = hit(Freeze, 200 * kMs, 900 * kMs), ends_inside{Drift, 0, 1, 100 * kMs, 300 * kMs, 100'000, 1}, inside{Drift, 0, 1, 300 * kMs, 800 * kMs, 100'000, 1};
  double a = gained({ends_inside}), b = gained({ends_inside, frozen}), c = gained({inside}), d = gained({frozen, inside});
  printf("  a clock 10%% fast from 100 to 300 ms gains %.1f ms, and %.1f ms if it is frozen from 200 to 900\n", a, b);
  printf("  a clock 10%% fast from 300 to 800 ms gains %.1f ms, and %.1f ms if it is frozen from 200 to 900\n", c, d);
  verdict(std::abs(a - b) < 1 && std::abs(c - d) < 1, "3. a drift lasts from its start to its end");
}

// 4. A node that calls itself for ever has to end the program and name its seed.
[[gnu::noinline]] int deeper(volatile int* n) {
  volatile char room[1000];
  room[size_t(*n) % 1000] = 1;
  return *n < 0 ? 0 : deeper(n) + room[1];
}
void crash() {
  struct Deep : Node {
    void start(World& w, std::string_view) override { w.wake_at(w.now()); }
    void receive(World&, NodeId, std::string_view) override {}
    void wake(World&) override {
      volatile int n = 1;
      n = deeper(&n);
    }
  };
  Scenario s{"runs out of stack", 1, {}, {}, {}};
  s.body = [](Sim& sim) {
    sim.add("deep", [] { return std::make_unique<Deep>(); });
    while (sim.step(kSec)) {}
  };
  FILE* out = tmpfile();
  fflush(stdout);
  pid_t child = fork();
  if (!child) {
    if (!out || dup2(fileno(out), 1) < 0 || dup2(1, 2) < 0) _exit(99);
    signal(SIGALRM, SIG_DFL), alarm(20);
    for (int sig : {SIGSEGV, SIGBUS}) signal(sig, SIG_DFL);
    name_seed_on_crash();
    search(s, 77, 1, 1);
    _exit(0);
  }
  int status = 0;
  waitpid(child, &status, 0);
  std::string said(1000, ' ');
  ssize_t n = pread(fileno(out), said.data(), said.size(), 0);
  said.resize(size_t(std::max<ssize_t>(n, 0)));
  fclose(out);
  bool hung = WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM;
  printf("  a node that runs out of stack: %s, its seed is %s\n", hung ? "no end after 20 s" : "the program ends", said.find("seed 00000000000000000077") != said.npos ? "named" : "not named");
  verdict(!hung && said.find("seed 00000000000000000077") != said.npos, "4. a crash ends the program and names its seed");
}

// 5. True today, but nothing noticed when they were broken.
int promises() {
#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "  %s:%d: %s\n", __FILE__, __LINE__, #x), 0; \
  } while (0)
  // What a node does after a freeze in the middle of its work happens after it:
  // its messages leave then, meet the faults of then, and nothing is done before.
  // Calls in a wake: append, send. So it freezes just before its first send.
  for (i64 cut_until : {20 * kMs, 600 * kMs}) {
    Run r({hit(Freeze, 10 * kMs, 500 * kMs, 1), {Cut, 0, 1, cut_until - 20 * kMs, cut_until, 0, 1}});
    r.run(505 * kMs);
    CHECK(!r.worked(12 * kMs, 500 * kMs - 1));
    auto got = [&](i64 from, i64 to) {
      size_t n = 0;
      for (auto line : lines_by_time(r.trace)) {
        double t = atof(std::string(line.substr(0, 11)).c_str()) * 1e9;
        n += line.find("  b         gets from a") != line.npos && t >= double(from) && t < double(to);
      }
      return n;
    };
    CHECK(got(12 * kMs, 500 * kMs) == 0);
    CHECK(got(500 * kMs, 505 * kMs) == 5 || cut_until > 500 * kMs);
    for (size_t i = 1; i < r.seen[0].size(); i++) CHECK(r.seen[0][i].real >= r.seen[0][i - 1].real);
  }
  Run judged({hit(Freeze, 10 * kMs, 500 * kMs, 1), {Cut, 0, 1, 400 * kMs, 600 * kMs, 0, 1}});  // The cut begins while it is frozen.
  judged.run(505 * kMs);
  CHECK(judged.sim.counts().lost >= 5);
  CHECK(judged.sim.counts().lost == size_t(std::count_if(judged.seen[0].begin(), judged.seen[0].end(), [](auto& x) { return x.real >= 500 * kMs; }) + 1) / 2);
  // The same for b, which gets messages from a while it is frozen. And its clock
  // never goes back, also when a drift begins meanwhile.
  for (i64 ppm : {100'000, -100'000}) {
    Run r({{Freeze, 1, 0, 10 * kMs, 500 * kMs, 0, 1, false, 1}, {Drift, 1, 0, 100 * kMs, kSec, ppm, 1}});
    r.run(kSec);
    auto& b = r.seen[1];
    CHECK(std::none_of(b.begin(), b.end(), [](auto& x) { return x.real > 12 * kMs && x.real < 500 * kMs; }));
    for (size_t i = 1; i < b.size(); i++) CHECK(b[i].own >= b[i - 1].own && b[i].real >= b[i - 1].real);
  }
  // "Just before flush 3 from then" is the third one.
  for (u32 flushes = 0; flushes < 4; flushes++) {
    Run r({hit(Kill, 0, kSec, flushes, true)}, 1);
    r.run(500 * kMs);
    CHECK(!r.sim.node(0) && r.sim.disk(0).size() == 16 * (flushes + 2));
  }
  // One wake() for one wake_at(), also when several ring while the node is busy.
  struct Once : Node {
    int &rang, &spare;
    bool waiting = false;
    Once(int& r, int& s) : rang(r), spare(s) {}
    void start(World& w, std::string_view) override { w.wake_at(w.now()), waiting = true; }
    void receive(World& w, NodeId, std::string_view) override { w.wake_at(w.now()), waiting = true; }
    void wake(World&) override { rang++, spare += !std::exchange(waiting, false); }
  };
  int rang = 0, spare = 0;
  std::vector<Worker::Look> seen;
  Sim sim(1, {{Slow, 1, 0, 0, kSec, 3 * kMs, 1}, {Cut, 0, 1, 100 * kMs, kSec, 0, 1}});
  sim.add("worker", [&] { return std::make_unique<Worker>(sim, seen); });
  sim.add("once", [&] { return std::make_unique<Once>(rang, spare); });
  while (sim.step(kSec)) {}
  CHECK(rang > 0 && spare == 0);
  // Holes are whole 512-byte sectors, counted from the start of the disk.
  for (u64 luck = 1; luck <= 100; luck++) {
    std::string disk(5000, 'x');
    Fault f = hit(Power, 0, kSec);
    f.luck = luck, f.left = WithHoles;
    lose_unflushed(disk, 700, f);
    for (size_t i = 701; i < disk.size(); i++) CHECK(disk[i] == disk[i - 1] || i % 512 == 0);
    CHECK(disk.find('\0') == disk.npos || disk.find('\0') >= 700);
  }
  // Cutting a damaged end off does not put the rest on the disk.
  Fault lost = hit(Power, 30 * kMs, 40 * kMs);
  lost.left = Nothing;
  Run mended({hit(Kill, 10 * kMs, 20 * kMs), lost}, 0, [](std::string_view s) { return s.size(); });
  mended.run(35 * kMs);
  CHECK(mended.sim.lives(0) == 2 && mended.sim.disk(0).empty());
  // A machine that is lost while its program is down also gets a new clock.
  Run clock({hit(Kill, 10 * kMs, 30 * kMs), hit(Power, 20 * kMs, 30 * kMs)});
  clock.run(50 * kMs);
  i64 jump = 0;
  for (size_t i = 1; i < clock.seen[0].size(); i++) jump = std::max(jump, std::abs(clock.seen[0][i].own - clock.seen[0][i - 1].own));
  CHECK(jump > kSec && clock.sim.deaths() == 2);
  Run once({hit(Kill, 10 * kMs, 30 * kMs), hit(Kill, 20 * kMs, 40 * kMs)});  // The second one only makes it longer.
  once.run(50 * kMs);
  CHECK(once.sim.deaths() == 1 && once.sim.lives(0) == 2);
  // Two runs with one digest did the same things: stored the same, at the same time.
  struct Odd : Node {
    int how;
    explicit Odd(int h) : how(h) {}
    void start(World& w, std::string_view) override { w.append(how == 1 ? "b" : "a"), w.wake_at(w.now() + (how == 2 ? 2 : 1) * kMs); }
    void receive(World&, NodeId, std::string_view) override {}
    void wake(World&) override {}
  };
  std::set<u64> digests;
  for (int how = 0; how < 3; how++) {
    Sim one(1, {});
    one.add("odd", [&] { return std::make_unique<Odd>(how); });
    while (one.step(kSec)) {}
    digests.insert(one.digest());
  }
  CHECK(digests.size() == 3);
  // Faults chosen by hand are the ones that happen. And two runs of one seed that
  // fail in two ways are not repeatable, though the nodes did the same.
  Scenario aimed{"aimed", 1, {}, {}, {}};
  aimed.body = [](Sim& run) {
    run.add("odd", [] { return std::make_unique<Odd>(0); });
    while (run.step(kSec)) {}
    run.check(run.deaths() != 1, "killed once");
  };
  aimed.aim = [](u64) { return std::vector<Fault>{{Kill, 0, 0, 10 * kMs, 20 * kMs, 0, 1, false, 0}}; };
  CHECK(search(aimed, 1, 10, 1).failure == "killed once");
  aimed.body = [n = std::make_shared<int>(0)](Sim& run) {
    run.add("odd", [] { return std::make_unique<Odd>(0); });
    while (run.step(kSec)) {}
    run.check(false, ++*n % 2 ? "one" : "two");
  };
  CHECK(search(aimed, 1, 1, 1).failure == "the same seed gave two different runs");
  // Each fault has luck of its own, and the sizes a plan may use are all used.
  std::set<u64> luck;
  std::map<std::pair<NodeId, NodeId>, size_t> links;
  size_t faults = 0, linked = 0;
  i64 worst_delay = 0, slowest = 0, last = 0, least = 1000, most = 0;
  Plan plan;
  for (u64 seed = 1; seed <= 2000; seed++)
    for (auto& f : make_faults(seed, plan, 4)) {
      faults++, luck.insert(f.luck), last = std::max(last, f.at);
      if (f.b != kAnyone && f.what < Kill) links[{f.a, f.b}]++, linked++;
      if (f.what == Delay) worst_delay = std::max(worst_delay, f.amount);
      if (f.what == Slow) slowest = std::max(slowest, f.amount);
      if (f.what == Lose) least = std::min(least, f.amount), most = std::max(most, f.amount);
    }
  CHECK(luck.size() == faults && links.size() == 12);
  for (auto& [link, n] : links) CHECK(n > linked / 24);  // Twelve links, about equally often.
  CHECK(worst_delay > 450 * kMs && slowest > 18 * kMs && least < 50 && most > 950 && last > plan.active * 9 / 10);
  return 1;
}
}  // namespace

int main() {
  freezes(), story(), drift(), crash();
  verdict(promises(), "5. promises that nothing checked");
  printf("%d parts failed\n", bad);
  return bad;
}
