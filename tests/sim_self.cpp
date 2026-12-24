// Checks the simulator itself: a pretend world that skips a fault would make
// every other result here worthless.
//
// tests/sim_planted.py breaks the simulator in one place at a time and runs this
// file, which has to fail each time. Every promise in the comments of node.hpp and
// the sim headers has a check here and at least one such break there.
#include <sys/wait.h>

#include <map>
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
  std::set<NodeId> from;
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
  void receive(World&, NodeId from, std::string_view m) override { seen.got.emplace_back(m), seen.from.insert(from); }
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
  int many;
  explicit Burst(int n) : many(n) {}
  void start(World& w, std::string_view) override {
    for (int i = 0; i < many; i++) w.send(1, std::to_string(i));
  }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World&) override {}
};

int links() {
  World2 calm({});
  calm.run(kSec);
  CHECK(calm.a.got.empty() && calm.b.got.size() > 850 && calm.sim.counts().lost == 0 && calm.b.from == std::set<NodeId>{0});
  for (size_t i = 0; i < calm.b.got.size(); i++) CHECK(calm.b.got[i] == std::to_string(i + 1));  // Each one, in order and not altered.
  for (int many : {100, 5000}) {
    Seen in_order;
    Sim burst(1, {{Slow, 1, 0, 0, kSec, 100 * kUs, 1}});
    burst.add("burst", [&] { return std::make_unique<Burst>(many); });
    burst.add("b", [&] { return std::make_unique<Probe>(in_order, false); });
    while (burst.step(kSec)) {}
    size_t got = in_order.got.size();
    CHECK((many == 100 ? got == 100 : got >= 4096 && got < 4100) && strays(in_order.got) == 0);  // Those that find no room are lost.
  }
  World2 lossy({{Lose, 0, 1, 0, kSec, 500, 1}});
  lossy.run(kSec);
  CHECK(lossy.b.got.size() > 350 && lossy.b.got.size() < 550 && strays(lossy.b.got) == 0);
  World2 again({{Repeat, 0, 1, 0, kSec, 999, 1}});
  again.run(kSec);
  CHECK(again.b.got.size() > 1700 && strays(again.b.got) > 100);  // The second one takes its own time.
  World2 late({{Delay, 0, 1, 0, kSec, 10 * kMs, 1}});
  late.run(kSec);
  CHECK(strays(late.b.got) > 100);
  World2 wrong_way({{Cut, 1, 0, 0, kSec, 0, 1}});
  wrong_way.run(kSec);
  CHECK(wrong_way.b.got.size() == calm.b.got.size() && wrong_way.sim.counts().faults[Cut] == 0);  // It changed nothing, so it does not count.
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
  // What was sent is on its way, whatever happens to the sender.
  World2 orphans({{Delay, 0, 1, 0, kSec, 50 * kMs, 1}, hit(Power, 0, kS, kNever)});
  orphans.run(kS + kUs);
  CHECK(!orphans.sim.node(0) && orphans.b.got.size() < orphans.a.wakes.size());
  orphans.run(kSec);
  CHECK(orphans.b.got.size() == orphans.a.wakes.size());
  return 0;
}

