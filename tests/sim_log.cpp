// Proof that the simulator finds bugs: a small numbered log copied to a backup,
// with twelve mistakes that can be switched on. An item is "done" once both
// machines have it on disk.
//
// The last six mistakes each need one kind of fault. Without it nothing finds them, and
// that is checked too. (The second of them needs a lie or a bad place, whichever.)
// The backup's disk may lie or go bad. Then it can lack a finished item for a while,
// but it says so, and gets it again. If the primary's disk did that, finished items
// would be gone, and two machines alone could not even tell: the primary would give
// their numbers to others. What the real pair makes of that is in sim_pair.cpp.
//
//   build/sim_log                     correct code must pass, every bug must be found
//   build/sim_log hunt                how many runs each bug takes to find, 25 tries
//   build/sim_log BUG [--seed N ...]  one of them, 0 is the correct code
#include <map>
#include <set>

#include "sim_search.hpp"
using namespace flux;
using namespace flux::sim;

namespace {
enum Bug { None, AckBeforeFlush, SendBeforeStore, KeepTheNewest, NumberTwice, TrustTheTail, NoFlushAtStart, TrustTheLine, NeverGoBack, TrustOldRecords, IgnoreAFullDisk, TrustTheClock, TiredOfAsking, kBugs };
constexpr std::array<const char*, kBugs> kBugName{"correct code",
                                                  "backup answers before its data is on disk",
                                                  "primary sends an item before storing it",
                                                  "backup accepts an item that leaves a gap",
                                                  "a repeated request gets a second number",
                                                  "restart does not check for a half written record",
                                                  "restart does not flush what it found",
                                                  "a message is used with a wrong checksum",
                                                  "primary does not listen when the backup has less than before",
                                                  "restart checks only the newest records",
                                                  "a write that failed is ignored",
                                                  "an item that was sent five seconds ago counts as finished",
                                                  "an item that was asked for 300 times is called finished"};
constexpr std::array<Trouble, kBugs> kNeeds{Lose, Lose, Lose, Lose, Lose, Lose, Lose, Garble, Lie, Rot, Full, Jump, Wild};  // From bug 7 on.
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

// How much of a stored log is good. A lost machine can leave half a record, zeros, or a
// good record after a bad one. The rest is cut off before the program sees it.
size_t whole(std::string_view s, Bug bug = None) {
  size_t at = 0;
  for (Row r; at + sizeof r <= s.size(); at += sizeof r) {
    memcpy(&r, s.data() + at, sizeof r);
    const bool look = bug != TrustTheTail && (bug != TrustOldRecords || at + 8 * sizeof r > s.size());
    if (look && (r.magic != Row{}.magic || r.crc != r.sum())) break;
  }
  return at;
}
std::vector<u32> parse(std::string_view s) {
  std::vector<u32> ids;
  for (Row r; s.size() >= sizeof r; s.remove_prefix(sizeof r)) memcpy(&r, s.data(), sizeof r), ids.push_back(r.id);
  return ids;
}

struct Copier : Node {
  Copier(bool main, Bug b) : primary(main), bug(b) {}
  bool primary;
  Bug bug;
  std::vector<u32> ids;             // Item n is ids[n - 1].
  std::array<u32, kItems + 1> n{};  // Its number, by the client's name.
  u32 copied = 0;                   // The backup has everything up to here.
  std::array<u32, kItems + 1> asks{};
  std::map<u32, i64> sent;          // When item n was first copied.

  void start(World& w, std::string_view stored) override {
    ids = parse(stored);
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
    try {
      w.append(bytes(r));
    } catch (const std::runtime_error&) {
      if (bug != IgnoreAFullDisk) throw;  // The program ends. It has promised nothing that it could not store.
    }
  }
  void done(World& w, u32 upto) {
    for (; copied < upto && copied < ids.size(); copied++) w.send(kClient, bytes(Msg{Msg::Done, 0, ids[copied]}));
  }
  void copy(World& w, u32 i) { w.send(kBackup, bytes(Msg{Msg::Copy, i, ids[i - 1]})); }

