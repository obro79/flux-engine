// Is a restart from a snapshot and the rest of the log the same as one from the
// whole log? In memory, at many random points. snapshot_files.cpp does it with files.
//
//   build/snapshot [WORLDS] [FIRST SEED]
#include <algorithm>
#include <bit>
#include <cstddef>

#include "snapshot_world.hpp"
using namespace flux;

namespace {
u64 jumps = 0, forgot = 0;

// One node reads everything. Another is replaced again and again by a new
// one that read a snapshot. A third never forgets anything.
void same_state(u64 commands) {
  Random rnd{seed * 2654435769 + 1};
  const u32 room = rnd.below(2) ? kRoom : 1500;  // The second is seldom full.
  const snapshot::Choice choice{1 + rnd.below(200), size_t(1 + rnd.below(500)), 0, false, room};
  Traffic traffic{rnd, {}, {}};
  Outside w;
  auto live = std::make_unique<VenueNode>(room, choice.reports);
  live->start(w, "");
  Both whole(choice);
  auto jumped = std::make_unique<Both>(choice);
  Both all({~u64(0), 1 << 18, 0, false, room});
  size_t read = 0;
  auto follow = [&] {
    each_command(std::string_view(w.log).substr(read), [&](const Command& c) { whole.take(c), jumped->take(c), all.take(c); });
    read = w.log.size();
  };
  auto jump = [&] {
    const std::string state = whole.state();
    CHECK(jumped->state() == state && snapshot::state_of(*live) == snapshot::state_of(whole.venue));
    const std::string a = snapshot::state_of(jumped->venue), b = snapshot::state_of(jumped->repair);
    jumped = std::make_unique<Both>(choice);
    snapshot::put_into(jumped->venue, a), snapshot::put_into(jumped->repair, b);
    CHECK(jumped->state() == state);
    jumps++;
  };
  for (u64 i = 0; i < commands; i++) {
    w.clock += i64(rnd.below(1000)) - 300;  // Clocks go back sometimes, too.
    traffic.give(*live, w), live->wake(w), w.out.clear();
    if (rnd.below(500) == 0) live = std::make_unique<VenueNode>(room, choice.reports), live->start(w, w.log), w.out.clear();
    follow();
    if (rnd.below(200) == 0) jump();
  }
  if (rnd.below(2)) jump();  // The snapshot may be all there is, if the end of the log was lost.
  // What is kept is the end of what there was, and is counted right.
  for (u16 t = 1; t < Traffic::kWho; t++) {
    auto &some = whole.venue.reports(t), &every = all.venue.reports(t);
    CHECK(some.size() == every.size() && some.forgotten() == every.size() - std::min<u64>(every.size(), choice.reports));
    for (size_t i = some.forgotten(); i < some.size(); i++) CHECK(bytes(some[i]) == bytes(every[i]));
    CHECK(some.session_of(some.forgotten()) == every.session_of(some.forgotten()));
    forgot += some.forgotten();
  }
  // The next start may keep less than the run that took the snapshot. That is as if it had
  // always been so. Or more, and then only what was forgotten before is missing.
  for (bool more : {false, true}) {
    snapshot::Choice other = choice;
    other.reports = more ? choice.reports * 2 : 1 + rnd.below(choice.reports);
    other.changes = more ? choice.changes * 2 : 1 + rnd.below(choice.changes);
    Both replayed(other), read_back(other);
    each_command(w.log, [&](const Command& c) { replayed.take(c); });
    snapshot::put_into(read_back.venue, snapshot::state_of(whole.venue)), snapshot::put_into(read_back.repair, snapshot::state_of(whole.repair));
    if (more) replayed.venue.forget_as(read_back.venue), replayed.repair.forget_as(read_back.repair);
    CHECK(read_back.state() == replayed.state());
  }
  // From here on both are the exchange, and hear the same. Every answer must be the same.
  Outside w1, w2, w3;
  w1.clock = w2.clock = rnd.below(2) ? w.clock : 5;  // Its machine may have started again.
  whole.venue.start(w1, ""), jumped->venue.start(w2, "");
  Traffic again = traffic;
  size_t seen = 0;
  for (int i = 0; i < 2000; i++) {
    w1.clock = w2.clock += 100;
    traffic.give(whole.venue, w1), again.give(jumped->venue, w2);
    if (rnd.below(4) == 0) whole.venue.wake(w1), jumped->venue.wake(w2);
    each_command(std::string_view(w1.log).substr(seen), [&](const Command& c) { whole.repair.follow(c), jumped->repair.follow(c), all.repair.follow(c); });
    seen = w1.log.size();
    std::string ask;
    const u64 last = whole.repair.changes(), first = last - std::min(last, rnd.below(2 * choice.changes)) + rnd.below(3);
    const bool range = rnd.below(9);
    write_packet(ask, range ? Pack::AskRange : Pack::AskSnapshot, {rnd.below(9) ? whole.venue.session() : 1, 0, 0}, w1.clock, first, nullptr, u32(rnd.below(50)), 0, rnd.below(2) ? 0 : Matcher::spot(kStock[rnd.below(3)], u8(rnd.below(2)), 998 + u32(rnd.below(8))));
    whole.repair.receive(w1, 99, ask), jumped->repair.receive(w2, 99, ask);
    CHECK(w1.out == w2.out && w1.log == w2.log);
    // And true: the same as from one that forgets nothing, or a snapshot if the first change is gone.
    w3.clock = w1.clock, w3.out.clear(), all.repair.receive(w3, 99, ask);
    CHECK(range && last >= std::bit_ceil(choice.changes) && first <= last - std::bit_ceil(choice.changes) ? w1.out.back().second[offsetof(Packet, kind)] == char(Pack::Snapshot) : w1.out.back() == w3.out.back());
    w1.out.clear(), w2.out.clear();
  }
}

// What random traffic never does: the last trader, program names that need all 64 bits, the
// first and the last price, the last stock, the largest quantity, a command that stops after kMaxTrades.
void edges() {
  const snapshot::Choice choice{5000, 5000, 0, false, kMaxTrades + 10};
  Both whole(choice), jumped(choice);
  std::array<u64, kTraders> id{};
  i64 t = 1;
  constexpr i64 kName = 1'766'000'000'000'000'000;  // Programs are named by the time they start.
  auto make = [&](u16 who, Act act, u8 side, u32 price, u32 qty, u64 target = 0) { return Command{++t, ++id[who], target, kName + who, price, qty, who, act, side, kStocks - 1, kCommandMagic}; };
  auto login = [&](u16 who, i64 name) { return Command{++t, 0, 0, name, 0, 0, who, Act::Login, 0, 0, kCommandMagic}; };
  whole.take(session_mark(1));
  for (u16 who : {u16(1), u16(254), u16(255)}) whole.take(login(who, kName)), whole.take(login(who, kName + who));
  whole.take(make(255, Act::PostOnly, 1, kPrices - 1, kMaxQty));
  whole.take(make(254, Act::Limit, 0, kPrices - 1, kMaxQty - 7));  // All but 7 of it trades.
  for (u32 i = 0; i <= kMaxTrades; i++) whole.take(make(255, Act::Limit, 0, 1 + i % 3, 1));
  snapshot::put_into(jumped.venue, snapshot::state_of(whole.venue)), snapshot::put_into(jumped.repair, snapshot::state_of(whole.repair));
  // Nobody gets an answer about prices before the new session has begun.
  Outside w1, w2;
  std::string ask;
  write_packet(ask, Pack::AskSnapshot, {1, 0, 0}, 5, 1, nullptr, 0);
  jumped.repair.receive(w2, 99, ask);
  CHECK(w2.out.empty());
  for (const Command& c : {make(255, Act::Replace, 1, kPrices - 1, kMaxQty - 2, 1),  // Keeps its place, 5 left.
                           make(1, Act::Market, 1, 0, kMaxQty), make(1, Act::Market, 1, 0, kMaxQty), make(254, Act::Market, 0, 0, 100)})
    whole.take(c), jumped.take(c);
  bool stopped = false;
  for (const Report& r : whole.venue.reports(1)) stopped |= r.why == Why::TooManyTrades;
  CHECK(stopped);
  CHECK(whole.state() == jumped.state());
  // The program that was replaced is still known as that, and the newest one is let in.
  for (i64 name : {kName, kName + 255}) {
    const Command c = login(255, name);
    whole.venue.receive(w1, 16, bytes(c)), jumped.venue.receive(w2, 16, bytes(c));
    CHECK(w1.out == w2.out && jumped.venue.logged_in(16, c) == (name != kName));
    CHECK(w1.log.empty() && w2.log.empty());  // Neither is new.
  }
}
}  // namespace

int main(int argc, char** argv) {
  const u64 worlds = argc > 1 ? strtoull(argv[1], nullptr, 10) : 24;
  seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1;
  for (u64 i = 0; i < worlds; i++, seed++) same_state(5000);
  edges();
  CHECK(jumps > worlds && forgot);
  printf("ok   %llu worlds, %llu jumps to a snapshot, %llu reports forgotten\n", (unsigned long long)worlds, (unsigned long long)jumps, (unsigned long long)forgot);
  return 0;
}
