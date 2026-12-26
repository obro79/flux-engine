// Plays a tape into the exchange: the rules. player.cpp gives them sockets, a
// clock and notes, and the simulator gives them a pretend world.
//
// The plan. When everybody is logged in and the orders that wait at the start are
// answered, one moment is fixed for the first timed line. From it follows when every
// other line is due, and nothing moves that again. If the exchange stands still, the
// lines that come due meanwhile go out the moment it is back, and their delay counts
// from when they were DUE. Otherwise the player would wait politely for a dead exchange, and the
// worst moments would be missing from the measurement. ("Coordinated omission".)
//
// One connection for all traders. The trades depend on the order of the lines, also
// between traders, so it must be the tape's order. One connection keeps it, as long
// as nothing breaks. This is what happens after a break:
//   1. a new connection, and every trader logs in on it
//   2. each welcome says how many commands of that trader the exchange has
//   3. only when ALL are in: every line it does not have, in the TAPE's order
// Why that is enough. What the exchange took from one connection is a beginning of
// what was sent on it, never something with a hole. So what it lacks is the end,
// and the end is sent again in order. For this the exchange has to keep its part:
// once it has refused, dropped or replaced one connection, it takes nothing more
// from it (venue.hpp, leave()).
//
// Many connections. Each trader belongs to one of them. Then nobody fixes the order
// between two traders, just as at a real exchange, and the trades may differ from run
// to run. What still holds: each trader's commands are in the tape's order, each once,
// and no order is put before one that was answered before it was sent.
//
// The exchange may be two machines. Whoever is silent, hangs up or refuses is left, and
// the other one is tried.
//
// The player itself does not survive being killed. Its notes do.
#pragma once
#include <climits>
#include <span>
#include <vector>

#include "../node.hpp"
#include "../venue_proto.hpp"
#include "tape.hpp"

namespace flux::day {
// Commands have a stock on one branch and not yet on another. This fits both.
template <class C>
concept NamesStock = requires(C c) { c.stock; };
template <class C>
void put_stock(C& c, u16 stock) {
  if constexpr (NamesStock<C>) c.stock = stock;
}

class Player : public Node {
 public:
  struct Config {
    u64 speed = 1000;    // In thousandths of the tape's own. 0: everything is due at the start.
    u32 ways = 1;        // Connections.
    u32 machines = 1;    // 1 or 2.
    u64 most = 1 << 16;  // Lines on their way for each connection. More would only pile up in our own memory.
    i64 quiet = 50'000'000;    // Silence after which a machine that owes us something is left.
    i64 idle = 1'000'000'000;  // Silence after which one that owes nothing is asked if it is there.
    i64 retry = 5'000'000;     // Not more often than this do we knock.
    i64 pause = 100'000'000;   // Before the start, when everything is ready for it.
  };

  Player(const TapeHead& head, std::span<const TapeLine> lines, Config config) : head_(head), lines_(lines), config_(config), number_(lines.size()), trader_(kTraders), ways_(config.ways) {
    if (!config.ways || !config.machines || config.machines > kMachines || !config.most) throw std::invalid_argument("a player needs a connection, one or two machines and room for one line");
    if (lines.empty() || lines.size() != head.lines || head.standing > head.lines || lines.size() > UINT32_MAX) throw std::invalid_argument("the tape has a wrong number of lines");
    for (size_t i = 0; i < lines.size(); i++) {
      const TapeLine& l = lines[i];
      const bool timed = i >= head.standing;
      auto wrong = [&](const char* what) { throw std::invalid_argument("line " + std::to_string(i + 1) + " of the tape " + what); };
      if (!l.trader || l.trader >= kTraders) wrong("has a trader that can not be");
      if (l.act > u8(Act::Replace)) wrong("is not an order");
      if (!NamesStock<Command> && l.stock != 1) wrong("is for a second stock, and this exchange has only one");
      if (l.price >= kPrices) wrong("has a price higher than this exchange can hold");  // It would refuse the order, and then nothing trades as on the tape.
      if (l.target > i || (l.target && lines[l.target - 1].trader != l.trader)) wrong("means an order that is not the trader's own, or comes later");
      if (timed && (l.due < head.first || l.due > head.last || (i > head.standing && l.due < lines[i - 1].due))) wrong("is out of time");
      Trader& t = trader_[l.trader];
      if (t.lines.empty()) t.way = l.trader % config.ways, ways_[t.way].traders.push_back(l.trader);
      t.lines.push_back(u32(i));
      number_[i] = u32(t.lines.size());
      ways_[t.way].lines.push_back(u32(i));
    }
    std::erase_if(ways_, [](auto& w) { return w.lines.empty(); });
    for (u32 k = 0; k < ways_.size(); k++)
      for (u16 who : ways_[k].traders) trader_[who].way = k;
  }

