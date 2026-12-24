// Proof that the simulator finds bugs: a small numbered log copied to a backup,
// with six mistakes that can be switched on. An item is "done" once both
// machines have it on disk.
//
//   build/sim_log                     correct code must pass, every bug must be found
//   build/sim_log hunt                how many runs each bug takes to find, 25 tries
//   build/sim_log BUG [--seed N ...]  one of them, 0 is the correct code
#include <set>

#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;

namespace {
enum Bug { None, AckBeforeFlush, SendBeforeStore, KeepTheNewest, NumberTwice, TrustTheTail, NoFlushAtStart, kBugs };
constexpr std::array<const char*, kBugs> kBugName{"correct code",
                                                  "backup answers before its data is on disk",
                                                  "primary sends an item before storing it",
                                                  "backup accepts an item that leaves a gap",
                                                  "a repeated request gets a second number",
                                                  "restart does not check for a half written record",
                                                  "restart does not flush what it found"};
constexpr NodeId kPrimary = 0, kBackup = 1, kClient = 2;
constexpr u32 kItems = 80;

struct Msg {
  enum Type : u32 { Add, Done, Copy, Have } type;
  u32 n, id;  // Place in the log, and what the client calls it.
};
struct Row {
  u32 magic = 0x524F5721, n, id, crc;
  u32 sum() const { return crc32(this, 12); }
};
template <class T>
std::string_view bytes(const T& x) { return {reinterpret_cast<const char*>(&x), sizeof x}; }

// The items in a stored log. A lost machine can leave half a record, zeros, or a
// good record after a bad one. Nothing is ever cut off, so step over the damage
// and take a record only if it is the very next number.
std::vector<u32> parse(std::string_view s, bool careless = false) {
  std::vector<u32> ids;
  for (size_t at = 0; at + sizeof(Row) <= s.size();) {
    Row r;
    memcpy(&r, s.data() + at, sizeof r);
    bool good = careless || (r.magic == Row{}.magic && r.crc == r.sum());
    if (good && r.n == ids.size() + 1) ids.push_back(r.id);
    at += good ? sizeof r : 1;
  }
  return ids;
}

struct Copier : Node {
  Copier(bool main, Bug b) : primary(main), bug(b) {}
  bool primary;
  Bug bug;
  std::vector<u32> ids;             // Item n is ids[n - 1].
  std::array<u32, kItems + 1> n{};  // Its number, by the client's name.
  u32 copied = 0;                   // The backup has everything up to here.

  void start(World& w, std::string_view stored) override {
    ids = parse(stored, bug == TrustTheTail);
    for (u32 i = 0; i < ids.size(); i++)
      if (ids[i] <= kItems) n[ids[i]] = i + 1;
    // A killed program may have left records that are not on disk yet. Anything
    // we are about to act on has to be.
    if (bug != NoFlushAtStart) w.flush();
    if (primary) wake(w);
  }
  void store(World& w, u32 id) {
    ids.push_back(id);
    Row r{.n = u32(ids.size()), .id = id, .crc = 0};
    r.crc = r.sum();
    w.append(bytes(r));
  }
  void copy(World& w, u32 i) { w.send(kBackup, bytes(Msg{Msg::Copy, i, ids[i - 1]})); }

