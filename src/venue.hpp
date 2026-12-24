// The exchange around the matching core, as two Nodes.
//
// VenueNode takes orders. The rule that everything else rests on: a command is
// written to the log BEFORE anyone hears of its result. So whatever happens:
//   killed before the write   the command never happened. Sending it again works.
//   killed after the write    it did happen. The restarted exchange replays the
//                             log, has the very same reports, and hands them over.
// Either way the trader finds out by logging in and sending the command again.
// It is done exactly once, because each trader's commands are numbered without
// holes and the exchange takes only the next number.
//
// RepairNode follows the same log with its own copy of the core, so it has the
// same numbered changes, and answers for missing ones. It shares nothing with
// VenueNode and cannot slow it down.
#pragma once
#include <deque>

#include "node.hpp"
#include "venue_proto.hpp"

namespace flux {
inline constexpr i64 kBeat = 10'000'000;  // A heartbeat every 10 ms shows up a lost last packet.

// The public part of what one command did, in order.
inline void add_market_data(const std::vector<Event>& events, i64 t, std::vector<Md>& out) {
  size_t before = out.size();
  for (auto& e : events) {
    if (e.what == What::LevelSet) out.push_back({MdKind::Level, e.side, 0, 0, e.price, e.qty, e.open, 0, t});
    if (e.what == What::Traded && !e.maker) out.push_back({MdKind::Trade, e.side, 0, 0, e.price, e.qty, 0, 0, t});
  }
  if (out.size() > before) out.back().last = 1;
}
template <class F>
void each_command(std::string_view stored, F&& f) {
  for (; stored.size() >= sizeof(Command); stored.remove_prefix(sizeof(Command))) {
    Command c;
    memcpy(&c, stored.data(), sizeof c);
    f(c);
  }
}

class VenueNode : public Node {
  struct Trader {
    u64 taken = 0;  // The last command id accepted.
    std::deque<Report> reports;  // Everything ever said to this trader. A deque grows without copying.
    u64 sent = 0;   // How many of those went to the current connection.
    NodeId at = 0;  // The connection that logged in last. Earlier ones are ignored.
    bool waiting = false;
  };
  Matcher book_;
  std::vector<Trader> trader_ = std::vector<Trader>(kTraders);
  std::vector<u16> waiting_;  // Traders with reports to send.
  std::vector<Event> events_;
  std::vector<Md> md_;  // Changes not sent yet.
  u64 md_first_ = 1;    // Number of the first of them.
  i64 session_ = 0, beat_ = 0;
  std::string packet_;

  void apply(const Command& c, bool live) {
    if (c.act == Act::Begin) return void(session_ = c.t);
    events_.clear();
    book_.apply(c, events_);
    trader_[c.trader].taken = c.id;
    for (auto& e : events_) {
      if (e.what == What::LevelSet) continue;
      Trader& to = trader_[e.trader];
      to.reports.push_back({to.reports.size() + 1, c.t, e.order, e.request, e.qty, e.price, e.open, e.trader, e.what, e.why, e.side, e.maker, 0, kReportMagic, 0});
      if (live) wants_reports(e.trader);
    }
    add_market_data(events_, c.t, md_);
    if (!live) md_first_ += md_.size(), md_.clear();
  }
  void wants_reports(u16 who) {
    if (trader_[who].at && !std::exchange(trader_[who].waiting, true)) waiting_.push_back(who);
  }
  void tell(World& w, NodeId to, u16 who, What what, Why why) {
    Trader& t = trader_[who];
    w.send(to, bytes(Report{0, session_, t.taken, t.reports.size(), 0, 0, 0, who, what, why, 0, 0, 0, kReportMagic, 0}));
  }

