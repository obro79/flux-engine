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
    u64 used, repeated, damaged, asked, jumps, sessions;  // A jump: a snapshot after the first one.
    u64 won[2];                                           // Which line brought each change first.
  } counts{};

  // True when the book holds every change known to exist, and the exchange said
  // something less than 100 ms ago. "Ago" is by when it was SENT, so neither
  // silence nor a slow receiver working through old packets passes for fresh.
  // Otherwise the prices must not be used. As of the last time this Node was told
  // anything, so a program that was frozen must let it catch up first.
  bool good() const { return joined_ && newest_ < next_ && !stale_; }
  u32 best(u8 side) const { return side ? prices_[1].lowest() : prices_[0].highest(); }
  u64 qty(u8 side, u32 price) const { return qty_[side][price]; }
  u64 next() const { return next_; }
  i64 session() const { return session_.name; }

  void start(World& w, std::string_view) override { check(w); }
  void wake(World& w) override { check(w); }
  void receive(World& w, NodeId from, std::string_view message) override {
    Packet h;
    std::string_view body;
    if (!read_packet(message, h, body)) return void(counts.damaged++);
    if (h.session == session_.previous && h.session) return;  // A straggler. Ours is known to have replaced it.
    // One from longer ago takes us back for a moment, and the next live packet
    // mends that. Guessing which of two sessions is older could leave us deaf.
    if (h.session != session_.name) change_session(h, w.now());
    if (from == kLineA || from == kLineB) fresh_ = std::max(fresh_, h.sent);
    // This answer was sent after we asked. So its clock said `sent` at a moment
    // when ours said `asked` or later, whatever either clock is set to. Only a
    // question asked since we moved to this session counts: a session that is
    // over can not answer one, so it can never pass for good.
    if (h.asked && h.asked >= moved_at_) offset_ = h.asked - h.sent, timed_ = true, time_again_ = w.now() + kTiming;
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
    see_age(w.now());
    if (good() && std::exchange(told_, next_) != next_) on_book(w);  // Also when it only now became good.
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
  static constexpr i64 kStale = 100'000'000;       // Ten missed heartbeats.
  static constexpr i64 kTiming = 1'000'000'000;    // Clocks drift, so compare them again this often.
  static constexpr i64 kNever = -(i64(1) << 62);   // Not 0: a machine that just started has a clock near 0.

  void see_age(i64 now) { stale_ = !timed_ || now - offset_ - fresh_ >= kStale; }
  void ask(World& w, Pack kind, u32 count) {
    write_packet(ask_, kind, session_, w.now(), next_, nullptr, count);
    w.send(kRepair, ask_);
    counts.asked++;
  }

  // The exchange restarted. If its log kept everything we used, we carry on. If
  // we are past the point where the new session began, our last changes no longer
  // exist, and if we missed a whole session we can not tell. Then start afresh.
  // Changes held for later may be from the lost part, so those always go.
  void change_session(const Packet& h, i64 now) {
    bool kept = joined_ && h.previous == session_.name && next_ <= h.since;
    counts.sessions++;
    session_ = {h.session, h.previous, h.since};
    std::fill(number_.begin(), number_.end(), 0);
    if (!kept) joined_ = false, next_ = told_ = 0;
    newest_ = h.since - 1;
    asked_at_ = time_again_ = 0;
    fresh_ = kNever;
    timed_ = false;  // Its machine's clock may have started again.
    moved_at_ = now;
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
    if (loaded_) counts.jumps++;
    loaded_ = true;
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
    see_age(now);
    if (joined_ && now >= time_again_) ask(w, Pack::AskRange, 0), time_again_ = now + (timed_ ? kTiming : kAgain);
    if (joined_ && newest_ < next_) {
      asked_at_ = 0;
      return w.wake_at(std::min(time_again_, stale_ ? now + kStale : fresh_ + offset_ + kStale));
    }
    if (!asked_at_ || missing_ != next_) missing_ = next_, asked_at_ = joined_ ? now + kPatience : now;
    if (now >= asked_at_) {
      u64 n = next_;
      while (n <= newest_ && n < next_ + kMaxAsk && number_[n % kWindow] != n) n++;
      bool far = !joined_ || newest_ - next_ >= kWindow;
      ask(w, far ? Pack::AskSnapshot : Pack::AskRange, u32(n - next_));
      asked_at_ = now + (far ? 10 * kAgain : kAgain);  // A snapshot is large. Asking twice gets two.
    }
    w.wake_at(asked_at_);
  }

  std::array<PriceSet, 2> prices_;
  std::array<std::vector<u64>, 2> qty_{std::vector<u64>(kPrices), std::vector<u64>(kPrices)};
  std::vector<Md> held_ = std::vector<Md>(kWindow);
  std::vector<u64> number_ = std::vector<u64>(kWindow);
  bool joined_ = false, loaded_ = false, timed_ = false, stale_ = true;
  Session session_;
  i64 asked_at_ = 0, moved_at_ = 0;
  i64 fresh_ = kNever;               // When the newest packet was sent, by the exchange's clock.
  i64 offset_ = 0, time_again_ = 0;  // Our clock less the exchange's, at the least.
  u64 next_ = 0, newest_ = 0, missing_ = 0, told_ = 0;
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
      welcome_ = true, lost_ = false;
      last_ = std::max(last_, r.order);
      resent_ = r.order;
      return resend(w, r.order);
    }
    if (r.what == What::Refused) {
      if (r.why == Why::UnknownReport) throw std::runtime_error("this trader was told things that the exchange's log no longer has");
      if (r.why == Why::NotLoggedIn && !lost_) login(w);
      // One lost command makes every later one refused. Answer only the first.
      if (r.why == Why::NumberGap && std::exchange(resent_, r.order) != r.order) resend(w, r.order);
      return;  // AlreadyDone: its report is on the way or already here.
    }
    if (r.number <= seen_) return;  // Seen before.
    if (r.number > seen_ + 1 || r.previous != session_) {
      // One went missing, or ours is from a part of the log that is gone. Either
      // way the exchange can tell: name our last report and see if it agrees.
      if (!lost_) login(w);
      return;
    }
    seen_++;
    session_ = r.session;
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
  i64 session_ = 0;  // Of the last report seen.
  bool welcome_ = false, lost_ = true;
};
}  // namespace flux
