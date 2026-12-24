// The exchange on two machines (src/safe.hpp) in the pretend world: two machines,
// the witness, three traders of which one also has a second program that takes
// over from the first, and a price follower on two lines.
//
// Five things are always true. The truth is worked out here, from released
// records alone, with a book so simple that it is plainly right.
//  1. A report that a trader sees is in the final log: same number, same content.
//  2. Every command is done once, as it was sent, and only for the newest program.
//     A program that was let in is in the log, and nothing of an older one follows.
//  3. Both machines have the same records, reports, changes and book, record by
//     record, and those are the simple book's.
//  4. A follower uses every change once and in order, across takeovers, and prices
//     it calls good are never older than its own limit.
//  5. When the faults end, everybody gets every answer. Or the pair may have
//     stopped for good, but only if the notes on the disks say that it must.
#include "safe_world.hpp"

namespace {
std::string words(std::string_view m) {
  if (m.size() > 4 && m.size() % 8 == 4) m.remove_prefix(4);
  Packet h;
  std::string_view body;
  if (read_packet(m, h, body)) {
    constexpr const char* name[]{"changes from ", "heartbeat, next is ", "snapshot up to ", "asks from ", "asks for a snapshot, has "};
    return name[size_t(h.kind)] + std::to_string(h.first) + " in session " + std::to_string(h.session);
  }
  if (m.size() == sizeof(Command)) {
    Command c;
    memcpy(&c, m.data(), sizeof c);
    return (c.act == Act::Login ? "login, has report " : "command ") + std::to_string(c.id);
  }
  Report r;
  if (memcpy(&r, m.data(), std::min(m.size(), sizeof r)); m.size() == sizeof r && r.magic == kReportMagic)
    return r.number ? "report " + std::to_string(r.number) : (r.what == What::Welcome ? "welcome" : "refused, " + std::to_string(int(r.why)));
  pair::Msg p;
  if (m.size() < sizeof p) return "go";
  memcpy(&p, m.data(), sizeof p);
  constexpr const char* name[]{"?", "poll", "would", "ask", "vote", "append", "confirm"};
  return std::string(name[size_t(p.kind) % 7]) + (p.yes ? " yes" : "") + " term " + std::to_string(p.term) + " seq " + std::to_string(p.seq) + " released " + std::to_string(p.released) + " +" + std::to_string(m.size() - sizeof p);
}

Scenario scenario(std::string name, u32 mortal, int blank_in_10 = 0, int stays_dead = 0, bool memory = false) {
  Scenario s{std::move(name), kNodes, {}, {}, {}};
  s.plan.active = 4 * kSec;
  s.plan.calm = 4 * kSec;
  s.plan.longest = kSec;
  s.plan.most = 16;
  s.plan.mortal = mortal;
  s.plan.stays_dead = stays_dead;
  s.body = [plan = s.plan, blank_in_10, memory](Sim& sim) {
    sim.describe = words;
    Truth truth(sim);
    u64 disks = 0;
    // With `memory` a machine never syncs. A killed program finds all it wrote. After
    // the loss of the machine nobody can tell what is missing, so nothing is used.
    bool restarted[kNodes]{};
    sim.before_loss = [&](NodeId id) { restarted[id] = true; };
    auto mend = [&](NodeId i, std::string_view stored) -> size_t {
      if (i < 2 && int(mix(sim.seed(), 0xB1A + i, sim.lives(kExchange + i)) % 10) < blank_in_10 && sim.lives(kExchange + i)) return disks++, 0;
      if (i < 2 && memory && std::exchange(restarted[kExchange + i], false)) return disks++, 0;
      sim.check(!pair::damaged(stored), "a power cut was mistaken for damage");
      return pair::whole(stored);
    };
    sim.add("pacer", [] { return std::make_unique<Pacer>(); });
    for (auto relay : {"line A", "line B", "repair"}) sim.add(relay, [] { return std::make_unique<Relay>(); });
    for (NodeId i : {0u, 1u})
      sim.add("machine " + std::to_string(i), [&, i] {
        pair::Config c;
        if (sim.lives(kExchange + i) && sim.disk(kExchange + i).empty()) c.blank = ++disks;
        return std::make_unique<Machine>(i, c, !memory);
      }, [&, i](std::string_view stored) { return mend(i, stored); });
    sim.add("witness", [] { return std::make_unique<Witness>(); }, [&](std::string_view stored) { return mend(2, stored); });
    sim.add("follower", [&] { return std::make_unique<Watcher>(truth); });
    for (NodeId i = 0; i < 4; i++)
      sim.add("trader " + std::to_string(kWho[i]) + "ab"[i == 3], [&, i] { return std::make_unique<Clicker>(truth, kWho[i], u32(sim.lives(kTrade + i)), sim.seed() * 4 + i, i == 3 ? u32(mix(sim.seed(), 0xB) % 300) : 0); });
    while (sim.step(plan.active + plan.calm)) truth.look();
    if (sim.failure().empty()) finish(sim, truth, disks);
  };
  return s;
}
i64 some(u64 seed, u64 which, i64 most) { return i64(mix(seed, 0xA1, which) % u64(most)); }
// Machine 0 leads and is cut off from the other two, but not from the outside. What
// the witness said before that arrives late, so it goes on believing for long. The
// follower hears nobody else. Trader 1 has traded with machine 1 when it comes back
// to machine 0, and trader 3 starts a new program there. Later machine 0 leads again.
std::vector<Fault> old_leader(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), back = t + 330 * kMs + some(seed, 2, 100 * kMs), end = t + kSec, again = end + 300 * kMs, reborn = t + some(seed, 3, 500 * kMs);
  std::vector<Fault> f{{Split, 4, 5, t, end, 0, 1}, {Split, 4, 6, t, end, 0, 1}, {Delay, 6, 4, t - 150 * kMs, t, 450 * kMs, mix(seed, 5)}, {Split, 8, 4, t, back, 0, 1}, {Split, 8, 5, back, end, 0, 1}, {Split, 9, 4, t, end, 0, 1}};
  for (NodeId line : {1u, 2u, 3u}) f.push_back({Cut, 5, line, t, end, 0, 1});
  f.push_back({Kill, 10, 0, reborn, reborn + 100 * kUs, 0, 1, false, 0});
  f.push_back({Kill, 5, 0, again, again + kSec, 0, mix(seed, 4)});
  return f;
}
// Machine 0 dies, perhaps before machine 1 knows what it told the traders. And the
// witness is slow, so for a while machine 1 has won and is not sure of that yet.
std::vector<Fault> winner_not_sure(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec);
  return {{Kill, 4, 0, t, t + kSec, 0, mix(seed, 2)}, {Slow, 6, 0, t, t + kSec, 10 * kMs + some(seed, 3, 50 * kMs), 1}};
}
// Machine 1 is so slow to confirm that a login is sent twice before it is in the
// log. Meanwhile both programs of trader 1 start again.
std::vector<Fault> logins_on_their_way(u64 seed) {
  i64 t = 2 * kSec + some(seed, 1, kSec);
  std::vector<Fault> f{{Freeze, 5, 0, t, t + 190 * kMs, 0, 1, false, 0}};
  for (NodeId trader : {8u, 11u})
    if (i64 at = t + some(seed, trader, 200 * kMs); some(seed, trader + 9, 3)) f.push_back({Kill, trader, 0, at, at + 100 * kUs, 0, 1, false, 0});
  return f;
}
Scenario aimed(std::string name, std::vector<Fault> (*aim)(u64)) {
  Scenario s = scenario(std::move(name), 0);
  s.aim = aim;
  return s;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  Options o(n, a);
  int failed = 0;
  constexpr u32 kMachines = 0b111 << kExchange, kAnybody = 0xffe;
  for (auto& s : {aimed("safe, an old leader goes on talking", old_leader), aimed("safe, a winner that is not sure yet", winner_not_sure),
                  aimed("safe, logins still on their way", logins_on_their_way), scenario("safe", kAnybody), scenario("safe, only the exchange", kMachines), scenario("safe, one machine may never return", kMachines, 0, 300), scenario("safe, any restart may bring a blank disk", kMachines, 3),
                  scenario("safe, stored in memory only", kMachines, 0, 0, true)}) {
    failed += explore(s, o);
    printf("  %llu takeovers, %llu programs replaced, %llu times stopped for good, %llu jumps by snapshot\n  oldest prices called good: %.1f ms\n\n", (unsigned long long)takeovers.exchange(0),
           (unsigned long long)replaced.exchange(0), (unsigned long long)stopped.exchange(0), (unsigned long long)jumps.exchange(0), double(oldest.exchange(0)) / 1e6);
  }
  return failed;
}
