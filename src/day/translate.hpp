// Turns Nasdaq's messages into orders for our exchange, and compares what our matching
// core does with them to what Nasdaq did.
//
// Nasdaq tells what happened, not what was asked. So the order that came in is made
// up from the answer: an execution names a waiting order and some shares, and we send
// an order to trade that many at that price, now or not at all. It names nobody. Our
// core has to find the same waiting order by itself, by price and then by age.
//
// That shows: given an order's size and limit, we pick the waiting orders that Nasdaq
// picked. It does not show that the trade had to happen, as the size and the limit come
// from the answer.
//
// Every execution of a visible order in a stock that trades is judged. If the order was
// not first in line, by price and then by age, it counts as different. It is not left out
// because it does not fit the rule: the rest would then be perfect and worth nothing.
// We only take its shares off that order, as our core would trade with another one, and
// the two books would never be the same again. So a result always has two halves: how
// often Nasdaq took the first in line, and whether our core did so in those cases. One
// that was first and that we had to hold back counts as different too, in the second half.
//
// Every message ends in exactly one box. All boxes together are all messages.
#pragma once
#include <algorithm>
#include <functional>
#include <map>
#include <memory>

#include "../match.hpp"
#include "../nasdaq/itch.hpp"
#include "nasdaq_book.hpp"
#include "tape_file.hpp"

namespace flux::day {
inline constexpr u32 kTicks = 10'000;  // For one dollar. Nasdaq's own unit, so parts of a cent need no rounding.

enum Box : u8 {
  Same, SameParts, SameOther, Different,              // Judged.
  Hidden, InCross, CrossTotal, Broken, WhileHalted, FarTrade,  // Traded, but not comparable.
  Moved, MovedParts, MovedWrong, HeldHalt, HeldCrossed, Far,   // The book changed, and nobody traded.
  Halts, Notices,
  kBoxes
};
inline constexpr std::array<const char*, kBoxes> kBoxName{
    "same orders, same shares",
    "the same, at a price with parts of a cent",
    "the same, but Nasdaq's price was not the one shown",
    "DIFFERENT",
    "with a hidden order",
    "of a waiting order, in a cross",
    "sum of a cross",
    "a trade was broken afterwards",
    "in a stock that was halted",
    "of an order whose price is out of our range",
    "our book did the same",
    "the same, at a price with parts of a cent",
    "OUR BOOK DID NOT",
    "held back: the stock was halted",
    "held back: bids met asks",
    "set aside: the price is out of our range",
    "halts, and trading again",
    "other notices"};

// Why an order that was not first in line may have traded. The file itself says so in
// two cases, and they are different all the same: our exchange has neither rule.
//  - ShownLate. Nasdaq numbers orders when it gets them. This one has a lower number
//    than all that were before it, so it was in the house earlier and shown later.
//  - BetterHidden. It traded at a better price than anybody showed, so that is where it stood.
enum Cause : u8 { None, BetterPrice, Older, ShownLate, BetterHidden, Crossed, Ours, kCauses };
inline constexpr std::array<const char*, kCauses> kCauseName{
    "",
    "another order had a better price",
    "an older order waited at the same price",
    "an older one waited there, but this one has a lower number than all before it",
    "others were first, but this one's real price was better than it showed",
    "it was first, but bids met asks, so our exchange did not have it yet",
    "NASDAQ KEPT THE RULE AND OUR CORE DID NOT"};

struct Difference {
  u64 message, order, born;  // Which message, the order that traded, and the message that made it.
  u64 first, first_born;     // The order that our rule wants, and the message that made it.
  i64 t;
  u32 price, shares, first_price;
  u32 traded_at;             // Nasdaq's price for the trade.
  u32 ahead;                 // Waiting orders that were before it.
  u32 ahead_lower;           // How many of those have a lower number than it.
  u16 stock;
  u8 side;
  char type;
  Cause cause;
};

class Translator {
 public:
  struct Stock {
    std::string name;
    char state = 'H';     // As in Nasdaq's message. Until it says otherwise nothing trades.
    bool stopped = false; // An operational halt of this market.
    bool held = true;     // New orders wait here and are not sent.
    bool chosen = false;
    u64 messages = 0, same = 0, different = 0, halts = 0;
    bool may_trade() const { return state == 'T' && !stopped; }
  };
 private:
  struct Took {  // One execution in the order that is being put together. All were first in line.
    Difference about;
    Box if_same;
  };