  bool finished() const { return over_ == ways_.size(); }  // Everything is answered, and every report is here.
  size_t ways() const { return ways_.size(); }
  i64 began_at() const { return start_; }  // When the first timed line is due, or 0 if that is not known yet.
  i64 program() const { return program_; }
  // When a line is due. Lines are counted from 0 here. A standing order is due at once.
  i64 due(size_t line) const { return line < head_.standing ? 0 : start_ + (config_.speed ? (lines_[line].due - head_.first) * 1000 / i64(config_.speed) : 0); }
  u32 line_of(u16 trader, u64 id) const { return trader_[trader].lines[id - 1]; }
  Command command(size_t line) const {
    const TapeLine& l = lines_[line];
    Command c{};
    c.id = number_[line], c.target = l.target ? number_[l.target - 1] : 0, c.program = program_;
    c.price = l.price, c.qty = l.qty, c.trader = l.trader, c.act = Act(l.act), c.side = l.side, c.magic = kCommandMagic;
    put_stock(c, l.stock);
    return c;
  }
  u64 answered() const { return answered_; }
  bool owed() const {  // Somebody has yet to answer us.
    for (auto& way : ways_)
      if (!way.over && (!way.up || way.waiting)) return true;
    return false;
  }
  u64 opened() const { return opened_; }  // Connections.
  u64 again() const { return again_; }    // Lines sent once more.

  // Every connection has a number of its own, and is used under no other. The first
  // message to a new number opens it, and ends the one that this way had before.
  u32 way_of(NodeId connection) const { return (connection - kFirst) / kMachines % u32(ways_.size()); }
  static u32 machine_of(NodeId connection) { return (connection - kFirst) % kMachines; }
  // The connection broke, or could not be made. Sends nothing, as receive().
  void broken(World& w, NodeId connection) {
    Way& way = ways_[way_of(connection)];
    if (connection == way.at) leave(w, way);
    w.wake_at(alarm(w.now()));
  }

  void start(World& w, std::string_view) override {
    program_ = w.now();
    for (auto& way : ways_) open(w, way);
    w.wake_at(alarm(w.now()));
  }
  void wake(World& w) override {
    for (auto& way : ways_) {
      if (way.over) continue;
      const i64 now = w.now();
      while (way.ready < way.lines.size() && now >= not_before(way.lines[way.ready])) way.ready++;
      if (way.at && now - way.heard >= patience(way)) {
        if (owes(way)) leave(w, way);
        else ask(w, way);
      }
      if (!way.at && now >= way.open_at) open(w, way);
      if (way.at && way.up) play(w, way);
      // What is due and can not go because of the exchange was not late through us. Anything
      // else that is left here is: we send only so much at a time.
      if (!way.up || way.waiting >= config_.most)
        for (; way.noted < way.ready; way.noted++) on_ready(w, way.lines[way.noted]);
    }
    w.wake_at(alarm(w.now()));
  }
  // Never sends anything, so whoever calls it may be in the middle of reading a connection.
  void receive(World& w, NodeId from, std::string_view message) override {
    Report r;
    if (from < kFirst || message.size() != sizeof r) return;
    memcpy(&r, message.data(), sizeof r);
    Way& way = ways_[way_of(from)];
    if (from != way.at || r.magic != kReportMagic || r.trader >= kTraders || trader_[r.trader].lines.empty()) return;
    way.heard = w.now(), way.asked = false;
    Trader& t = trader_[r.trader];
    if (r.what == What::Refused) refused(w, way, r);
    else if (r.session < newest_ && r.what == What::Welcome) leave(w, way);  // It led once, and does not know that another one does.
    else if (r.what == What::Welcome) welcomed(way, t, r);
    else told(w, way, t, r);
    if (!start_ && answered_ == head_.standing) begin(w);
    if (way.up && last_round_) close(way);
    if (answered_ == lines_.size() && !last_round_) {
      // Whose order was hit by somebody else's may have a report that we did not get, and
      // nobody would miss it. So everyone logs in once more, and hears how many there are.
      last_round_ = true;
      for (auto& each : ways_) each.at = 0, each.up = false, each.open_at = 0;
    }
    w.wake_at(alarm(w.now()));
  }

