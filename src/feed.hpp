// The two client halves, as Nodes. FeedNode follows prices. TraderNode sends
// orders and learns what became of every one of them.
#pragma once
#include <deque>

#include "node.hpp"
#include "venue_proto.hpp"

namespace flux {
// Merges lines A and B into one unbroken run of changes. The first copy of each
// change to arrive is used and the second is dropped. If a number is missing and
// the other line does not bring it soon, it is asked for by name.
//
// A late joiner starts holding on to live changes, asks for a snapshot, and goes
// on from the number after it. Nothing is skipped and nothing is used twice.
class FeedNode : public Node {
 public:
  struct Counts {
    u64 used, repeated, damaged, asked, jumps;  // A jump: too far behind, so a snapshot replaced some changes.
    u64 won[2];                                 // Which line brought each change first.
  } counts{};

  // True when the book holds every change known to exist and the exchange has
  // been heard from lately. Otherwise the prices must not be used.
  bool good() const { return joined_ && newest_ < next_ && !silent_; }
  u32 best(u8 side) const { return side ? prices_[1].lowest() : prices_[0].highest(); }
  u64 qty(u8 side, u32 price) const { return qty_[side][price]; }
  u64 next() const { return next_; }

  void start(World& w, std::string_view) override { check(w); }
  void wake(World& w) override { check(w); }
  void receive(World& w, NodeId from, std::string_view message) override {
    Packet h;
    std::string_view body;
    if (!read_packet(message, h, body)) return void(counts.damaged++);
    if (h.session < session_) return;
    if (h.session > session_) forget(h.session);  // The exchange began a new log. Every number starts again.
    heard_ = w.now();
    silent_ = false;
    u64 before = next_;
    if (h.kind == Pack::Data) {
      for (u32 i = 0; i < h.count; i++) hold(h.first + i, md_at(body, i), from);
      if (h.count) newest_ = std::max(newest_, h.first + h.count - 1);
    } else if (h.kind == Pack::Heartbeat) {
      newest_ = std::max(newest_, h.first - 1);
    } else if (h.kind == Pack::Snapshot && (!joined_ || h.first >= next_)) {
      load(w, h, body);  // Never one that is behind us. That would undo changes.
    }
    if (joined_)
      for (; number_[next_ % kWindow] == next_; next_++) use(w, held_[next_ % kWindow]);
    if (next_ != before && good()) on_book(w);
    check(w);
  }

 protected:
  virtual void on_change(World&, u64 /*number*/, const Md&) {}  // Every change, once, in order.
  virtual void on_snapshot(World&, u64 /*includes*/) {}
  virtual void on_book(World&) {}  // The book moved and is good.

 private:
  static constexpr u64 kWindow = 1 << 16;          // Changes held while waiting for an earlier one.
  static constexpr i64 kPatience = 200'000;        // The other line gets this long before we ask.
  static constexpr i64 kAgain = 5'000'000;         // Then we ask again.
  static constexpr i64 kSilence = 100'000'000;     // Ten missed heartbeats.

  void forget(i64 session) {
    session_ = session;
    joined_ = false;
    next_ = newest_ = asked_at_ = 0;
    std::fill(number_.begin(), number_.end(), 0);
  }
  void hold(u64 n, const Md& m, NodeId from) {
    u64& there = number_[n % kWindow];
    // While joining we do not know what we need, so the newest wins its place.
    if (joined_ ? n < next_ || n >= next_ + kWindow || there == n : n <= there) return void(counts.repeated++);
    there = n;
    held_[n % kWindow] = m;
    if (from == kLineA || from == kLineB) counts.won[from - kLineA]++;
  }
  void set(const Md& m) {
    if (m.kind != MdKind::Level || m.side > 1 || m.price == 0 || m.price >= kPrices) return;
    qty_[m.side][m.price] = m.qty;
    m.qty ? prices_[m.side].insert(m.price) : prices_[m.side].erase(m.price);
  }
  void use(World& w, const Md& m) {
    set(m);
    counts.used++;
    on_change(w, next_, m);
  }
  void load(World& w, const Packet& h, std::string_view body) {
    if (joined_) counts.jumps++;
    joined_ = true;
    for (u8 s = 0; s < 2; s++)
      while (u32 p = best(s)) qty_[s][p] = 0, prices_[s].erase(p);
    for (u32 i = 0; i < h.count; i++) set(md_at(body, i));
    next_ = h.first + 1;
    newest_ = std::max(newest_, h.first);
    on_snapshot(w, h.first);
  }
  // Decides whether to ask for something, and when to look again.
  void check(World& w) {
    i64 now = w.now();
    if (joined_ && newest_ < next_) {
      asked_at_ = 0;
      silent_ = now - heard_ >= kSilence;
      return w.wake_at(silent_ ? now + kSilence : heard_ + kSilence);
    }
    if (!asked_at_ || missing_ != next_) missing_ = next_, asked_at_ = joined_ ? now + kPatience : now;
    if (now >= asked_at_) {
      u64 n = next_;
      while (n <= newest_ && n < next_ + kMaxAsk && number_[n % kWindow] != n) n++;
      bool far = !joined_ || newest_ - next_ >= kWindow;
      write_packet(ask_, far ? Pack::AskSnapshot : Pack::AskRange, session_, next_, nullptr, u32(n - next_));
      w.send(kRepair, ask_);
      counts.asked++;
      asked_at_ = now + (far ? 10 * kAgain : kAgain);  // A snapshot is large. Asking twice gets two.
    }
    w.wake_at(asked_at_);
  }