  NasdaqBook book_;
  std::vector<Stock> stock_ = std::vector<Stock>(65536);
  std::map<std::string, u16, std::less<>> numbers_;  // Of the stocks, by name.
  std::unique_ptr<Matcher> core_ = std::make_unique<Matcher>();
  std::vector<Event> said_;
  TapeWriter* tape_;
  u64 messages_ = 0;
  i64 t_ = 0, due_ = 0;
  u32 lines_ = 0, taker_ = 0;
  bool playing_ = false;
  std::vector<Took> taking_;
  std::vector<TapeTrade> want_;
  u64 want_shares_ = 0;
  i64 taking_due_ = 0;
  std::array<std::array<u64, 256>, kBoxes> count_{};  // Of messages, by box and letter.
  std::array<u64, kCauses> causes_{};

 public:
  std::function<bool(u16 locate, std::string_view name)> choose = [](u16, std::string_view) { return true; };
  std::function<void(const Difference&)> different = [](const Difference&) {};
  u64 sent_later = 0;           // Orders that were held back at first.
  u64 not_done = 0;             // Shares of an execution out of line that our core did not take off as told.
  u8 makers = 200, takers = 40;  // Two sorts of trader, so nobody ever meets their own order. At least 1 of each.

  explicit Translator(TapeWriter* tape = nullptr) : tape_(tape) {}

  // From here on our exchange gets orders. It starts with those that wait now.
  void start() {
    playing_ = true;
    due_ = 0;
    for (u32 s = 1; s < stock_.size(); s++)
      if (stock_[s].chosen && !stock_[s].held) send_waiting(u16(s));
    due_ = t_;
  }
  // The same day goes on, on a new tape and an exchange that begins empty. It gets first what waited at ours at
  // this moment, so that it stands where the other one stopped. In a halted stock too: those orders were sent.
  void go_on(TapeWriter* tape) {
    flush();
    core_ = std::make_unique<Matcher>(), tape_ = tape, lines_ = 0, due_ = 0;
    for (u32 s = 1; s < stock_.size(); s++)
      for (u8 side : {u8(0), u8(1)})
        for (auto& [price, level] : book_.side(u16(s), side))
          for (u32 i = level.first; i; i = book_[i].after)
            if (book_[i].line && !post(i)) throw std::runtime_error("an order that waited can not wait in the next part");
    due_ = t_;
  }
  // To be called at the end, and before anything is looked at.
  void flush() {
    if (!taking_.empty()) judge();
  }

  void take(std::string_view m) {
    messages_++;
    if (m.size() < sizeof(itch::Head)) broken("is too short");
    if (m[0] != 'E' && m[0] != 'C') flush();
    if (!itch::read(m, [&](const auto& x) {
          about_one_stock(x);
          t_ = i64(u64(x.head.time));
          due_ = std::max(due_, t_);  // A tape's times never go back.
          stock_[x.head.locate].messages++;
          on(x);
        }))
      broken("is of no known type, or has the wrong length");
  }

  // Where our book and Nasdaq's are not the same, order by order. Empty if nowhere.
  std::string compare() {
    flush();
    for (u32 s = 1; s < stock_.size(); s++) {
      if (!stock_[s].chosen) continue;
      std::vector<std::array<u64, 5>> ours, theirs;
      core_->each_order(u16(s), [&](u8 side, u32 price, u16 trader, u64 id, u32 open, u32) { ours.push_back({side, price, trader, id, open}); });
      for (u8 side : {u8(0), u8(1)})
        for (auto& [price, level] : book_.side(u16(s), side))
          for (u32 i = level.first; i; i = book_[i].after)
            if (const auto& o = book_[i]; o.line || (!stock_[s].held && in_range(price))) theirs.push_back({side, price, o.trader, o.line, o.open});
      if (ours != theirs) return stock_[s].name + ": our book has " + std::to_string(ours.size()) + " orders and Nasdaq's " + std::to_string(theirs.size()) + ", or they are not the same ones";
    }
    return "";
  }

  u64 messages() const { return messages_; }
  u64 count(Box b) const {
    u64 n = 0;
    for (u64 x : count_[b]) n += x;
    return n;
  }
  u64 count(Box b, char type) const { return count_[b][u8(type)]; }
  u64 count(Cause c) const { return causes_[c]; }
  i64 time() const { return t_; }
  u32 lines() const { return lines_; }
  size_t waiting() const { return book_.size(); }
  size_t resting() const { return core_->resting(); }
  Matcher& core() { return *core_; }  // A test spoils it, to see if anybody notices.
  const std::string& name(u16 stock) const { return stock_[stock].name; }
  const std::vector<Stock>& stocks() const { return stock_; }  // By Nasdaq's number for them.

