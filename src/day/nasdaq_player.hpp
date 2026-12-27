// Plays a tape in Nasdaq's published formats: orders in OUCH 5.0 over SoupBinTCP. These are
// the rules. nasdaq_player.cpp gives them sockets, a clock and notes. The plan is the one of
// player.hpp: when a line is due is fixed before it starts, and nothing moves it.
//
// What a line of the tape becomes:
//   limit, market, trade now, only wait   Enter Order. "Only wait" is post-only
//   cancel                                Cancel Order, with 0
//   replace, same price and not more      Cancel Order, with the new size: that keeps its place
//   replace, any other                    Replace Order, which goes to the back, as it does with us
//
// What OUCH has no place for. If the tape has one of these, nothing is sent at all:
//   - an order for more than 999,999 shares, or at a price above what we can count to
//   - a cancel or a replace of nothing, or for another stock or side than the order has
//
// The order between traders. Our own format has one connection for all of them, and that keeps
// the tape's order. In OUCH each account has a connection of its own, and nobody promises which
// of two is read first. But the trades hang on it. So a line waits until the last line of
// another trader in the same stock is answered. Orders for different stocks never meet, so
// they do not wait for each other. This is time that the format costs, and it is measured.
//
// OUCH also ignores a number that is lower than the last one. With one row of numbers for each
// account, a line that waits would hold up all other stocks. So there are 256 rows, one for each
// channel (UserRefIdx), and a stock is always in the same one. Such a row is called a lane here.
//
// After a break: log in with the number of the last message seen, hear what was missed, and send
// everything that has no answer again, in the order in which it went out first. What the exchange
// has already is ignored by it.
//
// A cancel that comes too late has no answer at all. So a line is also done when a later one of
// the same connection is answered. If nothing comes for a moment, we ask an Account Query, which is
// always answered. Its channel is a new one each time, so an old answer is not taken for a new one.
#pragma once
#include <climits>
#include <deque>
#include <span>
#include <vector>

#include "../nasdaq/ouch.hpp"
#include "../nasdaq/soup.hpp"
#include "../match.hpp"
#include "tape.hpp"

namespace flux::day {
// Every name comes from a number, so the tape needs no list of names beside it.
inline std::string stock_name(u16 stock) { return "S" + std::to_string(stock); }
inline std::string user_name(u16 trader) { return "T" + std::to_string(trader); }
inline std::string password(u16 trader) { return "made-up" + std::to_string(trader); }

class NasdaqPlayer {
 public:
  struct Config {
    u64 speed = 1000;    // In thousandths of the tape's own. 0: everything is due at the start.
    u32 machines = 1;    // 1 or 2.
    u64 most = 4096;     // Messages on their way for each account. More would only pile up in our own memory.
    i64 quiet = 100'000'000;  // Silence after which a machine that owes us something is left.
    i64 retry = 5'000'000;    // Not more often than this do we knock.
    i64 ask = 5'000'000;      // Silence after which we ask whether what we sent was read.
    i64 pause = 100'000'000;  // Before the start, when everything is ready for it.
    bool wait = true;         // For the answers to other traders. False only to measure: the trades are not those of the tape then.
  };
  enum class Way : u8 { Enter, Swap, Less };  // Which message a line becomes.

