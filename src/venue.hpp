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
//
// Neither has to begin at the start of the log. carry() writes all that a node has
// worked out so far, and a new node that reads it goes on as if it had read the log
// itself (venue_snapshot.hpp).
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
    if (e.what == What::LevelSet) out.push_back({MdKind::Level, e.side, 0, 0, e.price, e.qty, e.open, e.stock, 0, t});
    if (e.what == What::Traded && !e.maker) out.push_back({MdKind::Trade, e.side, 0, 0, e.price, e.qty, 0, e.stock, 0, t});
  }
  if (out.size() > before) out.back().last = 1;
}
// The log holds four kinds of record. Orders, which are for the book. The first
// login of each program, which only says who may trade. And a mark that the
// exchange writes each time it starts. That is the only one from trader 0, and
// nobody else can send one: receive() lets no message from trader 0 in, whatever
// it says. A login changes no prices, so RepairNode need not tell it from an order.
// The fourth kind is what the program nasdaq_gate put into words for us. It is the only
// one that is longer than a Command. See Wish.
inline Command session_mark(i64 now) { return {now, 0, 0, 0, 0, 0, 0, Act::Begin, 0, 0, kCommandMagic}; }

template <class F>
void each_command(std::string_view stored, F&& f) {
  for (; stored.size() >= sizeof(Command); stored.remove_prefix(sizeof(Command))) {
    Command c;
    memcpy(&c, stored.data(), sizeof c);
    if (c.magic != kTailMagic) f(c);
  }
}

// What one trader was told. Report 1 is at place 0. All of them are counted, and
// the newest ones are kept.
class History {
  std::deque<Report> kept_;  // A deque grows without copying.
  u64 forgotten_ = 0;

 public:
  size_t size() const { return size_t(forgotten_) + kept_.size(); }  // How many there ever were.
  u64 forgotten() const { return forgotten_; }            // Of those, the first ones, which are gone.
  const Report& operator[](u64 i) const { return kept_[i - forgotten_]; }
  auto begin() const { return kept_.begin(); }
  auto end() const { return kept_.end(); }
  // The session of report `n`, or 0 for n = 0. Each report names the session of the
  // one before it. So this is known for the last forgotten one too.
  i64 session_of(u64 n) const { return n > forgotten_ ? (*this)[n - 1].session : kept_.empty() ? 0 : kept_.front().previous; }
  // Forgets by count and never by time, so that a replay forgets the very same ones.
  void add(const Report& r, u64 keep) {
    kept_.push_back(r);
    trim(keep);
  }
  void trim(u64 keep) {
    for (; kept_.size() > keep; forgotten_++) kept_.pop_front();
  }
  void forget_as(const History& other) { trim(other.kept_.size()); }
  template <class Io>
  void carry(Io& io) {
    io(forgotten_), io.list(kept_);
  }
};

class VenueNode : public Node {
  struct Trader {
    u64 taken = 0;  // The last command id accepted.
    History reports;
    u64 sent = 0;   // How many of those went to the current connection.
    u64 seen = 0;   // How many there were when we last sent some.
    i64 program = 0;  // The newest program. Only it may trade.
    std::set<i64> replaced;  // All the ones before it. Kept for ever: nobody can tell when the last of them will wake up.
    NodeId at = 0;  // The connection on which it logged in last, or 0. Its reports go there.
    NodeId asks = 0;  // The connection of a new program, while its login is on its way into the log,
    i64 login = 0;    // the time that login was stamped with, which no other record has,
    i64 coming = 0;   // and that program.
    bool waiting = false;
  };
  Matcher book_;
  const u64 keep_;  // Reports of each trader.
  std::vector<Trader> trader_ = std::vector<Trader>(kTraders);
  std::vector<u16> waiting_;  // Traders with reports to send.
  std::vector<Event> events_;
  std::vector<Md> md_;  // Changes not sent yet.
  u64 md_first_ = 1;    // Number of the first of them.
  Session session_;
  i64 beat_ = 0;
  i64 newest_t_ = 0;  // The highest time on any command.
  bool gate_waits_ = false;  // Something has happened, and nasdaq_gate was not told.
  NodeId gate_ = 0;   // The connection of nasdaq_gate, or 0,
  u64 gate_name_ = 0;  // and which one it is. A later one has a higher name.
  std::string packet_;

