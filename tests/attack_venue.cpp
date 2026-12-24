// Attacks on the exchange's Nodes. Each case fails while the fault it names is there.
//
//   build/attack_venue          every case
//   build/attack_venue NAME     one of: half begin forgot twins sweep
#include <chrono>

#include "feed.hpp"
#include "venue.hpp"
using namespace flux;

namespace {
// Sends are kept. The test decides what is delivered.
struct Desk : World {
  i64 clock = 1'000'000;
  std::string log;
  std::vector<std::pair<NodeId, std::string>> out;
  i64 now() override { return clock; }
  void send(NodeId to, std::string_view m) override { out.emplace_back(to, m); }
  void wake_at(i64) override {}
  void append(std::string_view r) override { log += r; }
  void flush() override {}
};
int failed = 0;
void expect(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  failed += !ok;
}
Command order(u16 who, u64 id, Act act, u8 side = 0, u32 price = 0, u32 qty = 1) { return {0, id, 0, price, qty, who, act, side, kCommandMagic}; }

// One order trades through 60 prices. Its changes fill three packets. After the
// first, the follower holds a book that never existed at the exchange, and
// Md.last says so, but nothing reads it.
void half() {
  Desk w, repair, c;
  VenueNode venue(1000);
  RepairNode fix(1024, 1000);
  venue.start(w, "");
  venue.receive(w, 16, bytes(order(1, 0, Act::Login)));
  for (u32 i = 1; i <= 60; i++) venue.receive(w, 16, bytes(order(1, i, Act::Limit, 1, 1000 + i, 1)));
  each_command(w.log, [&](const Command& x) { fix.follow(x); });
  w.out.clear();
  venue.wake(w);

  struct Eye : FeedNode {
    std::vector<u32> asks;
    void on_book(World&) override { asks.push_back(best(1)); }
  } feed;
  feed.start(c, "");
  auto deliver = [&](u32 n = ~0u) {  // Line A only, in order.
    for (auto& [to, m] : w.out)
      if (to == kLineA && n && n--) feed.receive(c, kLineA, m);
  };
  auto answer = [&] {
    auto asks = std::exchange(c.out, {});
    for (auto& [to, m] : asks) fix.receive(repair, 99, m);
    for (auto& [to, m] : std::exchange(repair.out, {})) feed.receive(c, kRepair, m);
  };
  deliver(), answer(), c.clock++, feed.wake(c), answer();
  expect(feed.good() && feed.best(1) == 1001, "half: the follower starts good, with the best offer at 1001");
  venue.receive(w, 17, bytes(order(2, 0, Act::Login)));
  venue.wake(w), w.out.clear(), feed.asks.clear();
  venue.receive(w, 17, bytes(order(2, 1, Act::Market, 0, 0, 60)));
  expect(venue.book().resting() == 0, "half: the exchange's book is empty after one command");
  venue.wake(w);
  deliver(1);  // The rest is still on its way.
  printf("     after 1 packet of 3: good=%d best offer=%u, told the strategy %zu time(s)\n", feed.good(), feed.best(1), feed.asks.size());
  expect(!feed.good() && feed.asks.empty(), "half: a book half way through one command is not called good");
}

// Act::Begin is the exchange's own mark for a new session. A trader can send it.
void begin() {
  Desk w;
  VenueNode venue(1000);
  venue.start(w, "");
  venue.receive(w, 16, bytes(order(1, 0, Act::Login)));
  w.clock += 1000;
  i64 session = venue.session();
  size_t kept = w.log.size();
  w.out.clear();
  venue.receive(w, 16, bytes(order(1, 1, Act::Begin)));
  venue.wake(w);
  int answers = 0;
  for (auto& [to, m] : w.out) answers += to == 16;
  expect(venue.session() == session, "begin: a trader's message cannot start a new session");
  expect(answers == 1, "begin: every command gets exactly one answer");
  venue.receive(w, 16, bytes(order(1, 1, Act::Begin)));
  expect(w.log.size() <= kept + sizeof(Command), "begin: command 1 is logged once");
}

// A trader program starts with an empty memory. It is welcomed and told that 5
// commands are taken. Before their reports arrive the machine dies and the log
// loses 3 of them. It is never told, and never trades again.
void forgot() {
  Desk w, c;
  auto venue = std::make_unique<VenueNode>(1000);
  venue->start(w, "");
  venue->receive(w, 16, bytes(order(1, 0, Act::Login)));
  for (u32 i = 1; i <= 5; i++) venue->receive(w, 16, bytes(order(1, i, Act::Limit, 0, 1000, 1)));
  venue->wake(w), w.out.clear();

  bool told = false;
  TraderNode trader(1);
  auto talk = [&](NodeId at) {
    for (int turns = 0; turns < 20; turns++) {
      for (auto& [to, m] : std::exchange(c.out, {})) venue->receive(w, at, m);
      venue->wake(w);
      for (auto& [to, m] : std::exchange(w.out, {}))
        if (to == at) try {
            trader.receive(c, kExchange, m);
          } catch (const std::runtime_error&) {
            told = true;
          }
    }
  };
  trader.start(c, "");
  for (auto& [to, m] : std::exchange(c.out, {})) venue->receive(w, 17, m);
  trader.receive(c, kExchange, w.out.front().second);  // Welcome, and then the machine dies.
  expect(trader.ready(), "forgot: the trader was welcomed");
  std::string kept = w.log.substr(0, 3 * sizeof(Command));  // Begin and two orders.
  w = Desk{}, w.clock = 9'000'000, w.log = kept;
  venue = std::make_unique<VenueNode>(1000);
  venue->start(w, kept), w.out.clear();
  for (int tries = 0; tries < 100 && !told; tries++) {
    trader.wake(c);
    talk(NodeId(18 + tries));
    if (!tries) trader.submit(c, order(1, 0, Act::Limit, 0, 1000, 7));
  }
  printf("     after 100 logins: %zu command(s) still unanswered, told=%d\n", trader.waiting(), told);
  expect(told || !trader.waiting(), "forgot: after a machine loss the trader is told or can trade, not stuck for good");
}

// Two programs use one trader number: say the old one hung and was replaced.
// Both number their next command the same. The old one takes the new one's report
// as the answer to its own, different, order.
void twins() {
  struct Trader : TraderNode {
    using TraderNode::TraderNode;
    std::vector<Report> got;
    void on_report(World&, const Report& r) override { got.push_back(r); }
  } a(1), b(1);
  Desk w, ca, cb;
  VenueNode venue(1000);
  venue.start(w, "");
  auto talk = [&] {
    for (int turns = 0; turns < 6; turns++) {
      for (auto& [to, m] : std::exchange(cb.out, {})) venue.receive(w, 17, m);
      for (auto& [to, m] : std::exchange(ca.out, {})) venue.receive(w, 16, m);
      venue.wake(w);
      for (auto& [to, m] : std::exchange(w.out, {})) {
        if (to == 16) a.receive(ca, kExchange, m);
        if (to == 17) b.receive(cb, kExchange, m);
      }
    }
  };
  a.start(ca, ""), talk();
  b.start(cb, ""), talk();
  a.submit(ca, order(1, 0, Act::Limit, 0, 500, 7));  // Buy 7 at 500.
  b.submit(cb, order(1, 0, Act::Limit, 1, 900, 3));  // Sell 3 at 900.
  talk(), talk();
  a.wake(ca), talk();
  size_t in_book = venue.book().resting();
  printf("     a waits for %zu, b for %zu. Orders in the book: %zu\n", a.waiting(), b.waiting(), in_book);
  expect(in_book == 2 || a.waiting(), "twins: a program is not told that an order was accepted which never was");
}

// One command that trades with every waiting order, against the claimed worst case.
void sweep() {
  Matcher m;
  std::vector<Event> out;
  out.reserve(4 << 20);  // Room for them all, so that no allocation is timed.
  for (u32 i = 1; i <= 1'000'000; i++) out.clear(), m.apply(order(1, i, Act::Limit, 1, 1000 + i % 1000, 1), out);
  out.clear();
  auto t = std::chrono::steady_clock::now();
  m.apply(order(2, 1, Act::Market, 0, 0, 1'000'000), out);
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
  printf("     one command made %zu events and held the exchange for %.1f ms\n", out.size(), ms);
  expect(ms < 1, "sweep: one command takes less than a millisecond");
}
}  // namespace

int main(int argc, char** argv) {
  std::string only = argc > 1 ? argv[1] : "";
  std::pair<const char*, void (*)()> cases[] = {{"half", half}, {"begin", begin}, {"forgot", forgot}, {"twins", twins}, {"sweep", sweep}};
  for (auto [name, run] : cases)
    if (only.empty() || only == name) run();
  return failed > 0;
}