 protected:
  // A line is due, and we have come to it. It is sent now, or it waits for the exchange.
  virtual void on_ready(World&, size_t /*line*/) {}
  // Just before a line is sent for the first time.
  virtual void on_first_send(World&, size_t /*line*/) {}
  // Every report as it comes, also one that we have already. `fresh` if we have not.
  virtual void on_report(World&, const Report&, bool /*fresh*/) {}
  virtual void on_begin(World&, i64 /*start*/) {}

 private:
  static constexpr NodeId kFirst = 16;
  static constexpr u32 kMachines = 2;
  static constexpr int kAtOnce = 256;  // Lines sent before looking at the answers again.
  struct Trader {
    std::vector<u32> lines;  // Command n is on line lines[n - 1].
    u32 way = 0;
    u64 sent = 0, done = 0;  // Commands sent at least once, and answered.
    u64 taken = 0;           // How many the exchange had when it welcomed us last.
    u64 seen = 0;            // The last report, and its session.
    i64 session = 0;
    u64 history = 0;  // How many reports there were at the last welcome.
    bool in = false;  // Welcomed on this connection.
  };
  // One connection after another, for the same traders. Its lines are in the tape's order:
  //
  //   0 ...... first ...... cursor ...... fresh ...... ready ...... lines.size()
  //     answered     on their way    to be sent again    due      not due yet
  //
  struct Way {
    std::vector<u16> traders;
    std::vector<u32> lines;
    size_t first = 0, cursor = 0, fresh = 0, ready = 0;
    size_t noted = 0;  // on_ready() was called for these. From fresh to ready.
    u64 waiting = 0;  // Sent and not answered.
    NodeId at = 0;    // The connection, or 0.
    u32 machine = 0;
    size_t in = 0;    // How many of the traders are welcomed.
    bool up = false;  // All of them. Nothing is sent before.
    bool asked = false;
    bool over = false;
    i64 opened = 0, open_at = 0;
    i64 heard = 0;  // The last sign of life, or since when we wait for one.
  };

