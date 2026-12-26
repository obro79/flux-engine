// The two client halves, as Nodes. FeedNode follows prices, of all stocks. TraderNode
// sends orders and learns what became of every one of them.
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
// The snapshot comes in parts, each a little newer than the one before. So it goes on
// from the number of the first part, and the books are not good before that of the last.
// If the exchange starts again and its log ends before that, it takes a new snapshot.
class FeedNode : public Node {
 public:
  struct Counts {
    u64 used, repeated, damaged, asked, jumps, sessions;  // A jump: a snapshot after the first one.
    u64 won[2];                                           // Which line brought each change first.
  } counts{};

  // `orders`: the most the exchange can have waiting. There are never more prices. But the
  // parts of a snapshot are from different moments, so an order that moves ahead of them can
  // be in many. So there is twice the room, and if that is not enough, load() begins again.
  explicit FeedNode(u32 orders = kMaxOrders) : prices_(2 * size_t(orders)) {}

  // True when the books hold every change known to exist, whole commands only, and the
  // exchange said something less than 100 ms ago. It is one answer for all stocks,
  // because they share the numbers. "Ago" is by when it was SENT, so neither
  // silence nor a slow receiver working through old packets passes for fresh.
  // Otherwise the prices must not be used. As of the last time this Node was told
  // anything, so a program that was frozen must let it catch up first.
  bool good() const { return joined_ && newest_ < next_ && !stale_; }
  // The stock has to be a known one, from 1 to kStocks - 1.
  u32 best(u16 stock, u8 side) const {
    const u32 l = prices_.best(root_[stock][side], side);
    return l ? prices_[l].price : 0;
  }
  u64 qty(u16 stock, u8 side, u32 price) const {
    const u32 l = prices_.find(root_[stock][side], price);
    return l ? prices_[l].qty : 0;
  }
  template <class F>  // f(stock, side, price, quantity, orders), every price there is
  void each_level(F&& f) const {
    for (auto& stock : root_)
      for (u32 root : stock) prices_.each(root, 0, [&](const Prices::Level& q) { return f(q.stock, q.side, q.price, q.qty, q.count), true; });
  }
  size_t levels() const { return prices_.levels(); }
  u64 next() const { return next_; }
  // Past the newest part of the snapshot. Before that, the books are from different moments.
  bool of_one_moment() const { return joined_ && next_ > last_part_; }
  i64 session() const { return session_.name; }

  void start(World& w, std::string_view) override { check(w); }
  void wake(World& w) override { check(w); }
  void receive(World& w, NodeId from, std::string_view message) override {
    Packet h;
    std::string_view body;
    // No machine has been up for 2^60 ns, 36 years. Up to there see_age() can not overflow.
    // Whatever comes, time has gone by, and a slow machine gets to its alarm only after the pile.
    if (!read_packet(message, h, body) || h.sent > i64(1) << 60 || h.sent < 0) return counts.damaged++, see_age(w.now());
    if (h.session < session_.name) return see_age(w.now());  // A straggler, or a machine that does not know yet that it was replaced.
    if (h.session != session_.name) change_session(h, w.now());
    if (from == kLineA || from == kLineB) fresh_ = std::max(fresh_, h.sent);
    compare_clocks(h, w.now());
    if (h.kind == Pack::Data) {
      for (u32 i = 0; i < h.count; i++) hold(h.first + i, md_at(body, i), from);
      if (h.count) newest_ = std::max(newest_, h.first + h.count - 1);
    } else if (h.kind == Pack::Heartbeat) {
      newest_ = std::max(newest_, h.first - 1);
    } else if (h.kind == Pack::Snapshot) {
      load(w, h, body);
    }
    while (joined_ && number_[next_ % kWindow] == next_) use(w, held_[next_ % kWindow]);
    see_age(w.now());
    if (good() && told_ != next_) {  // Something new, or it only now became good.
      told_ = next_;
      on_book(w);
    }
    check(w);
  }