  void receive(World& w, NodeId, std::string_view text) override {
    Msg m;
    memcpy(&m, text.data(), sizeof m);
    if (m.type == Msg::Add) {
      if (!n[m.id] || bug == NumberTwice) {
        n[m.id] = u32(ids.size()) + 1;
        if (bug == SendBeforeStore) w.send(kBackup, bytes(Msg{Msg::Copy, n[m.id], m.id}));
        store(w, m.id);
        w.flush();
        if (bug != SendBeforeStore) copy(w, n[m.id]);
      } else if (n[m.id] <= copied) {
        w.send(kClient, bytes(Msg{Msg::Done, 0, m.id}));
      }
    } else if (m.type == Msg::Have) {
      for (; copied < m.n && copied < ids.size(); copied++) w.send(kClient, bytes(Msg{Msg::Done, 0, ids[copied]}));
    } else if (m.type == Msg::Copy) {
      bool next = m.n == ids.size() + 1;
      if (bug == KeepTheNewest && m.n > ids.size()) ids.resize(m.n - 1), next = true;
      if (next) {
        store(w, m.id);
        if (bug == AckBeforeFlush) w.send(kPrimary, bytes(Msg{Msg::Have, m.n, 0}));
        w.flush();
      }
      if (!next || bug != AckBeforeFlush) w.send(kPrimary, bytes(Msg{Msg::Have, u32(ids.size()), 0}));
    }
  }
  void wake(World& w) override {
    for (u32 i = copied + 1; i <= ids.size() && i <= copied + 8; i++) copy(w, i);
    w.wake_at(w.now() + 30 * kMs);
  }
};

// Asks for a new item every 50 ms and asks again for any not yet done.
struct Client : Node {
  u32 asked = 0, done = 0;
  std::array<bool, kItems + 1> got{};
  void start(World& w, std::string_view) override { wake(w); }
  void receive(World&, NodeId, std::string_view text) override {
    Msg m;
    memcpy(&m, text.data(), sizeof m);
    if (m.id <= kItems && !got[m.id]) got[m.id] = true, done++;  // Bug 5 can make up names.
  }
  void wake(World& w) override {
    if (asked < kItems) asked++;
    for (u32 id = 1; id <= asked; id++)
      if (!got[id]) w.send(kPrimary, bytes(Msg{Msg::Add, 0, id}));
    if (done < kItems) w.wake_at(w.now() + 50 * kMs);
  }
};

void inspect(Sim& sim) {
  if (!sim.lives(kClient)) return;  // A death before the client's first moment.
  auto a = parse(sim.disk(kPrimary)), b = parse(sim.disk(kBackup));
  sim.check(b.size() <= a.size() && std::equal(b.begin(), b.end(), a.begin()), "the two logs disagree");
  std::set<u32> once(a.begin(), a.end());
  sim.check(once.size() == a.size(), "one request is in the log twice");
  auto& got = sim.node<Client>(kClient)->got;
  for (u32 id = 1; id <= kItems; id++)
    if (got[id]) sim.check(std::find(b.begin(), b.end(), id) != b.end() && once.contains(id), "a finished item is missing from a disk");
}

Scenario scenario(Bug bug) {
  Scenario s{bug ? "bug " + std::to_string(bug) + ", " + kBugName[bug] : kBugName[bug], 3, {}, {}, {}};
  s.plan.active = 4 * kSec;
  s.plan.calm = 2 * kSec;
  s.plan.longest = kSec;
  s.plan.mortal = 1u << kPrimary | 1u << kBackup;
  s.body = [bug, plan = s.plan](Sim& sim) {
    sim.describe = [](std::string_view t) {
      Msg m;
      memcpy(&m, t.data(), sizeof m);
      constexpr const char* name[]{"add", "done", "copy", "have"};
      return std::string(name[m.type]) + (m.n ? " #" + std::to_string(m.n) : "") + (m.id ? " item " + std::to_string(m.id) : "");
    };
    sim.add("primary", [bug] { return std::make_unique<Copier>(true, bug); });
    sim.add("backup", [bug] { return std::make_unique<Copier>(false, bug); });
    sim.add("client", [] { return std::make_unique<Client>(); });
    u64 deaths = 0;
    while (sim.step(plan.active + plan.calm))
      if (sim.deaths() != deaths) deaths = sim.deaths(), inspect(sim);
    if (!sim.failure().empty()) return;
    inspect(sim);
    sim.check(sim.node<Client>(kClient)->done == kItems, "it healed but never finished");
  };
  return s;
}
// One lucky seed proves little, so start from 25 different places.
int hunt(u64 most) {
  int bad = 0;
  printf("runs until found, 25 tries each\n   median     worst    pretend hours at the median\n");
  for (int b = 1; b < kBugs; b++) {
    std::vector<u64> took;
    for (u64 i = 0; i < 25; i++) {
      u64 first = 1 + i * 1'000'000'000;
      Tally t = search(scenario(Bug(b)), first, most, 8);
      if (!t.failure.empty()) took.push_back(t.failed_seed - first + 1);
    }
    std::sort(took.begin(), took.end());
    if (took.size() < 25) bad++, printf("  only %zu of 25 tries found it: %s\n", took.size(), kBugName[size_t(b)]);
    else printf("%9llu %9llu %10.2f    %s\n", (unsigned long long)took[12], (unsigned long long)took[24], double(took[12]) * 6 / 3600, kBugName[size_t(b)]);
  }
  return bad != 0;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  if (n > 1 && a[1] == std::string("hunt")) return hunt(2'000'000);
  bool one = n > 1 && isdigit(a[1][0]);
  u64 bug = one ? number("BUG", a[1]) : 0;
  if (bug >= kBugs) return fprintf(stderr, "there are bugs 1 to %d, and 0 for the correct code\n", kBugs - 1), 2;
  Options o(n - one, a + one);
  if (one) return explore(scenario(Bug(bug)), o);
  int bad = explore(scenario(None), o);
  for (int b = 1; b < kBugs; b++) {
    Tally t = search(scenario(Bug(b)), o.first, o.runs, o.threads);
    if (t.failure.empty()) printf("bug %d was NOT found in %llu runs: %s\n", b, (unsigned long long)t.runs, kBugName[size_t(b)]), bad++;
    else print_failure(scenario(Bug(b)), t.failed_seed, t.failure, 16);
  }
  return bad != 0;
}