 public:
  explicit VenueNode(u32 orders = kMaxOrders) : book_(orders) {}
  void restore(const Command& c) { apply(c, false); }
  void start(World& w, std::string_view stored) override {
    each_command(stored, [&](const Command& c) { restore(c); });
    if (!session_) {
      Command c{w.now(), 0, 0, 0, 0, 0, Act::Begin, 0, kCommandMagic};
      w.append(bytes(c));
      restore(c);
    }
    w.wake_at(w.now());
  }
  void receive(World& w, NodeId from, std::string_view message) override {
    Command c;
    if (message.size() != sizeof c) return;
    memcpy(&c, message.data(), sizeof c);
    if (c.magic != kCommandMagic || c.trader == 0 || c.trader >= kTraders) return;
    Trader& t = trader_[c.trader];
    if (c.act == Act::Login) {
      // Being told of reports we never sent means our log lost its end.
      if ((c.target && c.target != u64(session_)) || c.id > t.reports.size()) return tell(w, from, c.trader, What::Refused, Why::WrongSession);
      t.at = from;
      t.sent = c.id;
      tell(w, from, c.trader, What::Welcome, Why::None);
      if (t.sent < t.reports.size()) wants_reports(c.trader);
      return w.wake_at(w.now());
    }
    if (t.at != from) return tell(w, from, c.trader, What::Refused, Why::NotLoggedIn);
    if (c.id <= t.taken) return tell(w, from, c.trader, What::Refused, Why::AlreadyDone);
    if (c.id != t.taken + 1) return tell(w, from, c.trader, What::Refused, Why::NumberGap);
    c.t = w.now();
    w.append(bytes(c));  // First the log,
    apply(c, true);      // then the book. Results leave in wake(), later still.
    w.wake_at(c.t);
  }
  // Sends whatever has built up. When busy, many commands share one packet.
  void wake(World& w) override {
    i64 now = w.now();
    for (size_t at = 0; at < md_.size(); at += kMdPerPacket) {
      u32 n = u32(std::min<size_t>(kMdPerPacket, md_.size() - at));
      write_packet(packet_, Pack::Data, session_, md_first_ + at, &md_[at], n);
      w.send(kLineA, packet_), w.send(kLineB, packet_);
    }
    md_first_ += md_.size();
    md_.clear();
    // A trader far behind gets a slice each time, so the others are not held up.
    size_t left = 0;
    for (u16 who : waiting_) {
      Trader& t = trader_[who];
      for (int n = 0; n < 256 && t.sent < t.reports.size(); n++) w.send(t.at, bytes(t.reports[t.sent++]));
      if ((t.waiting = t.sent < t.reports.size())) waiting_[left++] = who;
    }
    waiting_.resize(left);
    if (now >= beat_) {
      write_packet(packet_, Pack::Heartbeat, session_, md_first_, nullptr, 0);
      w.send(kLineA, packet_), w.send(kLineB, packet_);
      beat_ = now + kBeat;
    }
    w.wake_at(left ? now : beat_);
  }
  i64 session() const { return session_; }
  u64 changes() const { return md_first_ - 1 + md_.size(); }
  const Matcher& book() const { return book_; }
  const std::deque<Report>& reports(u16 who) const { return trader_[who].reports; }
};

class RepairNode : public Node {
  Matcher book_;
  std::vector<Event> events_;
  std::vector<Md> md_, answer_;
  std::vector<Md> kept_;  // The newest changes, each at its number modulo the size.
  u64 last_ = 0;
  i64 session_ = 0;
  std::string packet_;

 public:
  explicit RepairNode(size_t keep = 1 << 20, u32 orders = kMaxOrders) : book_(orders), kept_(std::bit_ceil(keep)) {}
  void follow(const Command& c) {
    if (c.act == Act::Begin) return void(session_ = c.t);
    events_.clear(), md_.clear();
    book_.apply(c, events_);
    add_market_data(events_, c.t, md_);
    for (auto& m : md_) kept_[++last_ & (kept_.size() - 1)] = m;
  }
  u64 changes() const { return last_; }
  void start(World&, std::string_view stored) override {
    each_command(stored, [&](const Command& c) { follow(c); });
  }
  void receive(World& w, NodeId from, std::string_view message) override {
    Packet ask;
    std::string_view body;
    if (!read_packet(message, ask, body) || !session_) return;
    bool forgotten = ask.first == 0 || ask.first + kept_.size() <= last_;
    if (ask.kind == Pack::AskSnapshot || ask.session != session_ || forgotten) {
      answer_.clear();
      book_.each_level([&](u8 side, u32 price, u64 qty, u32 orders) { answer_.push_back({MdKind::Level, side, 0, 0, price, qty, orders, 0, 0}); });
      write_packet(packet_, Pack::Snapshot, session_, last_, answer_.data(), u32(answer_.size()));
      return w.send(from, packet_);
    }
    if (ask.kind != Pack::AskRange || ask.first > last_) return;  // Not here yet. It will ask again.
    u32 n = u32(std::min<u64>(std::min(ask.count, kMaxAsk), last_ - ask.first + 1));
    answer_.clear();
    for (u32 i = 0; i < n; i++) answer_.push_back(kept_[(ask.first + i) & (kept_.size() - 1)]);
    write_packet(packet_, Pack::Data, session_, ask.first, answer_.data(), n);
    w.send(from, packet_);
  }
  void wake(World&) override {}
};
}  // namespace flux