  bool owes(const Way& way) const { return !way.up || way.waiting || way.asked || last_round_; }
  i64 patience(const Way& way) const { return owes(way) ? config_.quiet : config_.idle; }
  // Once everybody is in and the standing orders are answered. Before that, an exchange that
  // is only just starting would make the day begin late.
  void begin(World& w) {
    for (auto& way : ways_)
      if (!way.up) return;
    start_ = w.now() + config_.pause;
    on_begin(w, start_);
  }
  void open(World& w, Way& way) {
    way.at = NodeId(kFirst + (opened_++ * ways_.size() + size_t(&way - ways_.data())) * kMachines + way.machine);
    way.opened = way.heard = w.now();
    way.up = way.asked = false, way.in = 0;
    for (u16 who : way.traders) trader_[who].in = false;
    for (u16 who : way.traders) login(w, way, who);
  }
  void login(World& w, const Way& way, u16 who) {
    Command c{};
    c.id = trader_[who].seen, c.target = u64(trader_[who].session), c.program = program_, c.trader = who, c.act = Act::Login, c.magic = kCommandMagic;
    w.send(way.at, bytes(c));
  }
  void ask(World& w, Way& way) {
    way.asked = true, way.heard = w.now();
    login(w, way, way.traders.front());
  }
  void leave(World& w, Way& way) {
    way.at = 0, way.up = way.asked = false;
    way.machine = (way.machine + 1) % config_.machines;
    way.open_at = std::max(w.now(), way.opened + config_.retry);
  }
  void welcomed(Way& way, Trader& t, const Report& r) {
    newest_ = r.session;
    t.history = r.request;
    if (t.in) return;  // We asked whether it is there.
    if (r.order > t.sent) throw std::runtime_error("the exchange already has orders of trader " + std::to_string(r.trader) + " that are not ours. A tape needs an exchange that begins empty");
    if (r.order < t.done) throw std::runtime_error("the exchange has lost orders of trader " + std::to_string(r.trader) + " that it had answered");
    t.in = true, t.taken = r.order;
    if (++way.in < way.traders.size()) return;
    way.up = true, way.cursor = way.first;
  }
  void refused(World& w, Way& way, const Report& r) {
    if (r.why == Why::AlreadyDone) return;  // Its report is on the way or already here.
    if (r.why == Why::TakenOver) throw std::runtime_error("another program is using trader " + std::to_string(r.trader));
    if (r.why == Why::UnknownReport) throw std::runtime_error("the exchange can not go on from report " + std::to_string(trader_[r.trader].seen) + " of trader " + std::to_string(r.trader) + ". Its log has lost its end, or it keeps too few reports");
    leave(w, way);  // It does not lead, or this connection is no longer good.
  }
  void told(World& w, Way& way, Trader& t, const Report& r) {
    const bool fresh = r.number > t.seen;
    on_report(w, r, fresh);
    if (!fresh) return;
    if (r.number != t.seen + 1 || r.previous != t.session) return leave(w, way);  // One is missing. After a login it comes again.
    t.seen++, t.session = r.session;
    newest_ = std::max(newest_, r.session);
    if (!r.request) return;
    if (r.request != t.done + 1 || r.request > t.sent || r.program != program_) throw std::runtime_error("trader " + std::to_string(r.trader) + " got an answer to something else than its oldest order");
    t.done++, way.waiting--, answered_++;
    while (way.first < way.fresh && answered(way.lines[way.first])) way.first++;
  }
  void close(Way& way) {
    if (way.over) return;
    for (u16 who : way.traders)
      if (trader_[who].seen < trader_[who].history) return;
    way.over = true, over_++;
  }

  bool answered(u32 line) const { return number_[line] <= trader_[lines_[line].trader].done; }
  // When a line that was never sent may go. A day begins after the orders that wait at its start.
  i64 not_before(u32 line) const { return line < head_.standing || start_ ? due(line) : INT64_MAX; }
  void play(World& w, Way& way) {
    for (int n = 0; n < kAtOnce && way.cursor < way.lines.size(); way.cursor++) {
      const u32 line = way.lines[way.cursor];
      Trader& t = trader_[lines_[line].trader];
      if (way.cursor < way.fresh) {
        if (number_[line] <= std::max(t.taken, t.done)) continue;  // It has this one.
        again_++;
      } else {
        if (way.waiting >= config_.most || way.cursor == way.ready) return;
        if (way.noted == way.cursor) way.noted++, on_ready(w, line);
        on_first_send(w, line);
        if (!way.waiting++) way.heard = w.now();
        way.fresh++, t.sent++;
      }
      w.send(way.at, bytes(command(line)));
      n++;
    }
  }
  // When there is something to do next.
  i64 alarm(i64 now) const {
    i64 first = INT64_MAX;
    for (auto& way : ways_) {
      if (way.over) continue;
      if (way.ready < way.lines.size()) first = std::min(first, not_before(way.lines[way.ready]));
      first = std::min(first, way.at ? way.heard + patience(way) : way.open_at);
      if (way.up && (way.cursor < way.fresh || (way.cursor < way.ready && way.waiting < config_.most))) first = std::min(first, now);
    }
    return first;
  }

  const TapeHead head_;
  const std::span<const TapeLine> lines_;
  const Config config_;
  std::vector<u32> number_;  // The command number of each line.
  std::vector<Trader> trader_;
  std::vector<Way> ways_;
  i64 program_ = 0;
  i64 start_ = 0;
  i64 newest_ = 0;  // The newest session anybody told us of.
  u64 answered_ = 0, opened_ = 0, again_ = 0;
  size_t over_ = 0;
  bool last_round_ = false;
};
}  // namespace flux::day
