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
// A trader's program can hang, be replaced by a new one, and wake up again. The
// two must never trade in turns, each on what it believes the orders to be. So
// the first login of every program is written to the log too, and a program that
// was replaced is refused for good, whatever connection it comes on and however
// often the exchange restarts. The rule knows only programs that logged in once.
// One that hung before its first login looks new when it wakes up, and wins.
//
// That covers the death of the program. If the whole machine dies, the last
// moments of the log may go with it (safe.hpp runs it on two machines). Then the
// exchange can not know what it lost, but it never hides it: every start is
// written down as a new session, so a trader or follower who knows more than the
// log does is told so.
//
// RepairNode follows the same log with its own copy of the core, so it has the
// same numbered changes, and answers for missing ones. It shares nothing with
// VenueNode and cannot slow it down.
#pragma once
#include <deque>
#include <set>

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
// The log holds three kinds of record. Orders, which are for the book. The first
// login of each program, which only says who may trade. And a mark that the
// exchange writes each time it starts. That is the only one from trader 0, and
// nobody else can send one: receive() lets no message from trader 0 in, whatever
// it says. A login changes no prices, so RepairNode need not tell it from an order.
inline Command session_mark(i64 now) { return {now, 0, 0, 0, 0, 0, 0, Act::Begin, 0, kCommandMagic}; }
inline bool is_session_mark(const Command& c) { return c.trader == 0; }
inline bool is_order(const Command& c) { return c.trader != 0 && c.act != Act::Login; }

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
    i64 program = 0;  // The newest program. Only it may trade.
    std::set<i64> replaced;  // All the ones before it. Kept for ever: nobody can tell when the last of them will wake up.
    NodeId at = 0;  // The connection on which it logged in last, or 0. Its reports go there.
    NodeId asks = 0;  // The connection of a new program, while its login is on its way into the log,
    i64 login = 0;    // and the time that login was stamped with, which no other record has.
    bool waiting = false;
  };
  Matcher book_;
  std::vector<Trader> trader_ = std::vector<Trader>(kTraders);
  std::vector<u16> waiting_;  // Traders with reports to send.
  std::vector<Event> events_;
  std::vector<Md> md_;  // Changes not sent yet.
  u64 md_first_ = 1;    // Number of the first of them.
  Session session_;
  i64 beat_ = 0;
  i64 newest_t_ = 0;  // The highest time on any command.
  std::string packet_;

  // Does our log hold the last report this trader has? If report 58 from session
  // S is there, so is everything before it. Raft compares logs the same way.
  bool agrees(const Command& login) const {
    auto& all = trader_[login.trader].reports;
    return login.id == 0 || (login.id <= all.size() && all[login.id - 1].session == i64(login.target));
  }
  void apply(const Command& c, bool live) {
    newest_t_ = std::max(newest_t_, c.t);
    if (is_session_mark(c)) return new_session(c);
    if (!is_order(c)) return new_program(c);
    events_.clear();
    book_.apply(c, events_);
    trader_[c.trader].taken = c.id;
    for (auto& e : events_) {
      if (e.what == What::LevelSet) continue;
      Trader& to = trader_[e.trader];
      i64 before = to.reports.empty() ? 0 : to.reports.back().session;
      to.reports.push_back({to.reports.size() + 1, c.t, e.order, e.request, e.request ? c.program : 0, e.qty, session_.name, before, e.price, e.open, e.trader,
                            e.what, e.why, e.side, e.maker, kReportMagic});
      if (live) wants_reports(e.trader);
    }
    add_market_data(events_, c.t, md_);
    if (!live) md_first_ += md_.size(), md_.clear();
  }
  void new_session(const Command& mark) {
    // Only with a pair can a login be left over here: it was dropped with the lead.
    for (auto& t : trader_) t.asks = 0;
    session_.begin(mark.t, changes() + 1);
  }
  void new_program(const Command& login) {
    Trader& t = trader_[login.trader];
    // The same login can be in the log twice, when the first was slow to get there.
    if (login.program == t.program || t.replaced.contains(login.program)) return;
    t.replaced.insert(t.program);
    t.program = login.program;
  }
  void wants_reports(u16 who) {
    Trader& t = trader_[who];
    if (!t.at || t.waiting) return;
    t.waiting = true;
    waiting_.push_back(who);
  }

 protected:
  // The four things that differ when the log is a pair of machines (safe.hpp).
  // Puts a command at the end of the log. It has not happened before happened()
  // is called. Our own log has it at once.
  virtual void put_forward(World& w, const Command& c) {
    w.append(bytes(c));
    happened(w, c);
  }
  // The last command of this trader that was put forward.
  virtual u64 newest(u16 trader) const { return trader_[trader].taken; }
  // When this surely was the only exchange, and knew all that was ever published.
  virtual i64 sure_at(World& w) { return w.now(); }

  // A command is in the log for good, so now it happens. Results leave in wake().
  void happened(World& w, const Command& c) {
    apply(c, true);
    Trader& t = trader_[c.trader];
    if (t.asks && c.t == t.login) VenueNode::receive(w, std::exchange(t.asks, 0), bytes(c));  // Its login can be answered now.
    w.wake_at(w.now());
  }
  // No two commands have the same time, and a later one always has a higher time,
  // also when a machine with a slower clock takes over. Sessions rely on that:
  // they are named by it.
  i64 next_time(World& w, i64 after = 0) { return newest_t_ = std::max({w.now(), newest_t_ + 1, after + 1}); }
  void tell(World& w, NodeId to, u16 who, What what, Why why) {
    Trader& t = trader_[who];
    w.send(to, bytes(Report{0, w.now(), t.taken, t.reports.size(), 0, 0, session_.name, 0, 0, 0, who, what, why, 0, 0, kReportMagic}));
  }

 public:
  explicit VenueNode(u32 orders = kMaxOrders) : book_(orders) {}
  void restore(const Command& c) { apply(c, false); }
  // May the sender of this message trade?
  bool logged_in(NodeId from, const Command& c) const {
    return c.trader < kTraders && trader_[c.trader].at == from && trader_[c.trader].program == c.program;
  }
  // Whether to keep a connection: its trader is in, or the login is on its way into the log.
  bool keeps(NodeId from, const Command& c) const { return logged_in(from, c) || (c.trader < kTraders && trader_[c.trader].asks == from); }
  void start(World& w, std::string_view stored) override {
    each_command(stored, [&](const Command& c) { restore(c); });
    put_forward(w, session_mark(next_time(w)));
    w.flush();  // So the next start knows this name and takes a higher one, whatever its clock says.
  }
  void receive(World& w, NodeId from, std::string_view message) override {
    Command c;
    if (message.size() != sizeof c) return;
    memcpy(&c, message.data(), sizeof c);
    if (c.magic != kCommandMagic || c.trader == 0 || c.trader >= kTraders) return;
    Trader& t = trader_[c.trader];
    if (t.replaced.contains(c.program)) return tell(w, from, c.trader, What::Refused, Why::TakenOver);
    if (c.act == Act::Login) {
      if (!agrees(c)) return tell(w, from, c.trader, What::Refused, Why::UnknownReport);
      if (c.program != t.program) {  // First the log, then the welcome. Or a restart could forget who was replaced.
        t.asks = from, t.login = c.t = next_time(w);
        return put_forward(w, c);
      }
      t.at = from;
      t.sent = c.id;
      tell(w, from, c.trader, What::Welcome, Why::None);
      if (t.sent < t.reports.size()) wants_reports(c.trader);
      return w.wake_at(w.now());
    }
    if (!logged_in(from, c)) return tell(w, from, c.trader, What::Refused, Why::NotLoggedIn);
    if (c.id <= t.taken) return tell(w, from, c.trader, What::Refused, Why::AlreadyDone);
    if (t.asks || c.id <= newest(c.trader)) return;  // A new program is coming in, or this one is on its way. Its report will tell.
    if (c.id != newest(c.trader) + 1) return tell(w, from, c.trader, What::Refused, Why::NumberGap);
    c.t = next_time(w);
    put_forward(w, c);
  }
  // Sends whatever has built up. When busy, many commands share one packet.
  void wake(World& w) override {
    const i64 now = w.now(), sure = sure_at(w);
    // The traders involved first: an answer is one send, and behind the public
    // lines it would wait for two. A trader far behind gets a slice each time, so
    // the others are not held up.
    size_t left = 0;
    for (u16 who : waiting_) {
      Trader& t = trader_[who];
      for (int n = 0; n < 256 && t.sent < t.reports.size(); n++) w.send(t.at, bytes(t.reports[t.sent++]));
      t.waiting = t.sent < t.reports.size();
      if (t.waiting) waiting_[left++] = who;
    }
    waiting_.resize(left);
    for (size_t at = 0; at < md_.size(); at += kMdPerPacket) {
      u32 n = u32(std::min<size_t>(kMdPerPacket, md_.size() - at));
      write_packet(packet_, Pack::Data, session_, sure, md_first_ + at, &md_[at], n);
      w.send(kLineA, packet_), w.send(kLineB, packet_);
    }
    md_first_ += md_.size();
    md_.clear();
    if (now >= beat_) {
      write_packet(packet_, Pack::Heartbeat, session_, sure, md_first_, nullptr, 0);
      w.send(kLineA, packet_), w.send(kLineB, packet_);
      beat_ = now + kBeat;
    }
    w.wake_at(left ? now : beat_);
  }
  i64 session() const { return session_.name; }
  u64 changes() const { return md_first_ - 1 + md_.size(); }
  const Matcher& book() const { return book_; }
  const std::deque<Report>& reports(u16 who) const { return trader_[who].reports; }
};