  NasdaqPlayer(const TapeHead& head, std::span<const TapeLine> lines, Config config)
      : head_(head), lines_(lines), config_(config), number_(lines.size()), before_(lines.size()), order_(lines.size()), way_(lines.size()), post_(lines.size()), done_(lines.size()) {
    if (!config.machines || config.machines > 2 || !config.most) throw std::invalid_argument("a player needs one or two machines and room for one line");
    if (lines.empty() || lines.size() != head.lines || head.standing > head.lines || lines.size() >= UINT32_MAX) throw std::invalid_argument("the tape has a wrong number of lines");
    if (head.ticks != 100 && head.ticks != 10'000) throw std::invalid_argument("the tape counts prices in an unknown unit");
    scale_ = 10'000 / head.ticks;
    u64 unsaid = 0;
    std::string first;
    std::vector<Last> last(kStocks);
    std::vector<u32> account_of(kTraders, kNone);
    for (u32 i = 0; i < lines.size(); i++) {
      const TapeLine& l = lines[i];
      const auto wrong = [&](const char* what) { throw std::invalid_argument("line " + std::to_string(i + 1) + " of the tape " + what); };
      if (!l.trader || l.trader >= kTraders) wrong("has a trader that can not be");
      if (l.act > u8(Act::Replace) || l.side > 1) wrong("is not an order");
      if (!l.stock || l.stock >= kStocks) wrong("has a stock that can not be");
      if (i >= head.standing && (l.due < head.first || l.due > head.last || (i > head.standing && l.due < lines[i - 1].due))) wrong("is out of time");
      if (l.target > i || (l.target && lines[l.target - 1].trader != l.trader)) wrong("means an order that is not the trader's own, or comes later");
      if (const char* why = no_place(l)) {
        if (!unsaid++) first = "line " + std::to_string(i + 1) + " " + why;
        continue;
      }
      const Act act = Act(l.act);
      way_[i] = act < Act::Cancel ? Way::Enter : act == Act::Cancel || stays(l) ? Way::Less : Way::Swap;
      order_[i] = way_[i] == Way::Less ? order_[l.target - 1] : i;
      post_[i] = act == Act::PostOnly || (act == Act::Replace && post_[l.target - 1]);
      count_[size_t(way_[i])]++;

      if (account_of[l.trader] == kNone) account_of[l.trader] = u32(accounts_.size()), accounts_.emplace_back(l.trader);
      const u32 lane = account_of[l.trader] * kChannels + l.stock % kChannels;
      if (lanes_.size() < accounts_.size() * kChannels) lanes_.resize(accounts_.size() * kChannels);
      lanes_[lane].lines.push_back(i);
      number_[i] = u32(lanes_[lane].lines.size());
      Last& there = last[l.stock];
      if (there.trader != l.trader) there = {l.trader, i, there.line};
      else there.line = i;
      before_[i] = there.other;
    }
    if (unsaid) throw std::invalid_argument(std::to_string(unsaid) + " lines of this tape can not be said in OUCH. The first: " + first);
  }

  // ---- For whoever has the sockets. Accounts are counted from 0.
  size_t accounts() const { return accounts_.size(); }
  u16 trader(size_t a) const { return accounts_[a].trader; }
  bool wants_connection(size_t a, i64 now) const { return !finished() && !accounts_[a].open && now >= accounts_[a].open_at; }
  u32 opening(size_t a, i64 now) {  // A connection is being made. Returns to which machine.
    Account& x = accounts_[a];
    x.open = true, x.opened = x.heard = now, opened_++;
    x.client.connected(now);
    return x.machine;
  }
  void broken(size_t a, i64 now) { leave(accounts_[a], now); }
  bool still_open(size_t a) const { return accounts_[a].open; }  // False: close it.
  std::string_view output(size_t a) const { return accounts_[a].client.output(); }
  void took(size_t a, i64 now, size_t bytes) { accounts_[a].client.sent(now, bytes); }
  void heard(size_t a, i64 now, std::string_view bytes) {
    Account& x = accounts_[a];
    if (!x.open) return;
    const bool was_in = x.client.logged_in();
    x.client.receive(now, bytes, [&](u64 number, std::string_view m) {
      on_message(now, x.trader, number, m);
      told(x, now, m);
    });
    if (x.client.why() != soup::Closed::No) {
      if (x.client.why() == soup::Closed::OtherStart) throw std::runtime_error("the exchange does not have all messages that trader " + std::to_string(x.trader) + " has heard");
      if (x.client.why() == soup::Closed::SessionOver) throw std::runtime_error("the exchange ended the session before the tape was over");
      return leave(x, now);
    }
    if (!x.client.logged_in()) return;
    x.heard = now;
    if (!was_in) x.again = 0, x.query = 0;  // Everything without an answer goes once more.
  }
  // Often, and after everything that was heard.
  void tick(i64 now) {
    while (ready_ < lines_.size() && now >= not_before(ready_)) {
      on_ready(now, ready_);
      Lane& lane = lane_of(ready_);
      if (lane.due++ == lane.next) active_.push_back(u32(&lane - lanes_.data()));
      ready_++;
    }
    for (Account& x : accounts_) {
      if (!x.open) continue;
      x.client.tick(now);
      if (x.client.why() != soup::Closed::No || (now - x.heard >= config_.quiet && owes(x))) {
        leave(x, now);
        continue;
      }
      if (!x.client.logged_in()) continue;
      for (; x.again < x.sent.size(); x.again++, again_++) x.client.send(message(x.sent[x.again]));
    }
    std::erase_if(active_, [&](u32 n) { return play(lanes_[n], accounts_[n / kChannels], now); });
    for (Account& x : accounts_)
      if (x.client.logged_in() && !x.query && !x.over && (closing_ || (!x.sent.empty() && now - std::max(x.heard, x.said) >= config_.ask))) ask(x, now);
  }
  // When there is something to do next, if nothing is heard before.
  i64 alarm() const {
    i64 first = ready_ < lines_.size() ? not_before(ready_) : INT64_MAX;
    for (const Account& x : accounts_) {
      if (!x.open) first = std::min(first, x.open_at);
      else if (owes(x)) first = std::min({first, x.heard + config_.quiet, x.query || !x.client.logged_in() ? INT64_MAX : std::max(x.heard, x.said) + config_.ask});
    }
    return first;
  }

  // ---- What became of it.
  bool finished() const { return over_ == accounts_.size(); }  // Everything has its answer, and every message is here.
  bool owed() const { return answered_ < std::min<u64>(ready_, lines_.size()) || closing_; }
  i64 began_at() const { return start_; }
  i64 due(size_t line) const { return line < head_.standing ? 0 : start_ + (config_.speed ? (lines_[line].due - head_.first) * 1000 / i64(config_.speed) : 0); }
  u64 answered() const { return answered_; }
  u64 silent() const { return silent_; }    // Cancels that came too late, and so have no answer of their own.
  u64 queries() const { return queries_; }
  u64 waited() const { return waited_; }    // Lines that waited for the answer to another trader's.
  u64 opened() const { return opened_; }
  u64 again() const { return again_; }
  u64 count(Way w) const { return count_[size_t(w)]; }

 protected:
  virtual ~NasdaqPlayer() = default;
  virtual void on_ready(i64 /*now*/, size_t /*line*/) {}
  virtual void on_first_send(i64 /*now*/, size_t /*line*/) {}
  virtual void on_message(i64 /*now*/, u16 /*trader*/, u64 /*number*/, std::string_view) {}
  virtual void on_answer(i64 /*now*/, size_t /*line*/, bool /*silent*/) {}
  virtual void on_begin(i64 /*start*/) {}

 private:
  static constexpr u32 kChannels = 256, kNone = ~0u;
  struct Last {  // In one stock: whose line was last, which one, and the last one of anybody else.
    u16 trader = 0;
    u32 line = kNone, other = kNone;
  };
  struct Lane {
    std::vector<u32> lines;  // The one with number n is lines[n - 1].
    size_t next = 0, due = 0;  // Sent up to here, and due up to here.
    bool held = false;         // The next one waits for somebody else's answer.
  };
  struct Account {
    u16 trader;
    soup::Client client;
    bool open = false, over = false;
    u32 machine = 0;
    i64 opened = 0, open_at = 0, heard = 0, said = 0;
    std::deque<u32> sent;  // Not answered yet, in the order in which they went out first.
    size_t again = 0;      // Those from here on are still to be sent again.
    u8 query = 0;          // The channel of our question, or 0 if there is none.
    size_t covers = 0;     // So many of `sent` went out before it.
    bool last = false;     // It was asked when everything had its answer.
    explicit Account(u16 t) : trader(t), client(user_name(t), password(t)) {}
  };

  const char* no_place(const TapeLine& l) const {
    if (l.act < u8(Act::Cancel) || l.act == u8(Act::Replace)) {
      if (!l.qty || l.qty > ouch::kMaxShares) return "is for no shares, or for more than 999,999";
      if (l.act != u8(Act::Market) && (!l.price || l.price * scale_ >= kPrices)) return "has a price that is 0 or too high";
    }
    if (l.act < u8(Act::Cancel)) return nullptr;
    if (!l.target || lines_[l.target - 1].act == u8(Act::Cancel)) return "means no order";
    const TapeLine& old = lines_[l.target - 1];
    return old.stock != l.stock || old.side != l.side ? "names another stock or side than its order has" : nullptr;
  }
  bool stays(const TapeLine& l) const {
    const TapeLine& old = lines_[l.target - 1];
    return old.act != u8(Act::Market) && l.price == old.price && l.qty <= old.qty;
  }
  Lane& lane_of(size_t line) {
    const TapeLine& l = lines_[line];
    for (size_t a = 0;; a++)
      if (accounts_[a].trader == l.trader) return lanes_[a * kChannels + l.stock % kChannels];
  }
  // A day begins after the orders that wait at its start.
  i64 not_before(size_t line) const { return line < head_.standing || start_ ? due(line) : INT64_MAX; }
  bool owes(const Account& x) const { return !x.client.logged_in() || !x.sent.empty() || x.query; }

  std::string message(u32 i) const {
    const TapeLine& l = lines_[i];
    std::string out;
    const u8 channel = u8(l.stock % kChannels);
    const auto put = [&](auto& m) {
      if (channel) m.options.template set<ouch::Tag::UserRefIdx>(channel);
      if constexpr (requires { m.cl_ord_id; }) {
        m.cl_ord_id = ouch::ClOrdId(std::string_view(std::to_string(i + 1)));  // It comes back in the answer, for people.
        m.price = l.act == u8(Act::Market) ? ouch::kMarketPrice : u64(l.price) * scale_;
        m.time_in_force = l.act == u8(Act::Market) || l.act == u8(Act::Ioc) ? ouch::TimeInForce::Ioc : ouch::TimeInForce::Day;
        m.display = ouch::Display::Visible, m.inter_market_sweep = ouch::YesNo::No;
        if (post_[i]) m.options.template set<ouch::Tag::PostOnly>(ouch::PostOnly::Yes);
      }
      ouch::write(out, m);
    };
    if (way_[i] == Way::Less) {
      ouch::CancelOrder m{number_[order_[i]], l.act == u8(Act::Cancel) ? 0 : l.qty, {}};
      put(m);
    } else if (way_[i] == Way::Swap) {
      ouch::ReplaceOrder m;
      m.orig_user_ref_num = number_[order_[l.target - 1]], m.user_ref_num = number_[i], m.quantity = l.qty;
      put(m);
    } else {
      ouch::EnterOrder m;
      m.user_ref_num = number_[i], m.side = l.side ? ouch::Side::Sell : ouch::Side::Buy, m.quantity = l.qty, m.symbol = ouch::Symbol(std::string_view(stock_name(l.stock)));
      m.capacity = ouch::Capacity::Principal, m.cross_type = ouch::CrossType::Continuous;
      put(m);
    }
    return out;
  }
  // True if nothing of this lane is left that is due.
  bool play(Lane& lane, Account& x, i64 now) {
    for (; lane.next < lane.due; lane.next++) {
      const u32 i = lane.lines[lane.next];
      if (!x.client.logged_in() || x.sent.size() >= config_.most) return false;
      if (config_.wait && before_[i] != kNone && !done_[before_[i]]) {
        if (!lane.held) lane.held = true, waited_++;
        return false;
      }
      lane.held = false;
      on_first_send(now, i);
      x.client.send(message(i)), x.said = now;
      if (x.sent.empty()) x.heard = now;  // From now on it owes us something.
      x.sent.push_back(i), x.again++;
    }
    return true;
  }
  void ask(Account& x, i64 now) {
    x.query = u8(queries_++ % 255 + 1), x.covers = x.sent.size(), x.last = closing_, x.said = now;
    if (x.sent.empty()) x.heard = now;
    ouch::AccountQueryRequest q;
    q.options.set<ouch::Tag::UserRefIdx>(x.query);
    std::string out;
    ouch::write(out, q), x.client.send(out);
  }
  void leave(Account& x, i64 now) {
    x.client.lost();
    x.open = false, x.query = 0;
    x.machine = (x.machine + 1) % config_.machines;
    x.open_at = std::max(now, x.opened + config_.retry);
  }

  // ---- The answers.
  void told(Account& x, i64 now, std::string_view bytes) {
    ouch::Outbound m;
    if (ouch::read(bytes, m) != ouch::Read::Ok) throw std::runtime_error("trader " + std::to_string(x.trader) + " got something that is not a message of OUCH");
    std::visit([&]<class M>(const M& a) {
      if constexpr (std::is_same_v<M, ouch::Accepted> || std::is_same_v<M, ouch::Rejected> || std::is_same_v<M, ouch::Replaced>) {
        settle(x, now, line_of(x, a, a.user_ref_num));
      } else if constexpr (std::is_same_v<M, ouch::Canceled>) {
        if (a.reason != ouch::CancelReason::UserRequested) return;  // Nobody asked for it.
        const u32 order = line_of(x, a, a.user_ref_num);
        for (const u32 i : x.sent)
          if (way_[i] == Way::Less && order_[i] == order) return settle(x, now, i);
        throw std::runtime_error("trader " + std::to_string(x.trader) + " was told of a cancel that nobody asked for, of line " + std::to_string(order + 1));
      } else if constexpr (std::is_same_v<M, ouch::AccountQueryResponse>) {
        if (!x.query || a.options.template value<ouch::Tag::UserRefIdx>() != x.query) return;  // Of a connection that is gone.
        x.query = 0;
        for (size_t n = std::exchange(x.covers, 0); n--;) pass(x, now);
        if (x.last && !std::exchange(x.over, true)) over_++;
      }
    }, m);
    if (!start_ && answered_ == head_.standing) start_ = now + config_.pause, on_begin(start_);
    if (answered_ == lines_.size()) closing_ = true;  // Everybody asks once more, and then has heard everything before that.
  }
  template <class M>
  u32 line_of(const Account& x, const M& m, u32 number) const {
    const Lane& lane = lanes_[size_t(&x - accounts_.data()) * kChannels + m.options.template value<ouch::Tag::UserRefIdx>()];
    if (!number || number > lane.next) throw std::runtime_error("trader " + std::to_string(x.trader) + " got an answer to an order that was never sent");
    return lane.lines[number - 1];
  }
  // This line has its answer. So whatever went out before it was read before it.
  void settle(Account& x, i64 now, u32 line) {
    while (!x.sent.empty() && x.sent.front() != line) pass(x, now);
    if (x.sent.empty()) throw std::runtime_error("line " + std::to_string(line + 1) + " was answered twice");
    finish(x, now, false);
  }
  void pass(Account& x, i64 now) {
    if (way_[x.sent.front()] == Way::Enter) throw std::runtime_error("line " + std::to_string(x.sent.front() + 1) + " has no answer, and a later one of the same account has");
    silent_++, finish(x, now, true);
  }
  void finish(Account& x, i64 now, bool silent) {
    const u32 line = x.sent.front();
    x.sent.pop_front();
    if (x.again) x.again--;
    if (x.covers) x.covers--;
    done_[line] = true, answered_++;
    on_answer(now, line, silent);
  }

  const TapeHead head_;
  const std::span<const TapeLine> lines_;
  const Config config_;
  u32 scale_ = 1;  // Prices in OUCH are in ten-thousandths of a dollar.
  std::vector<u32> number_;  // Of each line, in its lane.
  std::vector<u32> before_;  // The line of another trader that has to be answered first, or kNone.
  std::vector<u32> order_;   // The line whose number the order has. A reduction does not give it a new one.
  std::vector<Way> way_;
  std::vector<u8> post_, done_;
  std::vector<Lane> lanes_;  // kChannels for each account.
  std::vector<u32> active_;  // Those with a line that is due and not sent.
  std::vector<Account> accounts_;
  std::array<u64, 3> count_{};
  size_t ready_ = 0;  // Lines that are due.
  size_t over_ = 0;   // Accounts that have heard everything.
  bool closing_ = false;
  i64 start_ = 0;
  u64 answered_ = 0, silent_ = 0, queries_ = 0, waited_ = 0, opened_ = 0, again_ = 0;
};
}  // namespace flux::day