 private:
  [[noreturn]] void broken(const std::string& why) const { throw std::runtime_error("message " + std::to_string(messages_) + " " + why); }
  void put(Box b, char type) { count_[b][u8(type)] += playing_; }
  static bool in_range(u32 price) { return price && price < kPrices; }
  static bool parts(u32 price) { return price % (kTicks / 100); }
  // Number and name must belong together, or an order gets into the book of another stock.
  template <class T>
  void about_one_stock(const T& m) const {
    const u16 n = u16(m.head.locate);
    if (T::kType == 'R' || (!n && itch::one_of(T::kType, "SVWK"))) return;  // K names a stock and may leave out its number.
    if (!n || stock_[n].name.empty()) broken("is about a stock that is not in the directory");
    if constexpr (requires { m.stock; })
      if (m.stock.text() != stock_[n].name) broken("has the number of " + stock_[n].name + " and the name of another stock");
  }
  // An order about a stock that nobody asked for is not in the book.
  bool chosen(const itch::Head& h) const { return stock_[h.locate].chosen; }
  u32 need(u64 ref, const itch::Head& h) const {
    const u32 i = book_.find(ref);
    if (!i || book_[i].stock != h.locate) broken("is about an order that is not in the book");
    return i;
  }

  // One line for our exchange, and its answer.
  const std::vector<Event>& send(const TapeLine& l, const std::vector<TapeTrade>& want = {}) {
    if (++lines_ == ~0u) throw std::runtime_error("more lines than a tape can name");
    said_.clear();
    core_->apply({l.due, lines_, l.target, 0, l.price, l.qty, l.trader, Act(l.act), l.side, l.stock, kCommandMagic}, said_);
    if (tape_) tape_->line(l, want);
    return said_;
  }
  TapeLine line(const NasdaqBook::Order& o, Act act, u32 target = 0, u32 price = 0, u32 qty = 0) const {
    return {due_, target, price, qty, 0, 0, o.stock, o.trader, u8(act), o.side};
  }

  // The next three do one thing to an order at our exchange, and are true if it did
  // what Nasdaq did.
  bool post(u32 i) {
    auto& o = book_[i];
    const Event& e = send(line(o, Act::PostOnly, 0, o.price, o.open))[0];
    if (e.what != What::Accepted) return o.line = 0, false;
    o.line = lines_, o.filled = 0;
    return true;
  }
  bool cancel(u32 i) {
    auto& o = book_[i];
    if (!o.line) return true;
    const Event& e = send(line(o, Act::Cancel, std::exchange(o.line, 0)))[0];
    return e.what == What::Canceled && e.qty == o.open;
  }
  // Fewer shares wait, and the order keeps its place. Our quantity counts what already traded.
  bool shrink(u32 i, u32 less) {
    auto& o = book_[i];
    if (!o.line) return true;
    if (less == o.open) return cancel(i);
    const Event& e = send(line(o, Act::Replace, o.line, o.price, o.filled + o.open - less))[0];
    if (e.what != What::Replaced || e.open != o.open - less) return false;
    o.line = lines_;
    return true;
  }

  // New orders are held back while a stock does not trade, as bids and asks may meet
  // then, and our exchange has no auction: it would trade them.
  void send_waiting(u16 stock) {
    for (u8 side : {u8(0), u8(1)})
      for (auto& [price, level] : book_.side(stock, side))
        for (u32 i = level.first; i; i = book_[i].after)
          if (!book_[i].line && in_range(price)) post(i);
  }
  void settle(u16 locate) {
    Stock& s = stock_[locate];
    if (!s.may_trade()) return void(s.held = true);
    if (!s.held || book_.crossed(locate)) return;
    s.held = false;
    if (!playing_) return;
    const u32 before = lines_;
    send_waiting(locate);
    sent_later += lines_ - before;
  }