  void receive(World& w, NodeId, std::string_view text) override {
    Msg m;
    if (text.size() != sizeof m) return;
    memcpy(&m, text.data(), sizeof m);
    if (m.id > kItems || m.n > kItems) return;  // Only a wrong checksum that nobody looked at gets here.
    if (m.type == Msg::Add) {
      if (!n[m.id] || bug == NumberTwice) {
        n[m.id] = u32(ids.size()) + 1;
        if (bug == SendBeforeStore) w.send(kBackup, bytes(Msg{Msg::Copy, n[m.id], m.id}));
        store(w, m.id);
        w.flush();
        if (bug != SendBeforeStore) copy(w, n[m.id]);
      } else if (n[m.id] <= copied) {
        w.send(kClient, bytes(Msg{Msg::Done, 0, m.id}));
      } else if (++asks[m.id] >= 300 && bug == TiredOfAsking) {
        w.send(kClient, bytes(Msg{Msg::Done, 0, m.id}));
      }
    } else if (m.type == Msg::Have) {
      if (m.n < copied && bug != NeverGoBack) copied = m.n;  // An old answer, or its disk lost something. Copy that again.
      done(w, m.n);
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
    for (u32 i = copied + 1; i <= ids.size() && i <= copied + 8; i++) {
      if (!sent[i]) sent[i] = w.now();
      if (bug == TrustTheClock && w.now() - sent[i] > 5 * kSec) done(w, i);
      copy(w, i);
    }
    if (copied && copied == ids.size()) copy(w, copied);  // Or nobody would hear that the backup's disk lost something.
    w.wake_at(w.now() + 30 * kMs);
  }
};

// Asks for a new item every 50 ms and asks again for any not yet done.
// One that has gone wild asks for each of them many times over.
struct Client : Node {
  explicit Client(Sim& s) : sim(s) {}
  Sim& sim;
  u32 asked = 0, done = 0;
  std::array<bool, kItems + 1> got{};
  void start(World& w, std::string_view) override { wake(w); }
  void receive(World&, NodeId, std::string_view text) override {
    Msg m;
    if (text.size() != sizeof m) return;
    memcpy(&m, text.data(), sizeof m);
    if (m.id <= kItems && !got[m.id]) got[m.id] = true, done++;  // Bug 5 can make up names.
  }
  void wake(World& w) override {
    if (asked < kItems) asked++;
    const u32 times = 1 + sim.wild(kClient);
    for (u32 id = 1; id <= asked; id++)
      for (u32 i = 0; i < times && !got[id]; i++) w.send(kPrimary, bytes(Msg{Msg::Add, 0, id}));
    if (done < kItems) w.wake_at(w.now() + 50 * kMs);
  }
};

void inspect(Sim& sim, bool honest) {
  if (!sim.lives(kClient)) return;  // A death before the client's first moment.
  const auto a = parse(sim.disk(kPrimary).substr(0, whole(sim.disk(kPrimary)))), b = parse(sim.disk(kBackup).substr(0, whole(sim.disk(kBackup))));
  sim.check(b.size() <= a.size() && std::equal(b.begin(), b.end(), a.begin()), "the two logs disagree");
  std::set<u32> once(a.begin(), a.end());
  sim.check(once.size() == a.size(), "one request is in the log twice");
  auto& got = sim.node<Client>(kClient)->got;
  for (u32 id = 1; id <= kItems; id++)
    if (got[id]) sim.check((!honest || std::find(b.begin(), b.end(), id) != b.end()) && once.contains(id), "a finished item is missing from a disk");
}

// `broken`: which kinds of broken word there are as well. `without`: a kind that is left out.
Scenario scenario(Bug bug, u32 broken = 0, u32 without = 0) {
  Scenario s{bug ? "bug " + std::to_string(bug) + ", " + kBugName[bug] : kBugName[bug], 3, {}, {}, {}};
  s.plan.active = 4 * kSec;
  s.plan.calm = 2 * kSec;
  s.plan.longest = kSec;
  s.plan.mortal = 1u << kPrimary | 1u << kBackup;
  s.plan.liars = 1u << kBackup;
  s.plan.wild = 1u << kClient;
  s.plan.kinds = (s.plan.kinds | broken) & ~without;
  if (broken) s.name += broken == only({Jump}) ? ", clocks that jump" : ", the backup has a bad disk";
  // An alarm waits for as long as a clock went back, so there has to be time for that. It can go back twice.
  s.plan.max_jump = 16 * kSec;
  if (broken == only({Jump})) s.plan.calm = 20 * kSec;
  const bool honest = !(broken & only({Lie, Rot}));
  s.body = [bug, honest, plan = s.plan](Sim& sim) {
    sim.pack = [](NodeId, NodeId, std::string_view m) {
      const u32 sum = crc32(m.data(), m.size());
      return std::string(bytes(sum)).append(m);
    };
    sim.unpack = [bug](NodeId, NodeId, std::string& m) {
      u32 sum;
      if (m.size() < sizeof sum) return false;
      memcpy(&sum, m.data(), sizeof sum), m.erase(0, sizeof sum);
      return bug == TrustTheLine || sum == crc32(m.data(), m.size());
    };
    sim.describe = [](std::string_view t) {
      Msg m;
      if (t.size() != sizeof m) return std::to_string(t.size()) + " bytes";
      memcpy(&m, t.data(), sizeof m);
      constexpr const char* name[]{"add", "done", "copy", "have"};
      return std::string(m.type < 4 ? name[m.type] : "?") + (m.n ? " #" + std::to_string(m.n) : "") + (m.id ? " item " + std::to_string(m.id) : "");
    };
    auto mend = [bug](std::string_view stored) { return whole(stored, bug); };
    sim.add("primary", [bug] { return std::make_unique<Copier>(true, bug); }, mend);
    sim.add("backup", [bug] { return std::make_unique<Copier>(false, bug); }, mend);
    sim.add("client", [&] { return std::make_unique<Client>(sim); });
    u64 seen = 0;  // Look after each death, and each time the client was told something.
    while (sim.step(plan.active + std::max(plan.calm, 4 * kSec + sim.set_back()))) {
      auto* client = sim.node<Client>(kClient);
      if (const u64 now = sim.deaths() * 1000 + (client ? client->done : 0); std::exchange(seen, now) != now) inspect(sim, honest);
    }
    if (!sim.failure().empty()) return;
    inspect(sim, honest);
    // A bad place may still wait for the next start. But what the backup has in memory is made up for.
    sim.check(sim.node<Copier>(kBackup)->ids == sim.node<Copier>(kPrimary)->ids, "it healed but the backup lacks something");
    sim.check(sim.node<Client>(kClient)->done == kItems, "it healed but never finished");
  };
  return s;
}
// The primary's clock goes back twice, further than the calm is long, and the backup misses an item in between.
Scenario back_twice() {
  Scenario s = scenario(None, only({Jump}));
  s.name = "correct code, a clock goes back twice";
  s.aim = [](u64 seed) {
    auto r = [&](u64 k, u64 n) { return i64(mix(seed, k) % n) * kMs; };
    const i64 first = kSec + r(1, 500), dies = 2 * kSec + r(2, 500), second = 3 * kSec + r(3, 500);
    return std::vector<Fault>{{Jump, kPrimary, 0, first, first, -12 * kSec - r(4, 4000), 0}, {Kill, kBackup, 0, dies, dies + 100 * kMs, 0, mix(seed, 5)}, {Jump, kPrimary, 0, second, second, -12 * kSec - r(6, 4000), 0}};
  };
  return s;
}
// Where a mistake shows.
Scenario scenario_of(u64 bug) { return scenario(Bug(bug), bug < TrustTheLine ? 0 : only({kNeeds[bug]}) & kBrokenWord); }

// One lucky seed proves little, so start from 25 different places.
int hunt(u64 most) {
  int bad = 0;
  printf("runs until found, 25 tries each\n   median     worst    pretend hours at the median\n");
  for (int b = 1; b < kBugs; b++) {
    std::vector<u64> took;
    for (u64 i = 0; i < 25; i++) {
      u64 first = 1 + i * 1'000'000'000;
      Tally t = search(scenario_of(u64(b)), first, most, 8);
      if (!t.failure.empty()) took.push_back(t.failed_seed - first + 1);
    }
    std::sort(took.begin(), took.end());
    if (took.size() < 25) bad++, printf("  only %zu of 25 tries found it: %s\n", took.size(), kBugName[size_t(b)]);
    else printf("%9llu %9llu %10.2f    %s\n", (unsigned long long)took[12], (unsigned long long)took[24], double(took[12]) * double(scenario_of(u64(b)).plan.active + scenario_of(u64(b)).plan.calm) / 3.6e12, kBugName[size_t(b)]);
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
  if (one) return explore(scenario_of(bug), o);
  Options few = o;
  few.runs = std::min<u64>(o.runs, 500);
  int bad = explore(back_twice(), few) + explore(scenario(None), o) + explore(scenario(None, only({Lie, Rot})), o) + explore(scenario(None, only({Jump})), o);
  for (int b = 1; b < kBugs; b++) {
    Tally t = search(scenario_of(u64(b)), o.first, o.runs, o.threads);
    if (t.failure.empty()) printf("bug %d was NOT found in %llu runs: %s\n", b, (unsigned long long)t.runs, kBugName[size_t(b)]), bad++;
    else print_failure(scenario_of(u64(b)), t.failed_seed, t.failure, 16);
    if (b < TrustTheLine) continue;
    t = search(scenario(Bug(b), 0, only({kNeeds[size_t(b)]})), o.first, o.runs, o.threads);
    if (!t.failure.empty()) printf("bug %d is found without %s too, by seed %llu: %s\n", b, kTroubleName[kNeeds[size_t(b)]], (unsigned long long)t.failed_seed, t.failure.c_str()), bad++;
  }
  return bad != 0;
}
