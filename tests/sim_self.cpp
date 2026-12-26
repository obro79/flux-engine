// Checks the simulator itself: a pretend world that skips a fault would make
// every other result here worthless.
//
// tests/sim_planted.py breaks the simulator in one place at a time and runs this
// file, which has to fail each time.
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
  for (u64 luck = 1; luck <= 20'000; luck++) {
    Fault f{Power, 0, 1, 0, kSec, 0, luck};
    std::string disk(1024, 'x'), holes = disk;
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

// What a line does to a message, and what the other end makes of it.
int altered() {
  std::map<size_t, size_t> wrong_bits;
  std::set<size_t> places, lengths;
  const std::string sent = "0123456789abcdef";
  for (u64 luck = 0; luck < 4000; luck++) {
    const std::string got = alter(sent, luck);
    CHECK(got != sent && got.size() <= sent.size());
    if (got.size() < sent.size()) {
      CHECK(sent.starts_with(got));
      lengths.insert(got.size());
      continue;
    }
    size_t bits = 0, at = 0;
    for (size_t i = 0; i < sent.size() * 8; i++)
      if ((got[i / 8] ^ sent[i / 8]) >> i % 8 & 1) bits++, at = i;
    if (wrong_bits[bits]++, bits == 1) places.insert(at);
  }
  CHECK(places.size() == 128 && lengths.size() == 16 && wrong_bits.size() == 3 && wrong_bits.rbegin()->first == 3);
  for (auto& [bits, n] : wrong_bits) CHECK(n > 700);

  // Without a checksum it arrives as it is. The others arrive whole, and all of them in order.
  std::string trace;
  auto half = [] { return std::vector<Fault>{{Garble, 0, 1, kS, 9 * kS, 500, 1}}; };
  World2 calm({}), noisy(half(), false, &trace);
  calm.run(kSec), noisy.run(kSec);
  size_t odd = 0;
  CHECK(noisy.b.got.size() == calm.b.got.size());
  for (size_t i = 0; i < calm.b.got.size(); i++) odd += noisy.b.got[i] != calm.b.got[i];
  CHECK(odd > 300 && odd < 500 && noisy.sim.counts().altered == odd && noisy.sim.counts().faults[Garble] == 1 && noisy.sim.counts().lost == 0);
  CHECK(size_t(std::count(trace.begin(), trace.end(), '\n')) > 1000 && trace.find("sends, altered, to") != trace.npos);
  // With one, the other end drops those and no others. What is altered is all that went over the line.
  for (bool twice : {false, true}) {
    auto faults = half();
    if (twice) faults.push_back({Repeat, 0, 1, 0, kSec, 1000, 2});  // The second one is as it was sent.
    World2 checked(faults);
    size_t dropped = 0, head = 0;
    checked.sim.pack = [](NodeId from, NodeId to, std::string_view m) {
      const u32 sum = crc32(m.data(), m.size(), from * 2 + to);
      return std::string(reinterpret_cast<const char*>(&sum), 4).append(m);
    };
    checked.sim.unpack = [&](NodeId from, NodeId to, std::string& m) {
      u32 sum = 0;
      if (m.size() >= 4) memcpy(&sum, m.data(), 4), m.erase(0, 4);
      else return dropped++, false;
      head += std::find(calm.b.got.begin(), calm.b.got.end(), m) != calm.b.got.end();  // Only the checksum was hit.
      if (sum != crc32(m.data(), m.size(), from * 2 + to)) return dropped++, false;
      return true;
    };
    checked.run(kSec);
    CHECK(dropped == odd && head > odd / 4);
    std::set<std::string> got(checked.b.got.begin(), checked.b.got.end());
    for (auto& m : got) CHECK(std::find(calm.b.got.begin(), calm.b.got.end(), m) != calm.b.got.end());
    if (twice) CHECK(got.size() + 25 > calm.b.got.size() && checked.sim.counts().lost == 0);
    if (!twice) CHECK(got.size() == calm.b.got.size() - odd && strays(checked.b.got) == 0 && checked.sim.counts().lost == odd);
  }
  return 0;
}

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
// a stores a line every millisecond and flushes once, at line 50.
int lies() {
  Fault gone = hit(Power, 0, kS, 2 * kS);
  gone.left = Nothing;
  const Fault lie = hit(Lie, 0, 0, kS / 2 + 20 * kMs), late = hit(Lie, 0, kS, 2 * kS);
  for (bool lied : {false, true}) {
    size_t told = 0;
    World2 w(lied ? std::vector<Fault>{lie, gone} : std::vector<Fault>{late, gone}, true);
    w.sim.before_loss = [&](NodeId) { told = w.sim.told(0); };
    w.run(3 * kS);
    CHECK(told == 800 && w.a.stored.size() == 2 && w.a.stored[1].size() == (lied ? 0 : 800));
    CHECK(w.sim.counts().faults[Lie] == lied);  // One that nobody could notice does not count.
  }
  // Whoever mends the disk at the start can see that something is missing. After that the promise is forgotten.
  std::vector<std::pair<size_t, size_t>> seen;
  Sim* sim = nullptr;
  World2 mended({lie, gone}, true, nullptr, 7, [&](std::string_view s) { return seen.push_back({sim->told(0), s.size()}), s.size(); });
  sim = &mended.sim;
  mended.run(2 * kS + 5 * kMs);
  CHECK(seen == (std::vector<std::pair<size_t, size_t>>{{0, 0}, {800, 0}}) && mended.sim.told(0) == 0);
  // The next honest flush keeps everything. And a killed program finds all it wrote, lie or not.
  Run honest({hit(Lie, 0, 0, kS / 2), gone}, 10);
  honest.run(kS + kMs);
  CHECK(honest.sim.disk(0).size() > 80 * 16 && honest.sim.counts().faults[Lie] == 0);
  World2 killed({hit(Lie, 0, 0, kSec), hit(Kill, 0, kS, 2 * kS)}, true);
  killed.run(3 * kS);
  CHECK(killed.a.stored[1].size() > 85 * 16 && killed.sim.counts().faults[Lie] == 0);
  // Part of what it lied about may be there all the same.
  size_t part = 0;
  for (u64 luck = 0; luck < 100; luck++) {
    World2 w({lie, {Power, 0, 1, kS, 2 * kS, 0, luck}}, true);
    w.run(3 * kS);
    auto& s = w.a.stored[1];
    const bool whole = s.size() >= 800 && s.find('\0') >= 800;
    CHECK(w.sim.counts().faults[Lie] == !whole);
    part += !whole && !s.empty();
  }
  CHECK(part > 20);
  return 0;
}

int bad_places() {
  std::set<int> how;
  size_t last = 0, first = 0;
  for (u64 luck = 0; luck < 300; luck++) {
    std::string disk(5000, 'x');
    Fault f = hit(Rot, 0, 0, kS);
    f.luck = luck;
    CHECK(!spoil(disk, 0, f) && disk == std::string(5000, 'x'));  // Nothing is safe yet, so there is nothing to lose.
    CHECK(spoil(disk, 4000, f) && disk.size() == 5000);
    const size_t at = disk.find_first_not_of('x'), end = disk.find_last_not_of('x');
    CHECK(at / 512 == end / 512 && end < 4000);
    how.insert(at == end && disk[at] ? 0 : disk[at] ? 2 : 1);
    last += at / 512 == 7, first += at / 512 == 0;
  }
  CHECK(how.size() == 3 && last > 30 && first > 5);
  // The program that runs does not notice. The next one finds it, and only what was safe can go bad.
  for (Trouble next : {Kill, Power}) {
    World2 w({hit(Rot, 0, kS, kS + 1), hit(next, 0, 2 * kS, 3 * kS)}, true);
    w.run(2 * kS - 1);
    CHECK(w.sim.counts().faults[Rot] == 1 && w.sim.lives(0) == 1 && w.a.wakes.size() > 180 && w.b.got.size() > 180);
    w.run(4 * kS);
    std::string right;
    for (int i = 0; i < 50; i++) right += "0123456789abcdef";
    CHECK(w.a.stored.size() == 2 && w.a.stored[1].size() >= 800 && w.a.stored[1].substr(0, 800) != right);
  }
  World2 early({hit(Rot, 0, 10 * kMs, 20 * kMs)}, true);
  early.run(kSec);
  CHECK(early.sim.counts().faults[Rot] == 0);
  return 0;
}

int no_room() {
  World2 w({hit(Full, 0, kS, 5 * kS)}, true);
  w.run(kS + 2 * kMs);
  const size_t full = w.sim.disk(0).size();
  CHECK(!w.sim.node(0) && full > 90 * 16 && w.sim.deaths() == 1);
  w.run(5 * kS - 1);  // It is started again and again, and gets no further than a part of a line.
  CHECK(w.sim.lives(0) >= 4 && w.sim.lives(0) <= 5 && w.sim.disk(0).size() - full < 5 * 16 && w.sim.disk(0).size() % 16 != 0);
  CHECK(w.a.stored[1].size() == full && w.b.got.size() < 110);  // What it could not store it did not send.
  w.run(kSec);
  CHECK(w.sim.node(0) && w.sim.disk(0).size() > 400 * 16 && w.sim.counts().faults[Full] == 1);
  World2 quiet({hit(Full, 1, kS, 5 * kS)});  // b stores nothing.
  quiet.run(kSec);
  CHECK(quiet.sim.lives(1) == 1 && quiet.sim.counts().faults[Full] == 0);
  // Nor does a flush need room when there is nothing to write.
  struct Idle : Node {
    void start(World& w, std::string_view) override { w.wake_at(w.now() + kMs); }
    void receive(World&, NodeId, std::string_view) override {}
    void wake(World& w) override { w.flush(), w.wake_at(w.now() + kMs); }
  };
  Sim idle(1, {hit(Full, 0, 0, kSec)});
  for (int i = 0; i < 2; i++) idle.add("idle", [] { return std::make_unique<Idle>(); });
  while (idle.step(kSec)) {}
  CHECK(idle.lives(0) == 1 && idle.counts().faults[Full] == 0);
  // A flush can find it too. And a program that catches the error goes on: then that is its own bug.
  struct Deaf : Node {
    int threw = 0;
    void start(World& w, std::string_view) override { w.append("early"), w.wake_at(w.now() + kS); }
    void receive(World&, NodeId, std::string_view) override {}
    void wake(World& w) override {
      for (int i = 0; i < 2; i++) try {
          i ? w.append("later") : w.flush();
        } catch (const std::runtime_error&) {
          threw++;
        }
    }
  };
  Sim deaf(1, {hit(Full, 0, kS / 2, kSec)});
  for (int i = 0; i < 2; i++) deaf.add("deaf", [] { return std::make_unique<Deaf>(); });
  while (deaf.step(kSec)) {}
  CHECK(deaf.node<Deaf>(0)->threw == 2 && deaf.node<Deaf>(1)->threw == 0 && deaf.told(0) == 0 && deaf.told(1) == 5 && deaf.disk(0).size() < 10);
  return 0;
}

// A clock that jumps: no time goes by, and every alarm that is set moves with it.
int jumps() {
  for (i64 by : {50 * kMs, -50 * kMs})
    for (u32 calls : {0, 1, 2}) {
      Fault f = hit(Jump, 0, kS, 2 * kS, calls);
      f.amount = by;
      World2 w({f}), calm({});
      w.run(kSec), calm.run(kSec);
      auto& t = w.a.wakes;
      CHECK(w.sim.counts().faults[Jump] == 1 && w.sim.lives(0) == 1);
      // Between two calls inside one piece of work, or while it sleeps. Then the alarm rings at once, or 50 ms late.
      const i64 more = i64(t.size()) - i64(calm.a.wakes.size());
      if (calls) CHECK(by > 0 ? w.a.longest == by : widest(t) > 45 * kMs);
      CHECK(std::abs(more) < 60 && (by > 0 || calls || more < -40));
      CHECK(std::abs((t.back() - t.front()) - (calm.a.wakes.back() - calm.a.wakes.front()) - by) < 3 * kMs);
      CHECK(widest(w.b.wakes) < 3 * kMs);
    }
  return 0;
}

int wild() {
  Fault f = hit(Wild, 0, kS, 2 * kS);
  f.amount = 30;
  World2 w({f});
  w.run(kS / 2);
  CHECK(!w.sim.wild(0));
  w.run(kS + kS / 2);
  CHECK(w.sim.counts().faults[Wild] == 0 && w.sim.wild(0) == 30 && !w.sim.wild(1) && w.sim.counts().faults[Wild] == 1);
  w.run(2 * kS + kMs);
  CHECK(!w.sim.wild(0));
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
  // One that need not wait for a call only makes the start later.
  for (u32 calls = 0; calls < 40; calls++)
    for (i64 until : {8 * kS, 2 * kS}) {
      Sim sim(1, {hit(Kill, 0, kS, 3 * kS), hit(Freeze, 0, kS + kMs, until, calls)});
      for (int i = 0; i < 2; i++) sim.add("long", [] { return std::make_unique<Long>(); });
      while (sim.step(kSec)) {}
      CHECK(sim.lives(0) == 2 && sim.node<Long>(0)->start_took == (until == 8 * kS && calls ? 5 * kS : 0) && sim.counts().faults[Freeze] == (until == 8 * kS));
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
  behind.run(kSec + kMs);  // It freezes at once, and dies when that is over.
  CHECK(!behind.sim.node(0) && behind.sim.counts().faults[Freeze] == 1);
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
  CHECK(!(plan.kinds & kBrokenWord) && (plan.kinds | kBrokenWord) == kEverything);  // Who does not ask gets no lying disks.
  plan.kinds = kEverything;
  plan.stays_dead = 500;
  plan.mortal = 0b011, plan.wild = 0b100;
  size_t all = 0, kills = 0, at_flush = 0, deep = 0, soon_after = 0, brief = 0, cables = 0, good = 0, follow = 0, together = 0, most = 0, one_kind = 0, hidden = 0, shown = 0;
  std::array<size_t, kTroubles> kinds{};
  std::set<NodeId> lied;
  for (u64 seed = 1; seed <= 2000; seed++) {
    auto faults = make_faults(seed, plan, 3);
    size_t for_good = 0;
    std::set<NodeId> liars;
    most = std::max(most, faults.size());
    one_kind += faults.size() > 3 && std::all_of(faults.begin(), faults.end(), [&](auto& f) { return f.what == faults[0].what; });
    for (auto& f : faults) {
      // A lie or a bad sector is followed by what shows it. Not the last one of a list.
      if (f.what == Lie || f.what == Rot)
        hidden++, shown += std::any_of(faults.begin(), faults.end(), [&](auto& x) { return x.a == f.a && (x.what == Power || (x.what == Kill && f.what == Rot)) && x.at >= f.at && x.at <= f.until; });
      CHECK(f.at >= 0 && f.at < plan.active && f.until > f.at && f.a != f.b && (f.what < Kill || (f.what == Wild ? f.a == 2 : f.a < 2)));
      if (f.what == Lie || f.what == Rot) liars.insert(f.a), lied.insert(f.a);
      CHECK(f.until <= plan.active || (f.until == kNever && (f.what == Kill || f.what == Power)));
      kinds[f.what]++, all++;
      for_good += f.until == kNever;
      if (f.what >= Kill && f.what <= Freeze) kills++, at_flush += f.at_flush, deep += f.calls_later >= 64, soon_after += !f.at_flush && f.calls_later < 4;
      CHECK(f.b != kAnyone || f.what < Kill);
      cables += f.b == kAnyone, brief += f.until - f.at < 2 * kMs;
    }
    CHECK(for_good <= 1 && liars.size() <= 1);  // Of two machines, only one breaks its word.
    good += for_good;
  }
  for (size_t n : kinds) CHECK(n > all / 50);
  Plan usual;  // Without those that always come in twos.
  size_t these = 0;
  for (u64 seed = 1; seed <= 2000; seed++) {
    auto faults = make_faults(seed, usual, 3);
    these += faults.size();
    for (auto& f : faults) {
      auto soon = [&](i64 after) { return f.at >= after && f.at - after < 64 * kMs; };
      follow += std::any_of(faults.begin(), faults.end(), [&](auto& x) { return &x != &f && x.a == f.a && x.until != kNever && soon(x.until); });
      together += std::any_of(faults.begin(), faults.end(), [&](auto& x) { return &x != &f && soon(x.at); });
    }
  }
  CHECK(shown > hidden * 3 / 4 && lied.size() == 2);
  CHECK(at_flush > kills / 5 && at_flush < kills / 3 && deep > kills / 20 && good > 500);
  // By chance alone, 1 in 100 would follow another fault on their machine and 4 in
  // 100 would start just after another one.
  CHECK(follow > these / 6 && together > these / 5);
  CHECK(soon_after > kills / 5 && brief > all / 4 && cables > all / 10 && cables < all / 4 && most == 10 && one_kind > 10);
  Plan narrow, honest = plan;
  honest.kinds = only({Lie, Rot});
  for (u64 seed = 1; seed <= 200; seed++)
    for (auto& f : make_faults(seed, honest, 3)) CHECK(f.what == Lie || f.what == Rot);  // Nothing that was ruled out, to show them either.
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
  Fault jump = hit(Jump, 0, kS, 2 * kS), wild = hit(Wild, 0, kS, kNever), bits{Garble, 0, 1, kS, 2 * kS, 20, 1};
  jump.amount = -3 * kMs, wild.amount = 12;
  CHECK(describe_fault(jump) == "at 0.100000 s for 100.000000 ms, clock jumps, node 0, by -3.000000 ms, at once");
  CHECK(describe_fault(wild) == "at 0.100000 s for good, program runs wild, node 0, 12 messages at a time");
  CHECK(describe_fault(bits) == "at 0.100000 s for 100.000000 ms, alter messages, 0 to 1, 20 in 1000");
  CHECK(!run_once(of("empty", [](Sim&) {}), 1, {}).failure.empty());  // A body that forgot to step.
  return 0;
}

int repeatable() {
  Plan plan;
  for (u64 seed = 1; seed <= 60; seed++) {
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

// A freeze lasts until its end, whatever comes after it: also when it still waits
// for its moment as a second fault comes, or comes while the program is down.
int freezes() {
  for (Trouble next : {Freeze, Kill, Power}) {
    Run r({hit(Freeze, 0, 10 * kMs, 500 * kMs, 0, true), hit(next, 0, 20 * kMs, 30 * kMs)});
    r.run(kSec);
    CHECK(r.sim.counts().faults[Freeze] == 1 && !r.worked(31 * kMs, 499 * kMs) && r.worked(501 * kMs, kSec));
  }
  Run r({hit(Kill, 0, 10 * kMs, 100 * kMs), hit(Freeze, 0, 20 * kMs, 500 * kMs), hit(Kill, 0, 30 * kMs, 40 * kMs)});
  r.run(kSec);
  CHECK(!r.worked(101 * kMs, 499 * kMs) && r.worked(501 * kMs, kSec) && r.sim.counts().faults[Freeze] == 1);
  // The story ends where it failed, though a frozen node's later lines were written already.
  Run told({hit(Freeze, 0, 10 * kMs, 500 * kMs, 1)});
  while (told.sim.step(kSec)) told.sim.check(told.sim.time() < 20 * kMs, "broken");
  CHECK(lines_by_time(told.trace).back().find("FAILED") != std::string_view::npos);
  return 0;
}

// Smaller promises, each of which was once broken without anything noticing.
int promises() {
  // What a node does after a freeze in the middle of its work happens after it:
  // its messages leave then, meet the faults of then, and nothing is done before.
  // Calls in a wake: append, send. So it freezes just before its first send.
  for (i64 cut_until : {20 * kMs, 600 * kMs}) {
    Run r({hit(Freeze, 0, 10 * kMs, 500 * kMs, 1), {Cut, 0, 1, cut_until - 20 * kMs, cut_until, 0, 1}});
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
  Run judged({hit(Freeze, 0, 10 * kMs, 500 * kMs, 1), {Cut, 0, 1, 400 * kMs, 600 * kMs, 0, 1}});  // The cut begins while it is frozen.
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
    Run r({hit(Kill, 0, 0, kSec, flushes, true)}, 1);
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
    Fault f = hit(Power, 0, 0, kSec);
    f.luck = luck, f.left = WithHoles;
    lose_unflushed(disk, 700, f);
    for (size_t i = 701; i < disk.size(); i++) CHECK(disk[i] == disk[i - 1] || i % 512 == 0);
    CHECK(disk.find('\0') == disk.npos || disk.find('\0') >= 700);
  }
  // Cutting a damaged end off does not put the rest on the disk.
  Fault lost = hit(Power, 0, 30 * kMs, 40 * kMs);
  lost.left = Nothing;
  Run mended({hit(Kill, 0, 10 * kMs, 20 * kMs), lost}, 0, [](std::string_view s) { return s.size(); });
  mended.run(35 * kMs);
  CHECK(mended.sim.lives(0) == 2 && mended.sim.disk(0).empty());
  // A machine that is lost while its program is down also gets a new clock.
  Run clock({hit(Kill, 0, 10 * kMs, 30 * kMs), hit(Power, 0, 20 * kMs, 30 * kMs)});
  clock.run(50 * kMs);
  i64 jump = 0;
  for (size_t i = 1; i < clock.seen[0].size(); i++) jump = std::max(jump, std::abs(clock.seen[0][i].own - clock.seen[0][i - 1].own));
  CHECK(jump > kSec && clock.sim.deaths() == 2);
  Run once({hit(Kill, 0, 10 * kMs, 30 * kMs), hit(Kill, 0, 20 * kMs, 40 * kMs)});  // The second one only makes it longer.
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
  i64 worst_delay = 0, slowest = 0, last = 0, least = 1000, most = 0, back = 0, ahead = 0;
  Plan plan;
  plan.kinds = kEverything, plan.wild = 0b1111;
  for (u64 seed = 1; seed <= 2000; seed++)
    for (auto& f : make_faults(seed, plan, 4)) {
      faults++, luck.insert(f.luck), last = std::max(last, f.at);
      if (f.b != kAnyone && f.what < Kill) links[{f.a, f.b}]++, linked++;
      if (f.what == Delay) worst_delay = std::max(worst_delay, f.amount);
      if (f.what == Slow) slowest = std::max(slowest, f.amount);
      if (f.what == Jump) back = std::min(back, f.amount), ahead = std::max(ahead, f.amount);
      if (f.what == Lose || f.what == Garble) least = std::min(least, f.amount), most = std::max(most, f.amount);
    }
  CHECK(luck.size() == faults && links.size() == 12);
  for (auto& [link, n] : links) CHECK(n > linked / 24);  // Twelve links, about equally often.
  CHECK(back < -700 * kMs && ahead > 700 * kMs && back >= -plan.max_jump - 1 && ahead <= plan.max_jump + 1);
  CHECK(worst_delay > 450 * kMs && slowest > 18 * kMs && least < 50 && most > 950 && last > plan.active * 9 / 10);
  return 0;
}
// A node that calls itself for ever, and one that never ends its work.
[[gnu::noinline]] int deeper(volatile int* n) {
  volatile char room[1000];
  room[size_t(*n) % 1000] = 1;
  return *n < 0 ? 0 : deeper(n) + room[1];
}
struct Deep : Node {
  void start(World&, std::string_view) override {
    volatile int n = 1;
    n = deeper(&n);
  }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World&) override {}
};
struct Endless : Node {
  void start(World& w, std::string_view) override {
    for (;;) w.flush();
  }
  void receive(World&, NodeId, std::string_view) override {}
  void wake(World&) override {}
};

// The exit code of a whole program that explores `s`, and what it printed.
int explored(const Scenario& s, std::vector<const char*> args, std::string* printed = nullptr) {
  fflush(stdout);
  FILE* out = tmpfile();
  pid_t child = fork();
  if (!child) {
    if (!out || dup2(fileno(out), 1) < 0 || dup2(1, 2) < 0) _exit(99);
    args.insert(args.begin(), "sim");
    alarm(60);  // A search that never ends is a failure too.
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
  auto named = [&] { return explored(crash, {"--first", "77", "--runs", "1"}, &text) != 0 && text.find("crashed while running seed 00000000000000000077") != text.npos; };
  CHECK(named());
  crash.body = [](Sim& sim) { sim.add("deep", [] { return std::make_unique<Deep>(); }), sim.add("b", [] { return std::make_unique<Burst>(0); });
    while (sim.step(kSec)) {}
  };  // It runs out of stack.
  CHECK(named());
  Scenario endless = of("endless", [](Sim& sim) { sim.add("endless", [] { return std::make_unique<Endless>(); }), sim.add("b", [] { return std::make_unique<Burst>(0); }), sim.most_events = 1000;
    while (sim.step(kSec)) {}
  });
  CHECK(explored(endless, {"--runs", "1"}, &text) == 1 && text.find("it never settles") != text.npos);
  return 0;
}
}  // namespace

int main() {
  name_seed_on_crash();
  int bad = links() + altered() + independent() + storage() + lies() + bad_places() + no_room() + jumps() + wild() + machines() + moments() + chances() + reports() + repeatable() + shrinks() + freezes() + promises() + options();
  if (!bad) printf("simulator checks passed\n");
  return bad;
}
