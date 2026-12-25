// What the two tests of snapshots share: traders who send all kinds of commands, and
// the state that a restart has to bring back.
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "venue_snapshot.hpp"

#define CHECK(x) \
  do { \
    if (!(x)) printf("%s:%d: %s (seed %llu)\n", __FILE__, __LINE__, #x, (unsigned long long)seed), exit(1); \
  } while (0)

namespace flux {
inline u64 seed = 0;
struct Random {
  u64 s;
  u64 below(u64 n) {
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return (s >> 11) % n;
  }
};
struct Outside : World {  // Keeps all that a node sends and logs.
  i64 clock = 1000;
  std::string log;
  std::vector<std::pair<NodeId, std::string>> out;
  i64 now() override { return clock; }
  void send(NodeId to, std::string_view m) override { out.emplace_back(to, m); }
  void wake_at(i64) override {}
  void append(std::string_view r) override { log += r; }
  void flush() override {}
};

constexpr std::array<u16, 4> kStock{1, 2, kStocks - 1, 0};  // The last does not exist.
constexpr u32 kRoom = 300;  // Is full most of the time.
struct Both {  // All that a restart has to bring back.
  VenueNode venue;
  RepairNode repair;
  explicit Both(const snapshot::Choice& c) : venue(c.orders, c.reports), repair(c.changes, c.orders) {}
  void take(const Command& c) { venue.restore(c), repair.follow(c, true); }
  std::string state() { return snapshot::state_of(venue) + snapshot::state_of(repair); }
};

// A few traders who log in as old and new programs and send all kinds of commands,
// some of them nonsense. The exchange is the real one, so the log is one it would write.
struct Traffic {
  Random rnd;
  static constexpr u16 kWho = 5;
  std::array<u64, kWho> id{};
  std::array<i64, kWho> program{};
  Command next() {
    Command c{};
    c.trader = u16(1 + rnd.below(kWho - 1));
    c.magic = kCommandMagic;
    const u64 roll = rnd.below(100);
    c.act = roll < 5 ? Act::Login : roll < 55 ? Act::Limit : roll < 60 ? Act::Market : roll < 65 ? Act::Ioc : roll < 70 ? Act::PostOnly : roll < 80 ? Act::Cancel : roll < 95 ? Act::Replace : Act(rnd.below(256));
    if (roll < 5 && rnd.below(3) == 0) program[c.trader] = i64(rnd.below(1000));  // Sometimes one that was replaced long ago.
    c.program = program[c.trader];
    c.side = u8(rnd.below(2));
    c.price = 1000 + u32(rnd.below(6)) - (c.side ? 2 : 4);  // Few prices, so that much trades and lines are long.
    c.qty = u32(rnd.below(40));
    c.id = id[c.trader] + 1;
    c.target = c.id - std::min(c.id, 1 + rnd.below(rnd.below(2) ? 3 : 30));
    // Follows from the number of a command, so that a later one can name the same.
    c.stock = kStock[rnd.below(50) ? (c.act == Act::Cancel || c.act == Act::Replace ? c.target : c.id) % 3 : rnd.below(4)];
    return c;
  }
  // Gives one message to the exchange. A login names the trader's true last report, or one from anywhere.
  void give(VenueNode& venue, World& w) {
    Command c = next();
    const auto& all = venue.reports(c.trader);
    if (c.act == Act::Login) c.id = rnd.below(4) ? all.size() - rnd.below(all.size() - all.forgotten() + 1) : rnd.below(all.size() + 2), c.target = c.id >= all.forgotten() && c.id <= all.size() ? u64(all.session_of(c.id)) : 7;
    venue.receive(w, 16 + c.trader, bytes(c));
    if (c.act != Act::Login && venue.logged_in(16 + c.trader, c)) id[c.trader] = c.id;
  }
};
}  // namespace flux
