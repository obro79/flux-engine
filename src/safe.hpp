// The exchange on two machines. Once a trader was told "your order is in" or "you
// traded", that stays true even if the machine that said it is destroyed.
//
// venue.hpp decides what an order does, pair.hpp keeps one log on two machines.
// This puts the first on top of the second.
//
//   trader ---> the leader checks the number and the time, and puts the command
//               at the end of the pair's log
//               the pair copies it and RELEASES it: final, on both machines
//               both machines now apply it, to books that were equal before
//   trader <--- the leader sends the results
//
// Why nothing told is ever untrue. Only released commands are applied, everything
// a trader or a price follower hears is worked out from applied commands, and the
// same commands in the same order give the same results on both machines. So the
// other machine needs no special step to take over. It already has it all.
//
// Who may speak. A new leader has every released record in its log, but not all of
// it may be known to be released yet. If it spoke then, it could deny a report that
// a trader holds. So first it writes a session mark into the log, and says nothing
// before that mark is released, because then so is everything before it. (Raft: a
// leader commits an entry of its own term first.)
//
// So every takeover is a new session. Followers do not need a snapshot for it, but
// they must know, because the new machine's clock is another one.
//
// An old leader that is cut off goes on talking for a moment. All it can say was
// released, so it is true, but it may be old news. Three things follow:
//   prices    carry the last moment at which it surely led, and not the time
//             now. A follower stops calling them good after 100 ms, as always.
//   orders    are put forward, never released, and so never answered. A trader who
//             waits tries the other machine. (TraderNode)
//   logins    of a trader who knows more than it does are sent to the other machine.
//             A new program is let in once its login is released, so never here.
//
// If the lead is lost, what was put forward may be dropped or may still happen.
// Nobody was told either. Traders send it again under the same number, and the
// pair's log takes each number once.
//
// A snapshot is what this has worked out from the records up to one of them (see
// venue_snapshot.hpp). The pair says when a start begins with one, and which.
#pragma once
#include "log.hpp"
#include "pair.hpp"
#include "venue.hpp"
#include "venue_snapshot.hpp"

namespace flux {
class SafeVenue : public VenueNode {
  // The outside world as one of our two halves sees it: with an alarm of its own.
  struct Half : World {
    World* w = nullptr;
    NodeId first;  // What to add to a node's number.
    i64 due = 0;
    explicit Half(NodeId n) : first(n) {}
    i64 now() override { return w->now(); }
    void send(NodeId to, std::string_view m) override { w->send(first + to, m); }
    void wake_at(i64 t) override { due = t; }
    void append(std::string_view record) override { w->append(record); }
    void flush() override { w->flush(); }
    void append_part(std::string_view piece) override { w->append_part(piece); }
    void keep_parts(size_t n) override { w->keep_parts(n); }
    void keep(u64 seq, std::string_view whole) override { w->keep(seq, whole); }
    std::string kept(u64 seq, size_t from, size_t most) override { return w->kept(seq, from, most); }
    void keep_only(const std::vector<u64>& all) override { w->keep_only(all); }
  } peers_{kExchange}, clients_{0};
  pair::Pair pair_;
  const u64 at_once_;  // Commands applied before it listens again.
  u64 applied_ = 0;  // Records of the pair's log that have happened here.
  u64 term_ = 0;     // The one we lead in, or 0.
  i64 mine_ = 0;     // The session we began in that term, or 0.
  std::shared_ptr<const snapshot::Saved> saved_;  // What this start began with, if anything.
  bool lost_ = false;  // The lead, since somebody last asked.

  // The pair keeps each client's records in order, without holes, once. So every
  // trader is two clients of it: one for orders, whose numbers are the trader's own,
  // and one for logins and session marks, which are only counted.
  // All that comes from nasdaq_gate is one more client, also only counted.
  static NodeId client(const Command& c) { return from_outside(c) ? 2 * kTraders : is_order(c) ? c.trader : kTraders + c.trader; }
  // Records are stored as a recorder stores them, so whatever reads a log can read ours. The
  // result is good until the next call: it is the same memory each time.
  std::string made_;
  std::string_view stored(const Command& c, std::string_view whole) {
    if (whole.empty()) whole = bytes(c);
    Rec r{};
    r.len = u32(whole.size()), r.kind = Frame, r.t = c.t;
    return made_.assign(bytes(r)).append(whole);
  }
  bool put_forward(World&, const Command& c, std::string_view whole = {}) override {
    // A full log takes no more from traders. But without its mark a new leader could
    // not even hand over reports of what was done long ago.
    return pair_.put_forward(peers_, client(c), pair_.newest_from(client(c)) + 1, stored(c, whole), is_session_mark(c));
  }
  u64 newest(u16 trader) const override { return pair_.newest_from(trader); }  // Goes back by itself when records are dropped.
  // What is released is out, but it happens here only so many at a time. While some of it has not, a
  // follower who has all that we have told him so far has old prices from the next command on.
  i64 sure_at(World& w) override {
    const i64 sure = pair_.sure_at(w.now());
    return applied_ < pair_.released() ? std::min(sure, command(applied_ + 1).t) : sure;
  }