  // Does our log hold the last report this trader has? If report 58 from session
  // S is there, so is everything before it. Raft compares logs the same way.
  // And do we still have every report after it? If not, letting the trader in would
  // hide that it missed some.
  bool agrees(const Command& login) const {
    auto& all = trader_[login.trader].reports;
    return login.id >= all.forgotten() && login.id <= all.size() && (login.id == 0 || all.session_of(login.id) == i64(login.target));
  }
  void apply(const Command& c, bool live) {
    newest_t_ = std::max(newest_t_, c.t);
    if (is_session_mark(c)) return new_session(c);
    if (c.act == Act::Login) return new_program(c);
    events_.clear();
    book_.apply(c, events_);
    if (is_order(c)) trader_[c.trader].taken = c.id;
    for (auto& e : events_) {
      if (e.what == What::LevelSet || book_.is_outside(e.trader)) continue;  // Those get their answers from nasdaq_gate, which reads our log.
      Trader& to = trader_[e.trader];
      const u64 said = to.reports.size();
      to.reports.add({said + 1, c.t, e.order, e.request, e.request ? c.program : 0, e.qty, session_.name, to.reports.session_of(said), e.price, e.open, e.trader,
                      e.stock, e.what, e.why, e.side, e.maker, kReportMagic, {}}, keep_);
      if (live) wants_reports(e.trader);
    }
    add_market_data(events_, c.t, md_);
    if (!live) md_first_ += md_.size(), md_.clear();
  }
  void new_session(const Command& mark) {
    // Only with a pair can a login be left over here: it was dropped with the lead.
    for (auto& t : trader_) t.asks = 0;
    gate_ = 0;
    session_.begin(mark.t, changes() + 1);
  }
  void new_program(const Command& login) {
    Trader& t = trader_[login.trader];
    // The same login can be in the log twice, when the first was slow to get there.
    if (login.program == t.program || t.replaced.contains(login.program)) return;
    t.replaced.insert(t.program);
    t.program = login.program;
  }
  // What nasdaq_gate says. It has turned messages of its clients into commands, and they are
  // logged as they are. Whatever they say, the core can take it. The order in which they come
  // has a meaning. So if one does not get into the log, none that is behind it may.
  void from_gate(World& w, NodeId from, Command c, std::string_view message) {
    if (c.act == Act::Gate) {
      if (c.id < gate_name_) return tell(w, from, 0, What::Refused, Why::TakenOver);
      gate_ = from, gate_name_ = c.id;
      return tell(w, from, 0, What::Welcome, Why::None, sure_at(w));
    }
    if (from != gate_ || c.trader >= kTraders || !good_tails(c, message.substr(sizeof c))) return tell(w, from, 0, What::Refused, Why::NotLoggedIn);
    c.t = next_time(w);
    std::string whole(message);
    memcpy(whole.data(), &c, sizeof c);
    if (!put_forward(w, c, whole)) gate_ = 0, tell(w, from, 0, What::Refused, Why::NotLoggedIn);
  }
  void wants_reports(u16 who) {
    Trader& t = trader_[who];
    if (!t.at || t.waiting) return;
    t.waiting = true;
    waiting_.push_back(who);
  }