  // `old`: what it was before Nasdaq replaced it.
  void add(char type, NasdaqBook::Order o, const NasdaqBook::Order* old = nullptr) {
    if (!o.open) broken("is an order for no shares");
    if (book_.find(o.ref)) broken("gives a new order a number that is in use");
    Stock& s = stock_[o.stock];
    if (book_.meets(o.stock, o.side, o.price)) s.held = true;
    const u32 i = book_.add(o);
    if (!playing_) return;
    const bool far = !in_range(o.price);
    if (far || s.held) return put(!cancel(i, old) ? MovedWrong : far ? Far : s.may_trade() ? HeldCrossed : HeldHalt, type);
    const bool ok = old && old->line ? move(i, *old) : post(i);
    put(!ok ? MovedWrong : parts(o.price) ? MovedParts : Moved, type);
  }
  // The order's old self is still at our exchange, and its new one may not go there.
  bool cancel(u32 i, const NasdaqBook::Order* old) {
    book_[i].line = 0;
    return !old || !old->line || send(line(*old, Act::Cancel, old->line))[0].what == What::Canceled;
  }
  // A Nasdaq replace always loses its place. Ours keeps it if the price stays and the
  // size does not grow, so then it has to be two lines.
  bool move(u32 i, const NasdaqBook::Order& old) {
    auto& o = book_[i];
    if (o.price == old.price && o.open <= old.open) return cancel(i, &old) && post(i);
    const Event& e = send(line(o, Act::Replace, old.line, o.price, o.filled + o.open))[0];
    if (e.what != What::Replaced || e.open != o.open) return cancel(i, &old), false;
    o.line = lines_;
    return true;
  }

  void fewer(char type, u32 i, u32 shares, Box box, bool all) {
    const NasdaqBook::Order o = book_[i];
    if (shares > o.open) broken("takes more shares than the order has");
    if (!all && !shares) broken("takes no shares");
    const bool ok = !playing_ || shrink(i, shares);
    take_off(i, shares);
    put(ok ? box : MovedWrong, type);
    if (stock_[o.stock].held) settle(o.stock);
  }
  Box box_of(const NasdaqBook::Order& o) const {
    if (!in_range(o.price)) return Far;
    if (!o.line) return stock_[o.stock].may_trade() ? HeldCrossed : HeldHalt;
    return parts(o.price) ? MovedParts : Moved;
  }

  // A waiting order traded, perhaps at a price that it did not show.
  void executed(char type, u32 i, u32 shares, u32 traded_at) {
    auto& o = book_[i];
    if (!shares || shares > o.open) broken("trades no shares, or more than the order has");
    if (!playing_ || !stock_[o.stock].may_trade() || !in_range(o.price)) {
      flush();
      return fewer(type, i, shares, in_range(o.price) ? WhileHalted : FarTrade, false);
    }
    const bool other = traded_at != o.price;
    const auto& side = book_.side(o.stock, o.side);
    const u32 best = book_.best(o.stock, o.side), front = side.at(best).first;
    Cause cause = i != front ? o.price == best ? Older : BetterPrice : o.line ? None : stock_[o.stock].held ? Crossed : Ours;
    Difference d{messages_, o.ref, o.born, book_[front].ref, book_[front].born, t_, o.price, shares, best, traded_at, 0, 0, o.stock, o.side, type, cause};
    if (cause != None) {
      for (auto& [price, level] : side)
        if (o.side ? price < o.price : price > o.price)
          for (u32 b = level.first; b; b = book_[b].after) d.ahead++, d.ahead_lower += book_[b].ref < o.ref;
      for (u32 b = o.before; b; b = book_[b].before) d.ahead++, d.ahead_lower += book_[b].ref < o.ref;
      if (cause == Older && !d.ahead_lower) d.cause = cause = ShownLate;
      if (i != front && (o.side ? traded_at < best : traded_at > best)) d.cause = cause = BetterHidden;
    }
    if (cause != None) {
      flush();
      not_done += !shrink(i, shares);  // Our core is wrong too. That does not make Nasdaq right.
      take_off(i, shares);
      differ(d);
    } else {
      // Executions in a row with one time are one order that came in, as far as anybody
      // can tell. If that is wrong it changes nothing: three orders for 100 trade with
      // the same waiting orders as one for 300. Only the same waiting order twice has to
      // be two: one order trades with it once, and for all its shares.
      if (!taking_.empty()) {
        const Difference& last = taking_.back().about;
        if (last.order == d.order || last.stock != d.stock || last.side != d.side || last.t != t_ || taking_.size() == kMaxTrades || want_shares_ + shares > kMaxQty) flush();
      }
      if (taking_.empty()) taking_due_ = due_;
      taking_.push_back({d, other ? SameOther : parts(o.price) ? SameParts : Same});
      want_.push_back({o.line, shares}), want_shares_ += shares;
      o.filled += shares;
      take_off(i, shares);
    }
    if (stock_[d.stock].held) flush(), settle(d.stock);
  }
  void take_off(u32 i, u32 shares) {
    if (shares == book_[i].open) book_.remove(i);
    else book_[i].open -= shares;
  }
  void differ(const Difference& d) {
    put(Different, d.type);
    causes_[d.cause]++;
    stock_[d.stock].different++;
    different(d);
  }