 protected:
  virtual void on_change(World&, u64 /*number*/, const Md&) {}  // Every change, once, in order.
  virtual void on_snapshot(World&, u64 /*includes*/) {}  // The changes after this number come next.
  virtual void on_book(World&) {}  // The book moved and is good.

 private:
  static constexpr u64 kWindow = 1 << 16;          // Changes held while waiting for an earlier one.
  static constexpr i64 kPatience = 200'000;        // The other line gets this long before we ask.
  static constexpr i64 kAgain = 5'000'000;         // Then we ask again.
  static constexpr i64 kStale = 100'000'000;       // Ten missed heartbeats.
  static constexpr i64 kTiming = 1'000'000'000;    // Clocks drift, so compare them again this often.
  static constexpr i64 kNever = -(i64(1) << 62);   // Not 0: a machine that just started has a clock near 0.

  // How old is a packet, when the two clocks may be set differently? Ask the
  // exchange something. With numbers: our clock says 500 when we ask, and the
  // answer says it was sent at 9520 by the exchange's clock. It was sent after we
  // asked, so at 9520 there it was 500 or later here: offset = 500 - 9520 = -9020.
  // Now it is 640 here. A packet sent at 9600 there was sent at 9600 - 9020 = 580
  // or later here, so it is 60 old at the most. The bound errs on the safe side.
  // Only a question asked since we moved to this session counts: a session that
  // is over can not answer one, so it can never pass for good.
  void compare_clocks(const Packet& h, i64 now) {
    if (!h.asked || h.asked < moved_at_ || h.asked > now) return;  // The last: asked before this machine restarted.
    offset_ = h.asked - h.sent;
    timed_ = true;
    time_again_ = now + kTiming;
  }
  void see_age(i64 now) { stale_ = !timed_ || now - offset_ - fresh_ >= kStale; }
  void ask(World& w, Pack kind, u32 count) {
    write_packet(ask_, kind, session_, w.now(), next_, nullptr, count, 0, spot_);
    w.send(kRepair, ask_);
    counts.asked++;
  }