 protected:
  // Nobody is logged in any more. Whoever owns the connections closes them.
  void forget_connections() {
    for (auto& t : trader_) t.at = 0;
    gate_ = 0;
  }
  // The four things that differ when the log is a pair of machines (safe.hpp).
  // Puts a command at the end of the log. It has not happened before happened()
  // is called. Our own log has it at once. `whole` is the command with its Tails, if it has
  // any. False: there is no room for it.
  virtual bool put_forward(World& w, const Command& c, std::string_view whole = {}) {
    w.append(whole.empty() ? bytes(c) : whole);
    happened(w, c);
    return true;
  }
  // The last command of this trader that was put forward.
  virtual u64 newest(u16 trader) const { return trader_[trader].taken; }
  // When this surely was the only exchange, and knew all that was ever published.
  virtual i64 sure_at(World& w) { return w.now(); }

  // A command is in the log for good, so now it happens. Results leave in wake().
  void happened(World& w, const Command& c) {
    apply(c, true);
    gate_waits_ = true;
    Trader& t = trader_[c.trader];
    if (t.asks && c.t == t.login) VenueNode::receive(w, std::exchange(t.asks, 0), bytes(c));  // Its login can be answered now.
    w.wake_at(0);  // At once. To ask what time it is for each order was a twentieth of all the work.
  }
  // No two commands have the same time, and a later one always has a higher time,
  // also when a machine with a slower clock takes over. Sessions rely on that:
  // they are named by it.
  i64 next_time(World& w, i64 after = 0) { return newest_t_ = std::max({w.now(), newest_t_ + 1, after + 1}); }
  // For a session, whose name must be new. A disk that lied may have lost the mark of the last
  // one, and after a power cut the clock may stand anywhere. Then one more than the log says is
  // the name that was used before, and a follower would take the two sessions for one.
  i64 new_name(World& w, i64 after = 0) {
    // One look at the clock. A real one says more the second time.
    const i64 now = w.now(), least = std::max(newest_t_, after) + 1;
    return newest_t_ = now >= least ? now : least + now % 1'000'000'000;
  }
  void tell(World& w, NodeId to, u16 who, What what, Why why, i64 sure = 0) {
    const Trader& t = trader_[who];
    const u64 gone = t.reports.forgotten();
    w.send(to, bytes(Report{0, w.now(), t.taken, t.reports.size(), sure, gone, session_.name, t.reports.session_of(gone), 0, book_.waiting(who), who, 0, what, why, 0, 0, kReportMagic, {}}));
  }