// The messages from a that a fault loses must be the same ones when another fault
// is left out, and when another link carries more or less. Cutting a failure down
// depends on it.
int independent() {
  auto lost = [](std::vector<Fault> faults, NodeId to_b) {
    std::string trace;
    Seen seen;
    Sim sim(7, std::move(faults), &trace);
    for (const char* name : {"a", "b"}) sim.add(name, [&] { return std::make_unique<Probe>(seen, true); });  // b sends to itself.
    sim.describe = [](std::string_view) { return "x"; };
    while (sim.step(kSec)) {}
    std::vector<std::string> out;
    for (auto line : lines_by_time(trace))
      if (line.find(to_b ? "  b  " : "  a  ") != line.npos && line.find("lost,") != line.npos) out.emplace_back(line);
    return out;
  };
  Fault half{Lose, 0, 1, 0, kSec, 500, 3}, own{Lose, 1, 1, 0, kSec, 500, 4}, dead = hit(Kill, 1, kS, kNever);
  auto alone = lost({half}, 0);
  CHECK(alone.size() > 350 && alone == lost({own, half}, 0) && alone == lost({dead, half}, 0) && alone == lost({dead, own, half}, 0));
  CHECK(lost({own}, 1).size() > 350 && lost({own}, 1) == lost({half, own}, 1));
  // Two of the same kind do not hit the same messages.
  Fault other = half;
  other.luck = 5;
  size_t both = lost({half, other}, 0).size();
  CHECK(both > alone.size() * 5 / 4 && both < alone.size() * 7 / 4);
  // Of all the questions a fault's luck answers, no answer says anything about another.
  std::map<std::string, std::array<size_t, 16>> pairs;
  for (u64 luck = 1; luck <= 40'000; luck++) {
    Fault f{Power, 0, 1, 0, kSec, 0, luck};
    std::string disk(4096, 'x'), holes = disk;
    f.left = CutShort, lose_unflushed(disk, 0, f);
    f.left = WithHoles, lose_unflushed(holes, 0, f);
    f.left = Fault{Power, 0, 1, 0, kSec, 0, luck}.left;
    size_t left = f.left, cut = disk.size() % 4, hole = size_t(!holes[0]) * 2 + !holes[512];
    pairs["left, cut"][left * 4 + cut]++, pairs["left, holes"][left * 4 + hole]++, pairs["cut, holes"][cut * 4 + hole]++;
    if (f.at_flush) pairs["at a flush, left"][left]++, pairs["at a flush, cut"][cut]++, pairs["at a flush, holes"][hole]++;
    if (f.calls_later < 8) continue;
    size_t place = f.calls_later % 4, size = std::bit_width(f.calls_later) % 4;
    pairs["place, left"][place * 4 + left]++, pairs["place, cut"][place * 4 + cut]++, pairs["place, holes"][place * 4 + hole]++;
    pairs["size, left"][size * 4 + left]++, pairs["size, cut"][size * 4 + cut]++, pairs["size, holes"][size * 4 + hole]++, pairs["size, place"][size * 4 + place]++;
  }
  for (auto& [name, cell] : pairs) {
    size_t all = 0, cells = name[0] == 'a' ? 4 : 16;
    for (size_t n : cell) all += n;
    for (size_t i = 0; i < cells; i++)
      if (cell[i] < all / cells * 3 / 4) return fprintf(stderr, "%s:%d: %s, cell %zu has %zu of %zu\n", __FILE__, __LINE__, name.c_str(), i, cell[i], all), 1;
  }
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
  // Exactly at the chosen call. a appends, then sends, in every wake.
  for (u32 calls = 1; calls < 9; calls++) {
    World2 k({hit(Kill, 0, kS, 2 * kS, calls)});
    size_t lines = 0;
    while (k.sim.step(kS)) lines = k.sim.disk(0).size() / 16;
    k.run(2 * kS - 1);
    CHECK(!k.sim.node(0) && k.sim.disk(0).size() / 16 == lines + (calls + 1) / 2 && k.sim.counts().messages == lines + calls / 2);
  }
  // Just before a flush, so nothing is safe yet. The last look still sees it all.
  Fault before = hit(Power, 0, 0, kS, 0, true);
  before.left = Nothing;
  World2 unsafe({before}, true);
  size_t had = 0;
  unsafe.sim.before_loss = [&](NodeId who) { had = who == 0 ? unsafe.sim.disk(0).size() : 0; };
  unsafe.run(2 * kS);
  CHECK(had == 50 * 16 && unsafe.a.stored.size() == 2 && unsafe.a.stored[1].empty());
  // What survived one loss is really on the disk, and the next loss cannot take it.
  for (u64 luck = 0; luck < 100; luck++) {
    World2 twice({{Power, 0, 1, kS, 3 * kS, 0, luck, false, 0}, {Power, 0, 1, 2 * kS, 3 * kS, 0, luck + 1000, false, 0}});
    twice.run(kS + kMs);
    std::string first(twice.sim.disk(0));
    twice.run(3 * kS - 1);
    CHECK(twice.sim.deaths() == 2 && twice.sim.disk(0) == first);
  }
  World2 mended({hit(Kill, 0, kS, 2 * kS)}, false, nullptr, 7, [](std::string_view s) { return std::min<size_t>(s.size(), 10); });
  mended.run(3 * kS);
  CHECK(mended.a.stored.size() == 2 && mended.a.stored[1] == "0123456789");
  return 0;
}