  // The exchange restarted. If its log kept everything we used, we carry on. If
  // we are past the point where the new session began, our last changes no longer
  // exist, and if we missed a whole session we can not tell. Then start afresh.
  // The later parts of a snapshot are ahead of next_, so they are asked about too.
  // Changes held for later may be from the lost part, so those always go.
  void change_session(const Packet& h, i64 now) {
    bool kept = joined_ && h.previous == session_.name && next_ <= h.since && last_part_ < h.since;
    counts.sessions++;
    session_ = {h.session, h.previous, h.since};
    std::fill(number_.begin(), number_.end(), 0);
    if (!kept) joined_ = false, next_ = told_ = 0;
    spot_ = 0;
    newest_ = h.since - 1;
    ask_at_ = time_again_ = 0;
    fresh_ = kNever;
    timed_ = false;  // Its machine's clock may have started again.
    moved_at_ = now;
  }
  void hold(u64 n, const Md& m, NodeId from) {
    if (!wanted(n)) return void(counts.repeated++);
    number_[n % kWindow] = n;
    held_[n % kWindow] = m;
    if (from == kLineA || from == kLineB) counts.won[from - kLineA]++;
  }
  bool wanted(u64 n) const {
    u64 there = number_[n % kWindow];
    // While joining we do not know what we need, so the newest wins its place.
    if (!joined_) return n > there;
    return n >= next_ && n < next_ + kWindow && n != there;
  }
  // False if there is no room for one more price.
  bool set(const Md& m) {
    if (m.kind != MdKind::Level || m.side > 1 || m.price == 0 || m.price >= kPrices || m.stock == 0 || m.stock >= kStocks) return true;
    u32& root = root_[m.stock][m.side];
    const bool there = prices_.find(root, m.price);
    if (!m.qty) return there ? prices_.erase(root, m.price) : void(), true;
    if (!there && prices_.full()) return false;
    Prices::Level& l = prices_[prices_.insert(root, m.stock, m.side, m.price)];
    l.qty = m.qty, l.count = m.orders;
    return true;
  }
  // With a snapshot. Until it is here there is no book, which is better than a wrong one.
  void begin_again() { joined_ = false, told_ = spot_ = 0, ask_at_ = 0; }
  void use(World& w, const Md& m) {
    if (!set(m)) return begin_again();
    counts.used++;
    // Half way through a command. So there is a next change, even if nobody has
    // told us of it yet, and the book is not good until it is here.
    if (!m.last) newest_ = std::max(newest_, next_ + 1);
    on_change(w, next_, m);
    next_++;
  }
  // One part of a snapshot, if it is the one we need. The first may not be behind us:
  // that would undo changes. The others may not be behind the first, or they would lack
  // changes that we no longer ask for. That can only be a very late one.
  void load(World& w, const Packet& h, std::string_view body) {
    newest_ = std::max(newest_, h.first);  // The books need all changes up to the last part's number.
    if (h.spot != spot_ || h.first < (spot_ ? first_part_ : next_)) return;
    if (!spot_) {
      joined_ = false, first_part_ = last_part_ = h.first;
      prices_.clear(), std::fill(root_.begin(), root_.end(), std::array<u32, 2>{});
    }
    last_part_ = std::max(last_part_, h.first);
    for (u32 i = 0; i < h.count; i++)
      if (!set(md_at(body, i))) return begin_again();
    ask_at_ = 0;
    if (const Md end = h.count ? md_at(body, h.count - 1) : Md{}; h.count && !end.last) return void(spot_ = Matcher::spot(end.stock, end.side, end.price) + 1);
    if (std::exchange(loaded_, true)) counts.jumps++;
    joined_ = true, catching_up_ = true, spot_ = 0;
    next_ = first_part_ + 1;
    on_snapshot(w, first_part_);
  }
  // Decides whether to ask for something, and when to look again.
  void check(World& w) {
    const i64 now = w.now();
    see_age(now);
    if (joined_ && now >= time_again_) {
      ask(w, Pack::AskRange, 0);  // Asks for no changes, only for the time.
      time_again_ = now + (timed_ ? kTiming : kAgain);
    }
    w.wake_at(joined_ && newest_ < next_ ? nothing_missing(now) : something_missing(w, now));
  }
  // Both return when to look again.
  i64 nothing_missing(i64 now) {
    ask_at_ = 0, catching_up_ = false;
    const i64 goes_stale = fresh_ + offset_ + kStale;
    return std::min(time_again_, stale_ ? now + kStale : goes_stale);
  }
  i64 something_missing(World& w, i64 now) {
    if (!ask_at_ || missing_ != next_) {  // Only just noticed. The other line may still bring it.
      missing_ = next_;
      ask_at_ = joined_ ? now + kPatience : now;
    }
    if (now < ask_at_) return ask_at_;
    // Very far behind, a snapshot is the shorter way. But not right after one: if much
    // happened while it came, the next would end no better. The exchange still has those changes.
    if (!joined_ || (newest_ - next_ >= kWindow && !catching_up_)) {
      ask(w, Pack::AskSnapshot, 0);
      ask_at_ = now + 10 * kAgain;  // A part is large. Asking twice gets two.
    } else {
      u64 n = next_;  // How far does the hole go?
      while (n <= newest_ && n < next_ + kMaxAsk && number_[n % kWindow] != n) n++;
      ask(w, Pack::AskRange, u32(n - next_));
      ask_at_ = now + kAgain;
    }
    return ask_at_;
  }

