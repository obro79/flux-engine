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
//
// If one of the three disks breaks its word, all of that still holds until the machine
// that forgot something decides an election (sim_forget.hpp). Then a part of the log may be
// gone. What is left, and checked at the end: nobody goes on with something that is wrong.
// The two machines agree, or one has stopped and said why. A trader who was told more than
// the log has now is stopped, or no machine lets him in any more. A follower has the leader's book, or calls no price good.
// If clocks jump, all holds but for the ages of prices.
#include "pair_files.hpp"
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

struct Setting {
  u32 mortal = 0;        // Which nodes the faults may kill, if they are not aimed.
  int blank_in_10 = 0;   // How many of ten restarts of a machine bring a new disk.
  int stays_dead = 0;    // How many machines in 1000 never return.
  bool memory = false;   // Nothing is synced.
  bool forgets = false;  // The machines take snapshots, and forget what those cover.
  u32 broken = 0;        // Kinds of broken word: a disk's or a clock's.
  std::vector<Fault> (*aim)(u64) = nullptr;
  bool heals = true;     // If not, the run ends one second after the lead was lost, with the faults still there.
};
Scenario scenario(std::string name, const Setting set) {
  Scenario s{std::move(name), kNodes, {}, {}, set.aim};
  s.plan.active = 4 * kSec;
  s.plan.calm = 4 * kSec;
  s.plan.longest = kSec;
  s.plan.most = 16;
  s.plan.mortal = set.mortal;
  s.plan.stays_dead = set.stays_dead;
  s.plan.liars = 0b111 << kExchange;
  s.plan.wild = 0b1111 << kTrade;
  s.plan.kinds |= set.broken;
  s.body = [set, end = set.heals ? s.plan.active + s.plan.calm : 2 * kSec](Sim& sim) {
    sim.describe = words;
    Truth truth(sim);
    truth.timed = !(set.broken & only({Jump}));
    u64 disks = 0;
    bool no_witness = false;  // Its disk was damaged. A new one may not vote, so it stays down.
    // The machines' own lines, prices, and orders: see sim_lines.hpp.
    auto among_us = [](NodeId from, NodeId to) { return from >= kExchange && from <= kExchange + 2 && to >= kExchange && to <= kExchange + 2; };
    auto prices = [](NodeId from, NodeId to) {
      auto of = [](NodeId id) { return id == kWatch || (id > kPacer && id < kExchange); };
      return of(from) || of(to);
    };
    size_t sent = 0;
    sim.pack = [&](NodeId from, NodeId to, std::string_view m) {
      auto out = among_us(from, to) ? framed(m) : prices(from, to) ? std::string(m) : guarded(m);
      return sent = out.size(), out;
    };
    sim.unpack = [&](NodeId from, NodeId to, std::string& m) { return among_us(from, to) ? unframed(sim, m, sent) : from == kRepair ? answered(sim, m, sent) : prices(from, to) || unguarded(m); };
    // With `memory` a machine never syncs. A killed program finds all it wrote. After
    // the loss of the machine nobody can tell what is missing, so nothing is used.
    bool restarted[kNodes]{}, refuses[2]{};
    Released released[2];
    sim.before_loss = [&](NodeId id) {
      restarted[id] = true;
      if (NodeId i = id - kExchange; i < 2) released[i].all.resize(mix(sim.seed(), 0x5EC + i, sim.lives(id)) % (released[i].all.size() + 1));  // Nobody syncs that.
    };
    auto mend = [&](NodeId i, std::string_view stored) -> size_t {
      if (i < 2 && int(mix(sim.seed(), 0xB1A + i, sim.lives(kExchange + i)) % 10) < set.blank_in_10 && sim.lives(kExchange + i)) return disks++, 0;
      if (i < 2 && std::exchange(refuses[i], false)) return disks++, 0;  // Somebody puts in a new disk.
      if (i < 2 && set.memory && std::exchange(restarted[kExchange + i], false)) return disks++, 0;
      if (pair::damaged(stored)) {  // The program refuses to start, and somebody puts in a new disk. But not for the witness.
        sim.check(set.broken & only({Rot, Lie}), "a power cut was mistaken for damage");
        no_witness |= i == 2;
        return disks++, 0;
      }
      const size_t good = pair::whole(stored);
      if (good < sim.told(kExchange + i)) {
        sim.check(set.broken & only({Rot, Lie}), "what was confirmed is gone");
        forgot++, truth.memory.forgot(i);
      }
      return good;
    };
    sim.add("pacer", [] { return std::make_unique<Pacer>(); });
    for (auto relay : {"line A", "line B", "repair"}) sim.add(relay, [] { return std::make_unique<Relay>(); });
    for (NodeId i : {0u, 1u})
      sim.add("machine " + std::to_string(i), [&, i] {
        pair::Config c;
        if (sim.disk(kExchange + i).empty()) released[i] = {};
        if (sim.lives(kExchange + i) && sim.disk(kExchange + i).empty()) c.blank = ++disks;
        auto some = [&](u64 which, u64 most) { return mix(sim.seed(), 0xF0, which) % most; };
        if (set.forgets) c.keep_bytes = some(1, 2) * some(2, 8000), c.part_bytes = 1000 + some(3, 6000), c.piece = 1500 + some(4, 20'000);
        auto m = std::make_unique<Machine>(i, c, !set.memory, truth.memory.decided, set.forgets ? 8 + some(5, 30) : 0, sim.seed() + i, released[i]);
        if (set.forgets && set.broken) m->refuses = &refuses[i];
        if (set.forgets) m->released = [&] { truth.look(); };
        return m;
      }, [&, i](std::string_view stored) { return mend(i, stored); });
    sim.add("witness", [&] {
      auto w = std::make_unique<Witness>(truth.memory.decided);
      w->stopped = no_witness;
      return w;
    }, [&](std::string_view stored) { return mend(2, stored); });
    sim.add("follower", [&] { return std::make_unique<Watcher>(truth); });
    for (NodeId i = 0; i < 4; i++)
      sim.add("trader " + std::to_string(kWho[i]) + "ab"[i == 3], [&, i] { return std::make_unique<Clicker>(truth, kTrade + i, kWho[i], u32(sim.lives(kTrade + i)), sim.seed() * 4 + i, i == 3 && set.heals ? u32(mix(sim.seed(), 0xB) % 300) : 0); });
    while (sim.step(end)) truth.look();
    if (truth.memory.decided) return decided++, sim.failure().empty() ? nobody_is_deceived(sim) : void();
    if (sim.failure().empty()) set.heals ? finish(sim, truth, disks) : all_have_moved(sim, truth);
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
// Machine 0 leads and is cut off from both others. Machine 1 wins, trades and is
// destroyed. Its new disk has forgotten that it led. Machine 0 reaches it again, but not
// the witness. A follower that starts now must not take the old prices for new ones.
std::vector<Fault> forgot_that_it_led(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), dead = t + 300 * kMs + some(seed, 2, 60 * kMs), end = t + 1500 * kMs;
  return {{Split, 4, 6, t, end, 0, 1}, {Split, 4, 5, t, dead, 0, 1}, {Kill, 5, 0, dead, dead + kMs, 0, 1, false, 0}, {Kill, 7, 0, dead + 5 * kMs, dead + 6 * kMs, 0, 1, false, 0}};
}
// The old leader copied an order and never heard that it arrived. The other machine wins
// and tells the trader what became of it. That report bears the OLD leader's session,
// because the order comes before the new mark. Then the trader is back at the old
// leader, which has no such report and must send him on.
std::vector<Fault> told_in_the_old_session(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), back = t + 260 * kMs + some(seed, 2, 100 * kMs), end = t + kSec;
  return {{Cut, 5, 4, t - 20 * kMs, t, 0, 1},  // Its answers are lost, but the orders arrive.
          {Split, 4, 5, t, end, 0, 1},
          {Split, 4, 6, t, end, 0, 1},
          {Delay, 6, 4, t - 150 * kMs, t, 450 * kMs, mix(seed, 5)},  // So the old leader believes for longer.
          {Cut, 0, kAnyone, t, back, 0, 1},                          // No new orders, whose reports would bear the new session.
          {Split, 8, 4, t, back, 0, 1},
          {Split, 8, 5, back, end, 0, 1}};
}
// The leader freezes, the other one takes over, and the follower hears only the old one.
// When that wakes up it speaks before it looks at the pair.
std::vector<Fault> speaks_before_it_looks(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), end = t + 400 * kMs + some(seed, 2, 400 * kMs);
  std::vector<Fault> f{{Freeze, 4, 0, t, end, 0, 1, false, 0}};
  for (NodeId line : {1u, 2u, 3u}) f.push_back({Cut, 5, line, t, end + 200 * kMs, 0, 1});
  return f;
}
// Machine 0 takes orders that nobody else has. Machine 1 wins and has them dropped, but no
// trader reaches it. Then it dies and machine 0 leads again. It must take them once more.
std::vector<Fault> dropped_and_back(u64 seed) {
  i64 t = kSec + some(seed, 1, 500 * kMs), level = t + 280 * kMs + some(seed, 2, 60 * kMs), dies = level + 60 * kMs + some(seed, 3, 40 * kMs), end = dies + 800 * kMs;
  std::vector<Fault> f{{Split, 4, 5, t, level, 0, 1}, {Split, 4, 6, t, level, 0, 1}, {Kill, 5, 0, dies, end, 0, 1, false, 0}};
  for (NodeId trader : {8u, 9u, 10u, 11u}) f.push_back({Split, 5, trader, t, end, 0, 1});
  return f;
}
// Machine 1 takes over. The follower hears of the new session but gets no answer from it,
// so it can not compare the clocks. Then it hears no more prices, and must not go by the
// old machine's clock and call the last ones good.
// The traders need most of a second to move, and only then is there a price to miss.
std::vector<Fault> clocks_not_compared(u64 seed) {
  i64 t = 2 * kSec + some(seed, 1, kSec), quiet = t + 250 * kMs + some(seed, 2, 150 * kMs), end = t + 2 * kSec;
  return {{Kill, 4, 0, t, end, 0, 1, false, 0}, {Cut, 5, 3, t, end, 0, 1}, {Cut, 5, 1, quiet, end, 0, 1}, {Cut, 5, 2, quiet, end, 0, 1}};
}
// Machine 0 wins with the vote of machine 1 alone. That one's disk lied, and it loses power
// and with it the vote. Then it wins the same term with the vote of the witness.
std::vector<Fault> forgotten_vote(u64 seed) {
  const i64 t = 500 * kMs + some(seed, 1, 500 * kMs), dies = t + 200 * kMs + some(seed, 2, 100 * kMs), back = dies + 200 * kMs + some(seed, 3, 400 * kMs);
  return {{Kill, 4, 0, t, t + 100 * kUs, 0, 1}, {Split, 4, 6, t, back, 0, 1}, {Split, 5, 6, t, dies, 0, 1}, {Lie, 5, 0, t, dies + 50 * kMs, 0, 1}, {Power, 5, 0, dies, dies + 3 * kMs, 0, mix(seed, 5)}, {Split, 4, 5, dies, back, 0, 1}};
}
// The follower hears no prices for a while, again and again. The repair service keeps the last 8
// changes, so each time the follower needs all books, in parts of 9 prices. Meanwhile the machines
// die, and come back with a snapshot of their own.
std::vector<Fault> follower_falls_behind(u64 seed) {
  std::vector<Fault> f;
  i64 t = kSec + some(seed, 1, 500 * kMs);
  for (u64 i = 0; i < 6; i++) {
    const i64 heard = t + 30 * kMs + some(seed, 10 + i, 200 * kMs), dies = heard - 5 * kMs + some(seed, 20 + i, 15 * kMs);
    f.push_back({Cut, 1, 7, t, heard, 0, 1}), f.push_back({Cut, 2, 7, t, heard, 0, 1});
    if (i % 2) f.push_back({some(seed, 30 + i, 2) ? Kill : Power, NodeId(4 + some(seed, 40 + i, 2)), 0, dies, dies + 50 * kMs + some(seed, 50 + i, 300 * kMs), 0, mix(seed, 60 + i)});
    t = heard + 100 * kMs + some(seed, 70 + i, 400 * kMs);
  }
  return f;
}
// One trader sends far more at once than the leader can do in one go, and then the leader is slow. All of
// that is released at once, so between two goes there is always a change that is out and that nobody was told.
std::vector<Fault> flooded_and_slow(u64 seed) {
  const i64 t = kSec + some(seed, 1, kSec), slow = t + some(seed, 2, 60 * kMs);
  return {{Wild, NodeId(8 + some(seed, 3, 3)), 0, t, t + 50 * kMs, 50 + some(seed, 4, 60), 1}, {Slow, 4, 0, slow, slow + 600 * kMs, 3 * kMs + some(seed, 5, 15 * kMs), 1}};
}
// Machine 0 is cut off after a second and stays so. The traders reach both all the time.
std::vector<Fault> cut_off_for_good(u64) { return {{Split, 4, 5, kSec, 60 * kSec, 0, 1}, {Split, 4, 6, kSec, 60 * kSec, 0, 1}}; }

