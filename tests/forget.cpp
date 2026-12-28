// Two copies and a witness that forget (src/pair.hpp, rules 8 and 9), in a small exact world without
// chance: what a machine still holds on to when the other one is gone for long, dies in the middle of
// a snapshot, or gets a bad one. The random runs ask if a record is lost. This asks if anything is
// kept for ever, or stops, for no good reason. And if a copy that comes back stops when it must.
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>

#include "pair.hpp"
using namespace flux;
using pair::Pair;

namespace {
constexpr i64 kMs = 1'000'000;
struct Town {
  struct Machine : World {
    Town* town = nullptr;
    NodeId id = 0;
    std::unique_ptr<Pair> pair;
    std::deque<std::string> parts{""};
    std::map<u64, std::string> snapshots;
    std::vector<u64> needed;  // What the pair last said that it needs.
    i64 due = INT64_MAX;
    u64 released = 0;  // What the released log of the program around it says. A kill takes nothing of that.
    std::string stopped;  // It ended with this error.
    size_t most = 0;  // The most bytes of storage there ever were.
    i64 now() override { return town->time; }
    void send(NodeId to, std::string_view text) override { town->sent.push_back({id, to, std::string(text)}); }
    void wake_at(i64 t) override { due = t; }
    void append(std::string_view r) override { parts.back() += r, most = std::max(most, stored()); }
    void flush() override {}
    void append_part(std::string_view first) override { parts.emplace_back(first), most = std::max(most, stored()); }
    void keep_parts(size_t n) override {
      while (parts.size() > n) parts.pop_front();
    }
    void keep(u64 seq, std::string_view whole) override { snapshots[seq] = whole; }
    std::string kept(u64 seq, size_t from, size_t many) override {
      auto s = snapshots.find(seq);
      return s == snapshots.end() || from >= s->second.size() ? "" : s->second.substr(from, many);
    }
    void keep_only(const std::vector<u64>& all) override {
      needed = all;
      std::erase_if(snapshots, [&](auto& s) { return std::find(all.begin(), all.end(), s.first) == all.end(); });
    }
    size_t stored() const {
      size_t n = 0;
      for (auto& p : parts) n += p.size();
      return n;
    }
  };
  struct Letter {
    NodeId from, to;
    std::string text;
  };
  pair::Config config;
  Machine m[3];
  std::vector<Letter> sent;
  i64 time = 1'000 * kMs;
  u64 made = 0;
  std::function<bool(const Letter&)> lost = [](const Letter&) { return false; };