  // Sends the order that was put together, and looks at whom it traded with.
  void judge() {
    const Difference& last = taking_.back().about;
    TapeLine l{taking_due_, 0, last.price, 0, 0, 0, last.stock, u16(makers + 1 + taker_++ % takers), u8(Act::Ioc), u8(last.side ^ 1)};
    l.qty = u32(want_shares_);
    size_t right = 0, trades = 0;
    for (const Event& e : send(l, want_)) {
      if (e.what != What::Traded || !e.maker) continue;
      if (right == trades && right < want_.size() && e.order == want_[right].line && e.qty == want_[right].qty) right++;
      trades++;
    }
    for (size_t k = 0; k < taking_.size(); k++) {
      auto& [d, if_same] = taking_[k];
      if (k < right) put(if_same, d.type), stock_[d.stock].same++;
      else d.cause = Ours, differ(d);
    }
    taking_.clear(), want_.clear(), want_shares_ = 0;
  }

  void on(const itch::StockDirectory& m) {
    const u16 n = u16(m.head.locate);
    Stock& s = stock_[n];
    const std::string name(m.stock.text());
    if (!n || name.empty()) broken("puts no stock in the directory");
    if (!s.name.empty() && s.name != name) broken("gives the number of " + s.name + " to another stock");
    if (numbers_.try_emplace(name, n).first->second != n) broken("gives " + name + " a second number");
    s.name = name;
    s.chosen = choose(n, name);
    if (s.chosen && n >= kStocks) broken("gives " + name + " a higher number than our exchange has");
    put(Notices, 'R');
  }
  void on(const itch::TradingAction& m) {
    if (!chosen(m.head)) return;
    Stock& s = stock_[m.head.locate];
    s.halts += s.state == 'T' && m.state != 'T';
    s.state = m.state;
    put(Halts, 'H');
    settle(u16(m.head.locate));
  }
  void on(const itch::OperationalHalt& m) {
    if (!chosen(m.head)) return;
    if (m.market == 'Q') stock_[m.head.locate].stopped = m.action == 'H';
    put(Halts, 'h');
    settle(u16(m.head.locate));
  }
  template <class T>
  void add_new(const T& m) {
    if (!chosen(m.head)) return;
    if (m.side != 'B' && m.side != 'S') broken("is neither to buy nor to sell");
    add(T::kType, {m.order, messages_, u32(m.price), u32(m.shares), 0, 0, 0, 0, 0, u16(m.head.locate), m.side == 'S', u8(1 + m.order % makers)});
  }
  void on(const itch::AddOrder& m) { add_new(m); }
  void on(const itch::AddOrderNamed& m) { add_new(m); }
  void on(const itch::Replaced& m) {
    if (!chosen(m.head)) return;
    const u32 i = need(m.order, m.head);
    const NasdaqBook::Order old = book_[i];
    NasdaqBook::Order now = old;
    now.ref = m.new_order, now.born = messages_, now.price = u32(m.price), now.open = u32(m.shares);
    book_.remove(i);
    add('U', now, &old);
    if (stock_[old.stock].held) settle(old.stock);
  }
  void on(const itch::Cancelled& m) {
    if (!chosen(m.head)) return;
    const u32 i = need(m.order, m.head);
    fewer('X', i, u32(m.shares), box_of(book_[i]), false);
  }
  void on(const itch::Deleted& m) {
    if (!chosen(m.head)) return;
    const u32 i = need(m.order, m.head);
    fewer('D', i, book_[i].open, box_of(book_[i]), true);
  }
  void on(const itch::Executed& m) {
    if (!chosen(m.head)) return flush();
    const u32 i = need(m.order, m.head);
    executed('E', i, u32(m.shares), book_[i].price);
  }
  void on(const itch::ExecutedAtPrice& m) {
    if (!chosen(m.head)) return flush();
    const u32 i = need(m.order, m.head);
    if (!itch::one_of(m.printable, "YN")) broken("does not say if it was in a cross");
    if (m.printable == 'Y') return executed('C', i, u32(m.shares), u32(m.price));
    flush();
    fewer('C', i, u32(m.shares), InCross, false);
  }
  void on(const itch::HiddenTrade& m) { counted(m, Hidden); }
  void on(const itch::CrossTrade& m) { counted(m, CrossTotal); }
  void on(const itch::BrokenTrade& m) { counted(m, Broken); }
  template <class T>
  void counted(const T& m, Box b) {
    if (chosen(m.head)) put(b, T::kType);
  }
  template <class T>  // The rest changes no book.
  void on(const T& m) {
    if (!m.head.locate || chosen(m.head)) put(Notices, T::kType);
  }
};
}  // namespace flux::day