  // After every call to the pair: what did it change?
  void look() {
    const u64 led = pair_.role() == pair::Pair::Leader ? pair_.term() : 0;
    if (const u64 before = std::exchange(term_, led); led != before) {
      mine_ = 0;
      if (before) lost_ = true, forget_connections();
      if (led) {
        // Later than all that is in the log, released or not.
        Command mark = session_mark(new_name(peers_, pair_.last() > pair_.begin() ? command(pair_.last()).t : 0));
        mine_ = mark.t;
        put_forward(peers_, mark);
      }
    }
    // A machine that restarts has its whole log to go through. In one go that would take
    // a second for ten million records, and the other machine would think it is gone.
    for (u64 end = std::min(pair_.released(), applied_ + at_once_); applied_ < end;) {
      Command c = command(++applied_);
      speaks() ? happened(clients_, c) : restore(c);
      if (c.t == mine_) clients_.wake_at(0);  // From here on we speak.
    }
  }
  void begin(World& w) { peers_.w = clients_.w = &w; }
  void end(World& w) {
    if (applied_ < pair_.released()) return w.wake_at(w.now());  // More to do, right after the messages that wait.
    w.wake_at(speaks() ? std::min(peers_.due, clients_.due) : peers_.due);
  }

 public:
  // 10,000 commands take about a millisecond.
  SafeVenue(NodeId me, pair::Config config, u32 orders = kMaxOrders, u64 at_once = 10'000, u64 reports = ~u64(0)) : VenueNode(orders, reports), pair_(me, config), at_once_(at_once) {}

  Command command(u64 seq) const {
    Command c;
    memcpy(&c, pair_.entry(seq).data.data() + sizeof(Rec), sizeof c);
    return known(c);  // The other machine, or this one before, may have run an older version.
  }
  // Whether we lead, and everything ever released has happened here.
  bool speaks() const { return mine_ && session() == mine_; }
  i64 mine() const { return mine_; }
  // True once each time the lead was lost. Then every order connection has to be closed,
  // before anything more is read from it. What was put forward may have been dropped, and
  // if we lead again, the rest of what a connection carries would go ahead of that. For one
  // trader the numbers prevent it. But a connection can carry many traders, whose orders
  // depend on each other.
  bool take_lost_lead() { return std::exchange(lost_, false); }
  u64 applied() const { return applied_; }
  const pair::Pair& pair() const { return pair_; }
  std::string take_refusal() { return pair_.take_refusal(); }
  void known_released(u64 seq) { pair_.known_released(seq); }  // After start(), see there.

  void start(World& w, std::string_view disk) override {
    begin(w);
    pair_.start(peers_, disk);
    if (const u64 seq = pair_.begin()) {
      Bytes whole;
      whole.reserve(pair_.snapshot_bytes());
      for (std::string some; !(some = w.kept(seq, whole.size(), snapshot::kPiece)).empty();) whole += some;
      saved_ = std::make_shared<const snapshot::Saved>(snapshot::unpack(std::move(whole)));
      snapshot::put_into(static_cast<VenueNode&>(*this), saved_->venue);
      applied_ = seq;
    }
    if (pair_.last() > pair_.begin()) command(pair_.begin() + 1);  // Refuses an old journal at once.
    end(w);
  }
  // Taken once: it can be large.
  std::shared_ptr<const snapshot::Saved> take_saved() { return std::move(saved_); }
  // The World keeps a new snapshot of all up to that record. False if that has not happened
  // here yet, so it has to be offered again. The released log can be ahead of us after a kill:
  // it still has what the program before us released, and we do not know yet that it was.
  bool have_snapshot(World& w, u64 seq, u64 size, u32 sum) {
    if (seq > applied_) return false;
    begin(w);
    if (seq > pair_.begin()) pair_.have_snapshot(peers_, seq, size, sum);
    end(w);
    return true;
  }
  void receive(World& w, NodeId from, std::string_view message) override {
    begin(w);
    if (from >= kExchange && from <= kExchange + pair::kWitness) {
      pair_.receive(peers_, from - kExchange, message);
      look();
    } else if (Command c; message.size() >= sizeof c) {
      memcpy(&c, message.data(), sizeof c);
      const bool knows_more = !from_outside(c) && c.act == Act::Login && c.trader < kTraders && c.id > reports(c.trader).size() && i64(c.target) >= session();
      if (speaks() && !knows_more) VenueNode::receive(clients_, from, message);
      else if (is_command(c) && c.trader < kTraders) tell(w, from, c.trader, What::Refused, Why::NotLoggedIn);
    }
    end(w);
  }
  void wake(World& w) override {
    begin(w);
    const i64 now = w.now();
    if (speaks() && now >= clients_.due) VenueNode::wake(clients_);  // Before the pair, which may wait for the disk.
    if (now >= peers_.due) {
      peers_.due = INT64_MAX;
      pair_.wake(peers_);
    }
    look();
    end(w);
  }
};
}  // namespace flux