// The pretend world takes one thing on trust: what was flushed is out of the program, so
// a kill can not take it. Also when nothing is synced. This asks the real journal.
bool flushed_is_out_of_the_program() {
  char dir[] = "/tmp/flux-sim-safe-XXXXXX";
  if (!mkdtemp(dir)) fail("make a folder");
  bool good = true;
  for (bool disk : {true, false}) {
    const std::string path = std::string(dir) + "/journal" + (disk ? "-disk" : "-memory");
    pair::Journal journal(path, true, disk);
    journal.add("told"), journal.flush();
    good &= std::filesystem::file_size(path) == 4;
  }
  std::filesystem::remove_all(dir);
  if (!good) printf("the real journal FAILS: what a machine has confirmed is still inside the program\n");
  return good;
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  Options o(n, a);
  int failed = !flushed_is_out_of_the_program();
  u64 number = 0;
  constexpr u32 kMachines = 0b111 << kExchange, kAnybody = 0xffe;
  for (auto& s : {scenario("safe, an old leader goes on talking", {.aim = old_leader}),
                  scenario("safe, a winner that is not sure yet", {.aim = winner_not_sure}),
                  scenario("safe, logins still on their way", {.aim = logins_on_their_way}),
                  scenario("safe, a new disk has forgotten that it led", {.blank_in_10 = 10, .aim = forgot_that_it_led}),
                  scenario("safe, told more in the old session", {.aim = told_in_the_old_session}),
                  scenario("safe, a leader wakes up and speaks at once", {.aim = speaks_before_it_looks}),
                  scenario("safe, orders are dropped and the lead comes back", {.aim = dropped_and_back}),
                  scenario("safe, the clocks can not be compared", {.aim = clocks_not_compared}),
                  scenario("safe, traders leave a machine that is cut off", {.aim = cut_off_for_good, .heals = false}),
                  scenario("safe, a disk forgets the vote that decided", {.broken = only({Lie}), .aim = forgotten_vote}),
                  scenario("safe", {.mortal = kAnybody}),
                  scenario("safe, only the exchange", {.mortal = kMachines}),
                  scenario("safe, one machine may never return", {.mortal = kMachines, .stays_dead = 300}),
                  scenario("safe, any restart may bring a blank disk", {.mortal = kMachines, .blank_in_10 = 3}),
                  scenario("safe, one disk breaks its word", {.mortal = kMachines, .broken = only({Lie, Rot})}),
                  scenario("safe, clocks that jump", {.mortal = kAnybody, .broken = only({Jump})}),
                  scenario("safe, stored in memory only", {.mortal = kMachines, .memory = true}),
                  scenario("safe, records are forgotten", {.mortal = kMachines, .forgets = true}),
                  scenario("safe, records are forgotten, one machine may never return", {.mortal = kMachines, .stays_dead = 300, .forgets = true}),
                  scenario("safe, records are forgotten, any restart may bring a blank disk", {.mortal = kMachines, .blank_in_10 = 3, .forgets = true}),
                  scenario("safe, records are forgotten, stored in memory only", {.mortal = kMachines, .memory = true, .forgets = true}),
                  scenario("safe, records are forgotten, one disk breaks its word", {.mortal = kMachines, .forgets = true, .broken = only({Lie, Rot})}),
                  scenario("safe, records are forgotten, the follower falls behind", {.blank_in_10 = 3, .forgets = true, .aim = follower_falls_behind}),
                  scenario("safe, a slow leader is flooded with orders", {.aim = flooded_and_slow}),
                  scenario("safe, records are forgotten, a slow leader is flooded with orders", {.forgets = true, .aim = flooded_and_slow})}) {
    if (++number < o.from) continue;
    failed += explore(s, o);
    printf("  %llu takeovers, %llu programs replaced, %llu times stopped for good, %llu jumps by snapshot, %llu snapshots given to the other machine\n  oldest prices called good: %.1f ms\n", (unsigned long long)takeovers.exchange(0),
           (unsigned long long)replaced.exchange(0), (unsigned long long)stopped.exchange(0), (unsigned long long)jumps.exchange(0), (unsigned long long)given.exchange(0), double(oldest.exchange(0)) / 1e6);
    if (const u64 times = forgot.exchange(0)) printf("  %llu times a disk forgot, %llu runs in which that decided an election: %llu machines and %llu traders stopped, %llu traders were not let in any more\n", (unsigned long long)times, (unsigned long long)decided.exchange(0), (unsigned long long)halted.exchange(0), (unsigned long long)warned.exchange(0), (unsigned long long)held.exchange(0));
    printf("\n");
  }
  if (number < o.from) return puts("there are not so many scenarios"), 2;
  return failed;
}