  explicit Town(const pair::Config& c) : config(c) {
    for (NodeId i = 0; i < 3; i++) m[i].town = this, m[i].id = i, boot(i);
    go(1000);
  }
  void boot(NodeId i, u64 blank = 0) {
    std::string all;
    for (auto& p : m[i].parts) all += p;
    auto c = config;
    c.blank = blank;
    m[i].pair = std::make_unique<Pair>(i, c);
    m[i].pair->start(m[i], all);
    m[i].pair->known_released(m[i].released);
  }
  void new_disk(NodeId i) { kill(i), m[i].parts = {""}, m[i].snapshots.clear(), m[i].released = 0, m[i].stopped.clear(), boot(i, 77); }
  void kill(NodeId i) { m[i].pair.reset(), m[i].due = INT64_MAX; }
  // Each step takes 1 ms, and so does each message.
  void step() {
    time += kMs;
    for (auto& l : std::exchange(sent, {}))
      if (m[l.to].pair && !lost(l)) alive(l.to, [&](Pair& p) { p.receive(m[l.to], l.from, l.text); });
    for (NodeId i = 0; i < 3; i++)
      if (m[i].pair && m[i].due <= time) m[i].due = INT64_MAX, alive(i, [&](Pair& p) { p.wake(m[i]); });
  }
  void alive(NodeId i, const std::function<void(Pair&)>& f) {
    try {
      f(*m[i].pair);
      m[i].released = m[i].pair->released();
    } catch (const StartAgain&) {
      boot(i);
    } catch (const std::logic_error& e) {
      m[i].stopped = e.what(), kill(i);
    }
  }
  void go(int steps) {
    while (steps--) step();
  }
  int leader() {
    for (int i : {0, 1})
      if (m[i].pair && m[i].pair->role() == Pair::Leader) return i;
    return -1;
  }
  // One more record of so many bytes. False if it was not taken.
  bool put(size_t bytes) {
    const int i = leader();
    const bool good = i >= 0 && m[i].pair->put_forward(m[i], pair::kFirstClient, made + 1, std::string(bytes, 'x'));
    return made += good, good;
  }
  void snapshot(NodeId i, size_t bytes) {
    const u64 seq = m[i].pair->released();
    if (seq <= m[i].pair->begin() || m[i].snapshots.contains(seq)) return;
    const std::string s(bytes, char('a' + seq % 26));
    m[i].keep(seq, s), m[i].pair->have_snapshot(m[i], seq, s.size(), crc32(s.data(), s.size()));
  }
  // Orders for so many ms, and a snapshot on each machine that is up after every 50. How many were not taken.
  u64 trade(int ms, size_t bytes = 100) {
    u64 refused = 0;
    for (int t = 1; t <= ms; t++) {
      refused += !put(bytes), step();
      for (NodeId i : {0u, 1u})
        if (t % 50 == 0 && m[i].pair) snapshot(i, 5000);
    }
    return refused;
  }
};
int bad = 0;
void expect(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  bad += !ok;
}
pair::Config small() {
  pair::Config c;
  c.keep_bytes = 0, c.part_bytes = 4000, c.piece = 1000;
  return c;
}

// The log holds less than is kept for a copy that is away. Then it must be let go of all the same,
// or no order is taken until that copy is back.
void a_full_log_forgets() {
  auto c = small();
  c.max_bytes = 40'000, c.keep_bytes = 1 << 30;
  Town t(c);
  t.kill(1);
  t.go(500);
  expect(t.leader() == 0 && t.trade(3000) == 0, "a machine that is alone for long goes on taking orders, however little memory it has");
  t.boot(1);
  t.trade(1000), t.go(500);
  expect(!t.m[0].pair->alone() && t.m[1].pair->released() == t.made, "and the other one gets a snapshot and the rest");
}
// Alone, and the log fills up before anybody has a snapshot. Then orders are refused. The first one after it is there is taken.
void a_snapshot_makes_room_at_once() {
  auto c = small();
  c.max_bytes = 40'000, c.keep_bytes = 1 << 30;
  Town t(c);
  t.kill(1);
  t.go(500);
  int tries = 0;
  while (t.put(100) && tries++ < 2000) t.step();
  t.go(50);
  const std::string why = t.m[0].pair->take_refusal();
  const size_t all = t.m[0].pair->uncovered();
  expect(why.find("covers " + std::to_string(all) + " of the " + std::to_string(all) + " bytes") != why.npos, "a full log says that no snapshot covers what is in it");
  t.snapshot(0, 100);
  expect(t.put(100), "and once there is a snapshot it takes the very next order");
}
// How many records are held for a copy that is away, before some that it lacks are let go.
u64 held_for_it(const pair::Config& c) {
  Town t(c);
  t.trade(200);
  const u64 has = t.m[1].pair->released();
  t.kill(1), t.go(500);
  for (int i = 0; t.m[0].pair->begin() <= has && i < 2000; i++) t.trade(50);  // Not for ever: a full log that lets nothing go takes no more.
  return t.made - has;
}
// Most of the memory is used for that, not half. After a snapshot the other copy needs all that came meanwhile.
void a_full_log_holds_much() {
  auto roomy = small(), tight = small();
  roomy.keep_bytes = 400'000, tight.keep_bytes = 1 << 30, tight.max_bytes = 400'000;
  const u64 all = held_for_it(roomy), most = held_for_it(tight);
  printf("     %llu of %llu records\n", (unsigned long long)most, (unsigned long long)all);
  expect(most * 4 > all * 3 && most < all, "a full log holds on to more than three quarters of what fits, for a copy that is away");
}
// The other copy dies in the middle of a snapshot and does not come back. That snapshot, and the
// files that go with it, must not stay for the rest of the day.
void half_a_snapshot_is_let_go() {
  Town t(small());
  t.kill(1);
  t.go(500), t.trade(500);
  int pieces = 0;
  t.lost = [&](const Town::Letter& l) { return pair::Say(l.text[0]) == pair::Say::Snapshot && ++pieces > 2; };
  t.boot(1);
  for (int i = 0; i < 1000 && pieces < 3; i++) t.step();
  t.kill(1);
  const u64 then = t.m[0].pair->released();
  t.trade(1000);
  bool old = false;
  for (u64 seq : t.m[0].needed) old |= seq && seq <= then;
  expect(pieces >= 3 && !old && t.m[0].snapshots.size() <= 2, "a snapshot that was half sent to a machine that then died is let go");
}
// The newest snapshot of the leader has gone bad on its disk, and nobody knows. The other copy
// finds out when it has all of it. The next one must do.
void a_bad_snapshot_is_not_sent_for_ever() {
  auto c = small();
  c.keep_bytes = 1 << 30;  // So there is room to wait for it.
  Town t(c);
  t.trade(300);
  t.kill(1);
  t.go(500), t.trade(300);
  t.kill(0), t.boot(0);  // Now it has forgotten what the other one lacks.
  t.go(1000);
  t.m[0].snapshots.rbegin()->second[2500] ^= 1;
  t.boot(1);
  t.trade(2000), t.go(500);
  expect(t.leader() == 0 && !t.m[0].pair->alone() && t.m[1].pair->released() == t.made, "after a bad snapshot the other machine gets the next one");
}
// A machine gets a snapshot, and long after that the same messages once more, from a slow line. By then
// it has forgotten those records itself. It must not go back to that snapshot: it has confirmed what came later.
void an_old_snapshot_comes_again() {
  Town t(small());
  t.kill(1);
  t.go(500), t.trade(500);
  std::vector<Town::Letter> pieces;
  t.lost = [&](const Town::Letter& l) {
    if (pair::Say(l.text[0]) == pair::Say::Snapshot) pieces.push_back(l);
    return false;
  };
  t.boot(1), t.go(100), t.trade(500), t.go(100);
  t.lost = [](const Town::Letter&) { return false; };
  const u64 had = t.m[1].pair->last(), forgotten = t.m[1].pair->begin();
  pair::Msg first;
  memcpy(&first, pieces.at(0).text.data(), sizeof first);
  expect(pieces.size() > 3 && forgotten > first.seq && had == t.made, "a machine that got a snapshot goes on, and forgets more");
  bool back = false;
  for (auto& l : pieces) t.sent = {l}, t.step(), back |= t.m[1].pair->last() < had || t.m[1].pair->begin() < forgotten;
  expect(!back && t.trade(100) == 0 && t.m[1].stopped.empty(), "an old snapshot that comes again changes nothing");
}
// More orders come than can be copied, for long. The storage must begin new parts all the same.
void too_many_orders_do_not_fill_the_disk() {
  auto c = small();
  c.max_bytes = 12 << 20, c.part_bytes = 1 << 20;
  Town t(c);
  size_t bytes = 0;
  for (int ms = 1; ms <= 400; ms++) {
    for (int i = 0; i < 20; i++) bytes += t.put(100'000) * 100'000;
    t.step();
    if (ms % 10 == 0) t.snapshot(0, 5000), t.snapshot(1, 5000);
  }
  printf("     %zu MB of orders, at most %zu and %zu MB of storage\n", bytes >> 20, t.m[0].most >> 20, t.m[1].most >> 20);
  expect(bytes > size_t(150) << 20 && t.m[0].most < size_t(100) << 20, "with more orders than can be copied the storage does not grow for ever");
}
// The disks of copy 1 and of the witness go back to what they were. So orders that copy 0 released are
// gone, and the two go on without it. When it comes back it must stop, whether the leader
// still has the orders that it wrote in their place or only a snapshot of them, and whether it
// has forgotten its own or not. And it must say the same each time it is started. `first`: they go back to
// before the first election, and have the same term again.
// Then somebody puts a new disk into one of them. In the one that stopped, all goes on. In the other
// one that does not help: the notes let nobody else lead. Nothing goes on, but nothing wrong is said either.
// `power`: copy 0 lost its power, and with it the released log, which nobody syncs. The journal still says
// that all before its newest part was released, also what came after the last snapshot.
void nobody_replaces_what_it_released(bool first, int lost, int then, NodeId new_disk, const char* what, bool power = false) {
  Town t(small());
  if (!first) t.trade(320), t.go(10);
  std::deque<std::string> parts[3]{{}, {""}, {""}};
  std::map<u64, std::string> snapshots;
  if (!first)
    for (NodeId i : {1u, 2u}) parts[i] = t.m[i].parts;
  if (!first) snapshots = t.m[1].snapshots;
  const u64 made = first ? 0 : t.m[1].pair->last();
  t.trade(lost), t.go(100);
  const u64 had = t.m[0].pair->released();
  for (NodeId i : {0u, 1u, 2u}) t.kill(i);
  if (power) t.m[0].released = 0;
  for (NodeId i : {1u, 2u}) t.m[i].parts = parts[i];
  t.m[1].snapshots = snapshots, t.m[1].released = made, t.made = made;
  t.sent.clear(), t.boot(1), t.boot(2);
  t.go(1000), t.trade(then, 90);
  bool good = t.leader() == 1 && had == made + u64(lost) && t.m[1].pair->released() > made;
  const u64 leaders = t.m[1].pair->released(), forgotten = t.m[1].pair->begin();
  for (int i = 0; i < 2; i++) {
    t.m[0].stopped.clear(), t.boot(0), t.go(300);
    good &= t.m[0].stopped == pair::kReplaced || (first && t.m[0].stopped == pair::kForgot);
  }
  good &= t.trade(100) == 0 && t.m[1].pair->released() > leaders;
  printf("     it had released %llu, the last %llu are lost, and the others came to %llu and forgot %llu\n", (unsigned long long)had, (unsigned long long)(had - made), (unsigned long long)leaders, (unsigned long long)forgotten);
  expect(good, what);
  if (!new_disk) {
    t.new_disk(0), t.go(1000);
    expect(t.leader() == 1 && t.trade(100) == 0 && t.m[0].pair && !t.m[0].pair->blank() && t.m[0].stopped.empty(), "with a new disk it follows the other one");
  } else {
    t.kill(1), t.boot(0), t.new_disk(1), t.go(3000);
    expect(t.leader() == -1 && t.m[0].pair->released() == had && !t.m[1].pair->released(), "with a new disk in the other one instead, nobody leads");
  }
}
// The version before the lists of who led has the same layout, with nothing where their length is now.
// Two such journals would seem to go on, until one machine gets a snapshot and is told that its
// released records were replaced, although nothing was. So the start has to say what is wrong.
void an_older_journal_is_refused() {
  Town t(small());
  t.trade(320), t.kill(0);
  for (auto& part : t.m[0].parts) {
    std::string older;
    pair::each_stored(part, [&](u64 what, std::string_view body) {
      std::string b(body);
      if (what == pair::kPart) {
        pair::Part p = pair::take<pair::Part>(body);
        b.erase(sizeof p + p.clients * sizeof(pair::Newest), std::exchange(p.reigns, 0) * sizeof(pair::Reign));
        b.replace(0, sizeof p, pair::bytes_of(p));
      }
      older += pair::stored_form(what, b);
    });
    part = older;
  }
  std::string said;
  try {
    t.boot(0);
  } catch (const std::runtime_error& e) {
    said = e.what();
  }
  expect(said.find("older version") != said.npos, "a journal that does not say who led is refused at the start");
}
}  // namespace

// Two leaders in a row each wrote something that nobody else has, and all of it is dropped at once. The
// simulator hardly ever gets there. The log then has to be as if neither of them had been.
void leaders_nobody_heard_of() {
  const auto add = [](pair::MemoryLog& log, u64 term) { log.add({term, log.newest_from(3) + 1, 3, 4}, "abcd"); };
  pair::MemoryLog log, plain;
  for (u64 term : {1, 1, 2, 3, 3}) add(log, term);
  log.cut(3);
  add(log, 4);
  for (u64 term : {1, 1, 4}) add(plain, term);
  expect(log.same_to(3, plain.reigns_to(3)) && log.reigns_to(3).size() == 2, "of leaders whose records were all dropped at once, none is remembered");
}

int main() try {
  leaders_nobody_heard_of();
  a_full_log_forgets();
  a_snapshot_makes_room_at_once();
  a_full_log_holds_much();
  half_a_snapshot_is_let_go();
  a_bad_snapshot_is_not_sent_for_ever();
  an_old_snapshot_comes_again();
  too_many_orders_do_not_fill_the_disk();
  nobody_replaces_what_it_released(false, 30, 10, 0, "a copy stops when it is asked to replace what it released");
  nobody_replaces_what_it_released(false, 400, 30, 1, "also when it has forgotten those records itself");
  nobody_replaces_what_it_released(false, 30, 500, 0, "also when all it can get is a snapshot");
  nobody_replaces_what_it_released(false, 400, 1000, 1, "also when both have forgotten them");
  nobody_replaces_what_it_released(true, 30, 10, 0, "also when the others have the same term as its own leader had");
  nobody_replaces_what_it_released(true, 30, 500, 0, "also when that shows only in a snapshot");
  nobody_replaces_what_it_released(false, 1, 500, 0, "also when a snapshot differs in nothing but the very last record that it released");
  nobody_replaces_what_it_released(false, 45, 10, 0, "also when only its journal still says what it released", true);
  an_older_journal_is_refused();
  return bad != 0;
} catch (const std::exception& e) {
  return printf("FAIL %s\n", e.what()), 1;
}