struct Nap : Node {  // Sleeps half a second, once.
  i64 due = 0, late = 0;
  bool woken = false;
  void start(World& w, std::string_view) override { w.wake_at(due = w.now() + 5 * kS); }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World& w) override { woken = true, late = w.now() - due; }
};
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
  // Each drift lasts until its own end, whatever ends or dies in between.
  for (auto& other : {Fault{Drift, 0, 1, kS, 3 * kS, 50'000, 1}, hit(Power, 0, 3 * kS, 4 * kS)}) {
    World2 two({other, {Drift, 0, 1, 2 * kS, kSec, 100'000, 1}});
    two.run(5 * kS);
    i64 then = two.a.wakes.back();
    two.run(9 * kS);
    CHECK(std::abs(two.a.wakes.back() - then - 440 * kMs) < 3 * kMs);
  }
  // A drift that begins while a node sleeps moves its alarm, forwards or back.
  for (i64 ppm : {100'000, -100'000}) {
    Seen a;
    Sim nap(1, {{Drift, 1, 0, kS, 9 * kS, ppm, 1}});
    nap.add("a", [&] { return std::make_unique<Probe>(a, false); });
    nap.add("nap", [] { return std::make_unique<Nap>(); });
    while (nap.step(kSec)) {}
    CHECK(nap.node<Nap>(1)->woken && nap.node<Nap>(1)->late >= 0 && nap.node<Nap>(1)->late < 200 * kUs);
  }
  // A program that comes back finds the clock where it should be. A machine does not.
  World2 program({hit(Kill, 0, kS, 2 * kS)}), machine({hit(Power, 0, kS, 2 * kS)});
  program.run(kSec), machine.run(kSec);
  CHECK(program.sim.lives(0) == 2 && widest(program.a.wakes) < 110 * kMs);
  CHECK(machine.sim.lives(0) == 2 && widest(machine.a.wakes) > kSec);
  return 0;
}

// Makes 40 calls in its start and in each wake.
struct Long : Node {
  i64 start_took = 0;
  void start(World& w, std::string_view) override {
    i64 began = w.now();
    wake(w), start_took = w.now() - began;
  }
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
  // A freeze that comes while it is down does the same, unless it is over by then.
  for (u32 calls = 0; calls < 40; calls++)
    for (i64 until : {8 * kS, 2 * kS}) {
      Sim sim(1, {hit(Kill, 0, kS, 3 * kS), hit(Freeze, 0, kS + kMs, until, calls)});
      for (int i = 0; i < 2; i++) sim.add("long", [] { return std::make_unique<Long>(); });
      while (sim.step(kSec)) {}
      CHECK(sim.lives(0) == 2 && sim.node<Long>(0)->start_took == (until == 8 * kS ? 5 * kS : 0) && sim.counts().faults[Freeze] == (until == 8 * kS));
    }
  // Nor does it strike late when it waits for a flush that comes after its end.
  World2 over({hit(Freeze, 0, 10 * kMs, 20 * kMs, 0, true)}, true);
  over.run(kSec);
  CHECK(over.a.longest == 50 * kUs && over.sim.counts().faults[Freeze] == 0);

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
  size_t all = 0, kills = 0, at_flush = 0, deep = 0, soon_after = 0, brief = 0, cables = 0, good = 0, follow = 0, together = 0, most = 0, one_kind = 0;
  std::array<size_t, kTroubles> kinds{};
  for (u64 seed = 1; seed <= 2000; seed++) {
    auto faults = make_faults(seed, plan, 3);
    size_t for_good = 0;
    most = std::max(most, faults.size());
    one_kind += faults.size() > 3 && std::all_of(faults.begin(), faults.end(), [&](auto& f) { return f.what == faults[0].what; });
    for (auto& f : faults) {
      CHECK(f.at >= 0 && f.at < plan.active && f.until > f.at && f.a != f.b && (f.what < Kill || f.a < 2));
      CHECK(f.until <= plan.active || (f.until == kNever && (f.what == Kill || f.what == Power)));
      kinds[f.what]++, all++;
      for_good += f.until == kNever;
      if (f.what >= Kill && f.what <= Freeze) kills++, at_flush += f.at_flush, deep += f.calls_later >= 64, soon_after += !f.at_flush && f.calls_later < 4;
      CHECK(f.b != kAnyone || f.what < Kill);
      cables += f.b == kAnyone, brief += f.until - f.at < 2 * kMs;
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
  CHECK(soon_after > kills / 5 && brief > all / 4 && cables > all / 10 && cables < all / 4 && most == 10 && one_kind > 10);
  Plan narrow;
  narrow.most = 3, narrow.kinds = 1u << Lose | 1u << Power | 1u << Drift, narrow.longest = kUs, narrow.max_drift = 5, narrow.mortal = 0b100;
  i64 slowest = 0, fastest = 0;
  std::set<Trouble> used;
  for (u64 seed = 1; seed <= 2000; seed++) {
    auto faults = make_faults(seed, narrow, 3);
    CHECK(faults.size() <= 3);
    for (auto& f : faults) {
      CHECK((narrow.kinds >> f.what & 1) && f.until - f.at <= 101 * kUs && (f.what == Lose || f.a == 2));
      used.insert(f.what);
      if (f.what == Drift) slowest = std::min(slowest, f.amount), fastest = std::max(fastest, f.amount);
    }
  }
  CHECK(used.size() == 3 && slowest == -5 && fastest == 5);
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

Scenario of(std::string name, std::function<void(Sim&)> body) { return {std::move(name), 2, {}, std::move(body), {}}; }
// Whatever stops a run must be reported as a failure, with a story that ends there.
int reports() {
  struct Bad : Node {
    Sim& sim;
    int how;
    Bad(Sim& s, int h) : sim(s), how(h) {}
    void start(World& w, std::string_view) override { w.wake_at(w.now() + kMs); }
    void receive(World&, NodeId, std::string_view) override {}
    void wake(World& w) override {
      i64 mine = w.now(), real = sim.time();
      if (how == 0) throw std::runtime_error("no");
      if (how == 1) return w.wake_at(w.now());
      if (how == 2) return w.send(2, "x");
      w.append("x"), w.append("x");
      sim.check(w.now() - mine == sim.time() - real && sim.time() == kS, "the true time stood still");
      sim.check(false, "after a freeze");
      w.append("x"), w.send(1, "x");
    }
  };
  constexpr std::array<const char*, 4> say{"a node threw: no", "it never settles: too many events", "sent to a node that does not exist", "after a freeze"};
  for (int how = 0; how < 4; how++) {
    std::string trace;
    Sim sim(1, {hit(Freeze, 0, kMs, kS, 1)}, &trace);
    sim.most_events = 1000;
    sim.add("bad", [&] { return std::make_unique<Bad>(sim, how); });
    sim.add("b", [] { return std::make_unique<Burst>(0); });
    while (sim.step(kSec)) {}
    CHECK(sim.failure() == say[size_t(how)] && !sim.step(2 * kSec));
    auto lines = lines_by_time(trace);
    CHECK(lines.back().find("FAILED: " + sim.failure()) != std::string_view::npos && (how != 3 || lines.back().starts_with("   0.100000 s")));
  }
  bool refused = false;
  try {
    World2({hit(Kill, 2, 0, kS)}).run(kS);
  } catch (const std::logic_error&) {
    refused = true;
  }
  CHECK(refused);
  Fault lost = hit(Power, 1, kS, 2 * kS, 0, true);
  lost.left = Nothing;
  CHECK(describe_fault(lost) == "at 0.100000 s for 100.000000 ms, lose machine, node 1, just before flush 1 from then, leaves nothing of what was not flushed");
  CHECK(!run_once(of("empty", [](Sim&) {}), 1, {}).failure.empty());  // A body that forgot to step.
  return 0;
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
  for (u64 seed = 1; seed < a.failed_seed; seed++) CHECK(run_once(needs_two(), seed, faults_of(needs_two(), seed)).failure.empty());  // It is the first.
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
  // Too many to try every choice: still cut down, but nothing is claimed.
  std::vector<Fault> many(21, {Repeat, 0, 1, 0, kSec, 500, 1});
  many.push_back({Cut, 0, 1, kS, 2 * kS, 0, 1}), many.push_back(hit(Kill, 1, 3 * kS, 4 * kS));
  k = shrink(s, 1, many, "both happened");
  CHECK(k.faults.size() == 2 && !k.shortest);
  for (auto& f : k.faults) CHECK(f.until - f.at < 5 * kMs);  // From 100 ms. They cannot be much shorter, as a has to send something in the cut.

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

// The exit code of a whole program that explores `s`, and what it printed.
int explored(const Scenario& s, std::vector<const char*> args, std::string* printed = nullptr) {
  fflush(stdout);
  FILE* out = tmpfile();
  pid_t child = fork();
  if (!child) {
    if (!out || dup2(fileno(out), 1) < 0 || dup2(1, 2) < 0) _exit(99);
    args.insert(args.begin(), "sim");
    int code = explore(s, Options(int(args.size()), const_cast<char**>(args.data())));
    fflush(stdout);
    _exit(code);
  }
  int status = 0;
  waitpid(child, &status, 0);
  if (printed) {
    printed->resize(size_t(lseek(fileno(out), 0, SEEK_END)));
    if (pread(fileno(out), printed->data(), printed->size(), 0) < 0) printed->clear();
  }
  fclose(out);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
int options() {
  Scenario good = talk("fine", [](Sim&) {}), bad = talk("broken", [](Sim& sim) { sim.check(false, "broken"); });
  CHECK(explored(good, {"--runs", "100"}) == 0 && explored(bad, {"--runs", "100"}) == 1);
  CHECK(explored(bad, {"--first", "0", "--runs", "1"}) == 1 && explored(bad, {"--seed", "0"}) == 1);
  CHECK(explored(leaks(), {"--seed", "1"}) == 1);
  // Looking at nothing is not a pass.
  CHECK(explored(good, {"--threads", "0"}) == 2 && explored(good, {"--runs", "0"}) == 2 && explored(good, {"--runs"}) == 2);
  // Nor is looking at less than was asked for: a number is all digits or it is refused.
  for (const char* odd : {"-1", "1e6", "5,000", "", " 5", "0x10", "18446744073709551615"}) CHECK(explored(good, {"--runs", odd}) == 2 && explored(good, {"--first", odd}) == 2);
  CHECK(explored(good, {"--run", "5"}) == 2);
  std::string text;
  Options o(0, nullptr);
  o.runs = 1000;
  CHECK(search(good, o.first, o.runs, 3).runs == 1000);
  // --seed tells the whole story. A crash names its seed.
  CHECK(explored(good, {"--seed", "5"}, &text) == 0 && text.find("passed") != text.npos && text.find("a         wakes") != text.npos);
  CHECK(explored(bad, {"--seed", "5"}, &text) == 1 && text.find("no shorter list fails") != text.npos);
  Scenario crash = of("crash", [](Sim& sim) { if (sim.seed() == 77) raise(SIGSEGV); sim.add("a", [] { return std::make_unique<Burst>(0); }), sim.step(kSec); });
  CHECK(explored(crash, {"--first", "77", "--runs", "1"}, &text) != 0 && text.find("crashed while running seed 00000000000000000077") != text.npos);
  return 0;
}
}  // namespace

int main() {
  name_seed_on_crash();
  int bad = links() + independent() + storage() + machines() + moments() + chances() + reports() + repeatable() + shrinks() + options();
  if (!bad) printf("simulator checks passed\n");
  return bad;
}