  std::array<PriceSet, 2> prices_;
  std::array<std::vector<u64>, 2> qty_{std::vector<u64>(kPrices), std::vector<u64>(kPrices)};
  std::vector<Md> held_ = std::vector<Md>(kWindow);
  std::vector<u64> number_ = std::vector<u64>(kWindow);
  bool joined_ = false, silent_ = true;
  i64 session_ = 0, heard_ = 0, asked_at_ = 0;
  u64 next_ = 0, newest_ = 0, missing_ = 0;
  std::string ask_;
};

// Sends commands and keeps each one until its answer comes. After any silence or
// break it logs in again, saying which report it has last. The exchange fills in
// the missing reports, and any command the exchange never took is sent again
// under its old number.
class TraderNode : public Node {
 public:
  explicit TraderNode(u16 trader) : who_(trader) {}
  bool ready() const { return welcome_; }  // Not before the exchange has said which numbers are used up.
  size_t waiting() const { return pending_.size(); }
  u64 seen() const { return seen_; }

  u64 submit(World& w, Command c) {
    c.trader = who_, c.id = ++last_, c.magic = kCommandMagic;
    pending_.push_back(c);
    if (!lost_) w.send(kExchange, bytes(c));
    if (pending_.size() == 1) quiet_until(w);
    return c.id;
  }
  void login(World& w, bool lost = true) {
    lost_ = lost;
    Command c{0, seen_, u64(session_), 0, 0, who_, Act::Login, 0, kCommandMagic};
    w.send(kExchange, bytes(c));
    quiet_until(w);
  }
  void start(World& w, std::string_view) override { login(w); }
  void wake(World& w) override {
    // With nothing outstanding, still look in now and then: a fill whose report
    // was lost would otherwise stay unknown until the next one.
    login(w, lost_ || !pending_.empty());
  }
  void receive(World& w, NodeId, std::string_view message) override {
    Report r;
    if (message.size() != sizeof r) return;
    memcpy(&r, message.data(), sizeof r);
    if (r.magic != kReportMagic || r.trader != who_) return;
    if (r.what == What::Welcome) {
      session_ = r.t;
      welcome_ = true, lost_ = false;
      last_ = std::max(last_, r.order);
      resent_ = r.order;
      return resend(w, r.order);
    }
    if (r.what == What::Refused) {
      if (r.why == Why::WrongSession) throw std::runtime_error("the exchange has a different log from the one this trader knows");
      if (r.why == Why::NotLoggedIn && !lost_) login(w);
      // One lost command makes every later one refused. Answer only the first.
      if (r.why == Why::NumberGap && std::exchange(resent_, r.order) != r.order) resend(w, r.order);
      return;  // AlreadyDone: its report is on the way or already here.
    }
    if (r.number > seen_ + 1 && !lost_) return login(w);  // One went missing. Have them all sent again from there.
    if (r.number != seen_ + 1) return;                    // Seen before.
    seen_++;
    while (r.request && !pending_.empty() && pending_.front().id <= r.request) pending_.pop_front();
    quiet_until(w);
    on_report(w, r);
  }

 protected:
  virtual void on_report(World&, const Report&) {}  // Every report, once, in order.

 private:
  static constexpr i64 kQuiet = 50'000'000, kIdle = 1'000'000'000;
  void quiet_until(World& w) { w.wake_at(w.now() + (lost_ || !pending_.empty() ? kQuiet : kIdle)); }
  void resend(World& w, u64 taken) {
    for (auto& c : pending_)
      if (c.id > taken) w.send(kExchange, bytes(c));
  }
  u16 who_;
  std::deque<Command> pending_;
  u64 last_ = 0, seen_ = 0, resent_ = 0;
  i64 session_ = 0;
  bool welcome_ = false, lost_ = true;
};
}  // namespace flux