class RepairNode : public Node {
  Matcher book_;
  std::vector<Event> events_;
  std::vector<Md> md_, answer_, snapshot_;
  u64 snapshot_at_ = ~u64(0);  // What snapshot_ includes. Good for every question until the next change.
  std::vector<Md> kept_;  // The newest changes, each at its number modulo the size.
  u64 last_ = 0;
  Session session_;
  bool live_ = false;
  std::string packet_;

 public:
  explicit RepairNode(size_t keep = 1 << 20, u32 orders = kMaxOrders) : book_(orders), kept_(std::bit_ceil(keep)) {}
  // The next command in the log. `old` if it was there before this start: until
  // the exchange has begun its new session, there is no true name to answer under.
  void follow(const Command& c, bool old = false) {
    if (is_session_mark(c)) {
      live_ = !old;  // Not under a name that another machine gave out, either: its clock is another one.
      return session_.begin(c.t, last_ + 1);
    }
    events_.clear(), md_.clear();
    book_.apply(c, events_);
    add_market_data(events_, c.t, md_);
    for (auto& m : md_) kept_[++last_ & (kept_.size() - 1)] = m;
  }
  u64 changes() const { return last_; }
  void start(World&, std::string_view stored) override {
    each_command(stored, [&](const Command& c) { follow(c, true); });
  }
  void receive(World& w, NodeId from, std::string_view message) override {
    Packet ask;
    std::string_view body;
    if (!read_packet(message, ask, body) || !live_) return;
    bool forgotten = ask.first == 0 || ask.first + kept_.size() <= last_;
    if (ask.kind == Pack::AskSnapshot || ask.session != session_.name || forgotten) {
      if (snapshot_at_ != last_) {
        snapshot_at_ = last_;
        snapshot_.clear();
        book_.each_level([&](u8 side, u32 price, u64 qty, u32 orders) { snapshot_.push_back({MdKind::Level, side, 0, 0, price, qty, orders, 0, 0}); });
      }
      write_packet(packet_, Pack::Snapshot, session_, w.now(), last_, snapshot_.data(), u32(snapshot_.size()), ask.sent);
      return w.send(from, packet_);
    }
    if (ask.kind != Pack::AskRange) return;
    if (ask.first > last_ || !ask.count) {
      write_packet(packet_, Pack::Heartbeat, session_, w.now(), last_ + 1, nullptr, 0, ask.sent);
      return w.send(from, packet_);
    }
    u32 n = u32(std::min<u64>(std::min(ask.count, kMaxAsk), last_ - ask.first + 1));
    answer_.clear();
    for (u32 i = 0; i < n; i++) answer_.push_back(kept_[(ask.first + i) & (kept_.size() - 1)]);
    write_packet(packet_, Pack::Data, session_, w.now(), ask.first, answer_.data(), n, ask.sent);
    w.send(from, packet_);
  }
  void wake(World&) override {}
};
}  // namespace flux