  Prices prices_;
  std::vector<std::array<u32, 2>> root_ = std::vector<std::array<u32, 2>>(kStocks);  // Of each stock: who buys, who sells.
  std::vector<Md> held_ = std::vector<Md>(kWindow);
  std::vector<u64> number_ = std::vector<u64>(kWindow);
  bool joined_ = false, loaded_ = false, timed_ = false, stale_ = true;
  bool catching_up_ = false;  // Since the last snapshot, something was missing all the time.
  u64 spot_ = 0;        // Where the next part of a snapshot has to begin.
  u64 first_part_ = 0;  // What the first part included,
  u64 last_part_ = 0;   // and what the newest one did.
  Session session_;
  i64 ask_at_ = 0;    // When to ask for what is missing. 0 while nothing is.
  i64 moved_at_ = 0;  // When we came to this session.
  i64 fresh_ = kNever;     // When the newest packet was sent, by the exchange's clock.
  i64 offset_ = 0;         // Our clock less the exchange's, at the least.
  i64 time_again_ = 0;     // When to compare the clocks again.
  u64 next_ = 0;     // The next change the book needs.
  u64 newest_ = 0;   // The newest change known to exist.
  u64 missing_ = 0;  // What next_ was when ask_at_ was set.
  u64 told_ = 0;     // What next_ was at the last on_book().
  std::string ask_;
};

// Sends commands and keeps each one until its answer comes. After any silence or
// break it logs in again, saying which report it has last. The exchange fills in
// the missing reports, and any command the exchange never took is sent again
// under its old number.
//
// A program that starts with an empty memory first hears its whole history. Only
// then is it ready: it knows what it owns and which command numbers are used up.
//
// The exchange keeps only the newest reports. If some that the program needs are
// gone, it is asked whether it can go on without them. Unless it says yes, it stops.
//
// A program that hung may have been replaced by a new one. When it wakes up the
// exchange refuses it, and it stops with TakenOver.
//
// The exchange may be two machines, of which one leads. The other one refuses
// everybody. Whoever hears nothing, or only a no, tries the next one.
struct TakenOver : std::runtime_error {
  TakenOver() : std::runtime_error("another program is using this trader number") {}
};
class TraderNode : public Node {
 public:
  explicit TraderNode(u16 trader, u32 machines = 1) : who_(trader), machines_(machines) {}
  bool ready() const { return ready_; }  // Send nothing before this.
  size_t waiting() const { return pending_.size(); }
  u64 seen() const { return seen_; }
  u64 last() const { return last_; }  // The number of its newest command.
  // How many of its orders are in the book, as of the last report. Known once ready, and
  // also right for a program that went on without some reports: then some of them may be
  // orders it never heard of. Each has the number of one of its commands.
  u32 open() const { return open_; }