 public:
  explicit VenueNode(u32 orders = kMaxOrders, u64 keep = ~u64(0)) : book_(orders), keep_(std::max<u64>(keep, 1)) {}
  void restore(const Command& c) { apply(c, false); }
  // Writes all that restore() has built up into a snapshot, or reads one into a new
  // node. One function for both ways, so they can not disagree about what is in it.
  // Connections are left out: none of them survives a restart.
  template <class Io>
  void carry(Io& io) {
    io(session_), io(md_first_), io(newest_t_);
    book_.carry(io);
    for (auto& t : trader_) {
      io(t.taken), io(t.program), io.list(t.replaced), t.reports.carry(io);
      if constexpr (Io::kReads) t.reports.trim(keep_);  // It may be from a run that kept more.
    }
  }
  // Has no more reports than the other one has. Then the two can be compared.
  void forget_as(const VenueNode& other) {
    for (size_t t = 0; t < kTraders; t++) trader_[t].reports.forget_as(other.trader_[t].reports);
  }
  // May the sender of this message trade?
  bool logged_in(NodeId from, const Command& c) const {
    if (from_outside(c)) return from == gate_;
    return c.trader < kTraders && trader_[c.trader].at == from && trader_[c.trader].program == c.program;
  }
  // Whether to keep a connection: its trader is in, or the login is on its way into the log.
  bool keeps(NodeId from, const Command& c) const { return logged_in(from, c) || (c.trader < kTraders && trader_[c.trader].asks == from); }
  void start(World& w, std::string_view stored) override {
    each_command(stored, [&](const Command& c) { restore(c); });
    put_forward(w, session_mark(new_name(w)));
    w.flush();  // So the next start knows this name and takes a higher one, whatever its clock says.
  }
  void receive(World& w, NodeId from, std::string_view message) override {
    Command c;
    if (message.size() < sizeof c) return;
    memcpy(&c, message.data(), sizeof c);
    if (from_outside(c)) return from_gate(w, from, c, message);
    if (message.size() != sizeof c || c.magic != kCommandMagic || c.trader == 0 || c.trader >= kTraders) return;
    if (book_.is_outside(c.trader)) return tell(w, from, c.trader, What::Refused, Why::BadCommand);
    Trader& t = trader_[c.trader];
    if (t.replaced.contains(c.program)) return tell(w, from, c.trader, What::Refused, Why::TakenOver);
    if (c.act == Act::Login) {
      if (!agrees(c)) return tell(w, from, c.trader, What::Refused, Why::UnknownReport);
      if (c.program != t.program) {  // First the log, then the welcome. Or a restart could forget who was replaced.
        t.asks = from, t.login = c.t = next_time(w), t.coming = c.program;
        if (!put_forward(w, c)) t.asks = 0;  // Or we would wait for it for ever, and drop the orders of the program before it.
        return;
      }
      t.at = from;
      // Its first login was slow, so it sent another one, and the first has let it in. If we
      // went on waiting for the other, we would drop its orders without a word.
      if (t.coming == c.program) t.asks = 0;
      t.sent = c.id, t.seen = t.reports.size();
      tell(w, from, c.trader, What::Welcome, Why::None);
      if (t.sent < t.reports.size()) wants_reports(c.trader);
      return w.wake_at(w.now());
    }
    if (!logged_in(from, c)) return tell(w, from, c.trader, What::Refused, Why::NotLoggedIn);
    if (c.id <= t.taken) return tell(w, from, c.trader, What::Refused, Why::AlreadyDone);
    if (t.asks || c.id <= newest(c.trader)) return;  // A new program is coming in, or this one is on its way. Its report will tell.
    if (c.id != newest(c.trader) + 1) return tell(w, from, c.trader, What::Refused, Why::NumberGap);
    c.t = next_time(w);
    // There may be room again before the next order on this connection comes, and that can be
    // another trader's. It would go ahead of this one. So nobody listens to the connection any
    // more: whoever owns it asks keeps() after each message, and closes it.
    if (!put_forward(w, c)) t.at = 0;
  }
  // Sends whatever has built up. When busy, many commands share one packet.
  void wake(World& w) override {
    const i64 now = w.now(), sure = sure_at(w);
    // The traders involved first: an answer is one send, and behind the public
    // lines it would wait for two. A trader far behind gets a slice each time, so
    // the others are not held up. But twice what is new for it, if that is more, so whoever
    // makes reports quickly does not fall further behind. Not more for being far behind:
    // that would cut off a crowd that comes back at once. Whose next report is forgotten
    // meanwhile is told, and has to log in again.
    size_t left = 0;
    for (u16 who : waiting_) {
      Trader& t = trader_[who];
      if (t.sent < t.reports.forgotten()) {
        tell(w, t.at, who, What::Refused, Why::UnknownReport);
        t.at = 0, t.waiting = false;
        continue;
      }
      const u64 slice = std::max<u64>(256, 2 * (t.reports.size() - std::exchange(t.seen, t.reports.size())));
      for (u64 n = 0; t.sent < t.reports.size() && n < slice; n++) w.send(t.at, bytes(t.reports[t.sent++]));
      t.waiting = t.sent < t.reports.size();
      if (t.waiting) waiting_[left++] = who;
    }
    waiting_.resize(left);
    // Whoever has only the first of several packets has old prices from the next change on.
    for (size_t at = 0; at < md_.size(); at += kMdPerPacket) {
      const size_t end = std::min<size_t>(at + kMdPerPacket, md_.size());
      const i64 fresh = end < md_.size() ? std::min(sure, md_[end].t) : sure;
      write_packet(packet_, Pack::Data, session_, fresh, md_first_ + at, &md_[at], u32(end - at));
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
  // For whoever writes the log that nasdaq_gate reads, once all that has happened is in there. Then it need
  // not look again and again. It is what a Gate command gets too, so to miss one does no harm.
  void tell_gate(World& w) {
    if (std::exchange(gate_waits_, false) && gate_) tell(w, gate_, 0, What::Welcome, Why::None, sure_at(w));
  }
  i64 session() const { return session_.name; }
  u64 changes() const { return md_first_ - 1 + md_.size(); }
  const Matcher& book() const { return book_; }
  const History& reports(u16 who) const { return trader_[who].reports; }
};

class RepairNode : public Node {
  Matcher book_;
  std::vector<Event> events_;
  std::vector<Md> md_, answer_;
  std::vector<Md> kept_;  // The newest changes, each at its number modulo the size.
  u64 first_ = 1, last_ = 0;  // Which ones those are.
  Session session_;
  bool live_ = false;
  std::string packet_;
  const u32 part_;  // The most prices in one part of a snapshot.

  void keep(const Md& m) {
    kept_[++last_ & (kept_.size() - 1)] = m;
    first_ += last_ - first_ == kept_.size();
  }

 public:
  explicit RepairNode(size_t changes = 1 << 20, u32 orders = kMaxOrders, u32 part = kMaxAsk) : book_(orders), kept_(std::bit_ceil(changes)), part_(part) {}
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
    for (auto& m : md_) keep(m);
  }
  u64 changes() const { return last_; }
  const std::vector<Md>& last_changes() const { return md_; }  // Those of the last order. A mark makes none.
  // As in VenueNode.
  template <class Io>
  void carry(Io& io) {
    io(session_), io(first_), io(last_);
    book_.carry(io);
    if constexpr (Io::kReads) {
      const u64 end = std::exchange(last_, first_ - 1);
      for (Md m; last_ < end;) io(m), keep(m);
    } else {
      for (u64 n = first_; n <= last_; n++) io(kept_[n & (kept_.size() - 1)]);
    }
  }
  void forget_as(const RepairNode& other) { first_ = std::max(first_, other.first_); }
  void start(World&, std::string_view stored) override {
    each_command(stored, [&](const Command& c) { follow(c, true); });
  }
  void receive(World& w, NodeId from, std::string_view message) override {
    Packet ask;
    std::string_view body;
    if (!read_packet(message, ask, body) || !live_) return;
    if (ask.kind == Pack::AskSnapshot || ask.session != session_.name || ask.first < first_) {
      // One part of all books, as they are now. The follower comes back for the next one,
      // and who asks for changes that are gone gets the first.
      const u64 from_spot = ask.kind == Pack::AskSnapshot && ask.session == session_.name ? ask.spot : 0;
      answer_.clear();
      bool more = false;
      book_.each_level_from(from_spot, [&](u16 stock, u8 side, u32 price, u64 qty, u32 orders) {
        if (more = answer_.size() == part_; !more) answer_.push_back({MdKind::Level, side, 0, 0, price, qty, orders, stock, 0, 0});
        return !more;
      });
      if (!more && !answer_.empty()) answer_.back().last = 1;
      write_packet(packet_, Pack::Snapshot, session_, w.now(), last_, answer_.data(), u32(answer_.size()), ask.sent, from_spot);
      return w.send(from, packet_);
    }
    if (ask.kind != Pack::AskRange) return;
    if (ask.first > last_ || !ask.count) {
      write_packet(packet_, Pack::Heartbeat, session_, w.now(), last_ + 1, nullptr, 0, ask.sent);
      return w.send(from, packet_);
    }
    u32 n = u32(std::min<u64>(std::min<u32>(ask.count, kMaxAsk), last_ - ask.first + 1));
    answer_.clear();
    for (u32 i = 0; i < n; i++) answer_.push_back(kept_[(ask.first + i) & (kept_.size() - 1)]);
    write_packet(packet_, Pack::Data, session_, w.now(), ask.first, answer_.data(), n, ask.sent);
    w.send(from, packet_);
  }
  void wake(World&) override {}
};
}  // namespace flux