  u64 submit(World& w, Command c) {
    c.trader = who_, c.id = ++last_, c.program = program_, c.magic = kCommandMagic;
    pending_.push_back(c);
    if (!lost_) w.send(at_, bytes(c));
    if (pending_.size() == 1) quiet_until(w);
    return c.id;
  }
  void login(World& w, bool lost = true) {
    lost_ = lost, asked_ = true;
    Command c{0, seen_, u64(session_), program_, 0, 0, who_, Act::Login, 0, 0, kCommandMagic};
    w.send(at_, bytes(c));
    quiet_until(w);
  }
  void start(World& w, std::string_view) override {
    program_ = w.now();  // Only a name, no two alike. Two programs would have to start in the same tick of the clock to share it.
    login(w);
  }
  void wake(World& w) override {
    // With nothing outstanding, still look in now and then: a fill whose report
    // was lost would otherwise stay unknown until the next one.
    if (asked_) next_machine();  // Asked here, and was not let in.
    login(w, asked_ || busy());
  }
  // The connection broke, or could not be made. Log in once there is a new one.
  void cut_off() { lost_ = true, next_machine(); }
  NodeId machine() const { return at_; }
  void receive(World& w, NodeId, std::string_view message) override {
    Report r;
    if (message.size() != sizeof r) return;
    memcpy(&r, message.data(), sizeof r);
    if (r.magic != kReportMagic || r.trader != who_) return;
    if (r.what == What::Welcome) {
      lost_ = asked_ = false;
      if (r.request >= seen_) history_ = r.request, open_ = r.open;  // Else an old welcome that comes late.
      if (!ready_) last_ = r.order;
      if (seen_ >= history_) ready_ = true;
      resent_ = r.order;
      return resend(w, r.order);
    }
    if (r.what == What::Refused) {
      if (r.why == Why::UnknownReport) return unknown(w, r);
      if (r.why == Why::TakenOver) throw TakenOver();
      if (r.why == Why::NotLoggedIn && !lost_) login(w);
      // One lost command makes every later one refused. Answer only the first.
      if (r.why == Why::NumberGap && resent_ != r.order) {
        resent_ = r.order;
        resend(w, r.order);
      }
      return;  // AlreadyDone: its report is on the way or already here.
    }
    if (r.number <= seen_) return;  // Seen before.
    if (r.number > seen_ + 1 || r.previous != session_) {
      // One went missing, or ours is from a part of the log that is gone. Either
      // way the exchange can tell: name our last report and see if it agrees.
      if (!lost_) login(w);
      return;
    }
    if (r.request) answered(r);
    seen_++;
    session_ = r.session;
    if (seen_ > history_) open_ += u32(r.what == What::Accepted) - u32(r.what == What::Canceled || (r.what == What::Traded && !r.open));
    if (seen_ == history_) ready_ = true;
    quiet_until(w);
    on_report(w, r);
  }

 protected:
  virtual void on_report(World&, const Report&) {}  // Every report, once, in order.
  // Reports `first` to `last` are gone for good. True: go on with the one after them.
  virtual bool go_on_without(u64 /*first*/, u64 /*last*/) { return false; }

 private:
  static constexpr i64 kQuiet = 50'000'000, kIdle = 1'000'000'000;
  void next_machine() { at_ = kExchange + (at_ - kExchange + 1) % machines_; }
  bool busy() const { return !ready_ || !pending_.empty(); }
  void quiet_until(World& w) { w.wake_at(w.now() + (asked_ || busy() ? kQuiet : kIdle)); }
  // The exchange can not go on from our last report. There are two reasons.
  void unknown(World& w, const Report& r) {
    if (r.qty == seen_ && r.previous == session_) return;  // We asked twice, and went on after the first no.
    if (r.qty <= seen_) throw std::runtime_error("this trader was told things that the exchange's log no longer has");
    // Only a program that has sent nothing yet can go on: among what is gone may be answers.
    if (ready_ || !go_on_without(seen_ + 1, r.qty))
      throw std::runtime_error("the exchange no longer keeps reports " + std::to_string(seen_ + 1) + " to " + std::to_string(r.qty) + " of this trader");
    seen_ = r.qty, session_ = r.previous;
    login(w);
  }
  // Every command gets one answer, in order. So this is either history from before
  // this program was ready, or the answer to the oldest command still waiting.
  void answered(const Report& r) {
    if (!ready_) return;
    if (pending_.empty() || pending_.front().id != r.request || r.program != program_) throw TakenOver();
    pending_.pop_front();
  }
  void resend(World& w, u64 taken) {
    for (auto& c : pending_)
      if (c.id > taken) w.send(at_, bytes(c));
  }
  const u16 who_;
  const u32 machines_;
  NodeId at_ = kExchange;  // The machine we are talking to.
  std::deque<Command> pending_;
  u64 last_ = 0, seen_ = 0, resent_ = 0;
  u64 history_ = 0;  // How many reports there were when we were last welcomed.
  u32 open_ = 0;     // Orders in the book, after report history_ or the last one seen.
  i64 session_ = 0;  // Of the last report seen.
  i64 program_ = 0;
  bool ready_ = false;
  bool lost_ = true;    // Send nothing before the next welcome.
  bool asked_ = false;  // The last login has no welcome yet.
};
}  // namespace flux
