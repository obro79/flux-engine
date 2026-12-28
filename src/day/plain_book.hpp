// The judge's own books: the rules of the exchange, written down once more.
//
// It shares no line with match.hpp, on purpose: what is wrong there must not be wrong
// here too. So it is slow and plain. A price is a key in a std::map, and those who
// wait at one price are a std::list, oldest first.
//
// The rules:
//   - The best price trades first, and at one price the oldest order. The price is that of the
//     order that waited.
//   - Nobody trades with their own order. The newer one gives way: what is left of it is canceled.
//   - One command trades with at most 1,000 waiting orders. The rest is canceled.
//   - Limit: what is left waits. Only-wait: refused if it would trade at once. Market and
//     trade-now: what is left is canceled.
//   - Replace: the new quantity counts what already traded. The place in line is kept if the price
//     stays and what is left does not grow. An only-wait order stays one.
//   - A cancel or a replace that names another stock than the order has does nothing, and the answer
//     names the right one.
//
// Each order also carries the line of the tape that gave it its present name, because
// that is the only name which is the same in every run.
#pragma once
#include <algorithm>
#include <cstdint>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

namespace flux::day {
enum Act : std::uint8_t { Limit, Market, TradeNow, OnlyWait, Cancel, Replace, Login, Begin };
enum What : std::uint8_t { Accepted, Traded, Canceled, Replaced, Rejected, Level, Welcome, Refused };
enum Why : std::uint8_t { None, Asked, NoMoreToTrade, OwnOrder, AlreadyFilled, BadPrice, BadQty, BadCommand, UnknownOrder, WouldTrade, BookFull,
                          AlreadyDone, NumberGap, NotLoggedIn, UnknownReport, TooManyTrades, TakenOver, UnknownStock, OtherStock };

// What a logged command means depends on these too.
struct Limits {
  std::uint32_t prices = 1u << 30;  // Prices run from 1 to one less than this.
  std::uint32_t orders = 1u << 22;  // Waiting at once, in all stocks together.
  std::uint16_t stocks = 1u << 14;  // Stocks run from 1 to one less than this.
};
inline constexpr std::uint32_t kMostQty = 1'000'000'000, kMostTrades = 1000;

struct Ask {  // One command.
  std::uint64_t id, target;
  std::uint32_t price, qty;
  std::uint16_t trader, stock;
  std::uint8_t act, side;
  std::uint32_t line = 0;
};
struct Said {  // One thing that happened. Level: `qty` and `open` are the shares and the orders that wait there now.
  std::uint64_t order, request, qty;
  std::uint32_t price, open;
  std::uint16_t trader, stock;
  std::uint8_t what, why, side, maker;
  std::uint32_t line;  // Of the order this is about.
};
struct Order {
  std::uint64_t id;
  std::uint32_t price, open, filled, line;
  std::uint16_t trader, stock;
  std::uint8_t side;
  bool only_wait;
};

class PlainBook {
 protected:  // plain_ouch.hpp has the rules of OUCH, on the same books.
  struct Line {
    std::uint64_t qty = 0;
    std::list<Order> orders;
  };
  using Side = std::map<std::uint32_t, Line>;
  struct Stock {
    Side side[2];
  };
  using Place = std::list<Order>::iterator;

  Limits limits_;
  std::vector<Stock> stocks_;
  std::unordered_map<std::uint64_t, Place> find_;
  std::vector<std::uint32_t> waiting_ = std::vector<std::uint32_t>(65536);
  std::vector<Said>* out_ = nullptr;

  static std::uint64_t name(std::uint16_t trader, std::uint64_t id) { return std::uint64_t(trader) << 48 | id; }
  void say(What what, Why why, const Order& o, std::uint64_t request, std::uint64_t qty, std::uint32_t price, bool maker = false) {
    out_->push_back({o.id, request, qty, price, o.open, o.trader, o.stock, what, why, o.side, maker, o.line});
  }
  void refuse(const Ask& a, Why why) { refuse(a, why, a.stock); }
  void refuse(const Ask& a, Why why, std::uint16_t stock) {
    out_->push_back({a.target, a.id, a.qty, a.price, 0, a.trader, stock, Rejected, why, std::uint8_t(a.side % 2), 0, a.line});
  }
  void say_level(std::uint16_t stock, std::uint8_t side, std::uint32_t price, const Line& l) {
    out_->push_back({0, 0, l.qty, price, std::uint32_t(l.orders.size()), 0, stock, Level, None, side, 0, 0});
  }
  // The best price on the other side, if this limit allows it. Otherwise the end.
  Side::iterator facing(const Order& o, std::uint32_t limit) {
    Side& there = stocks_[o.stock].side[1 - o.side];
    if (there.empty()) return there.end();
    auto best = o.side ? std::prev(there.end()) : there.begin();
    return (o.side ? best->first >= limit : best->first <= limit) ? best : there.end();
  }
  void wait(const Order& o) {
    Line& l = stocks_[o.stock].side[o.side][o.price];
    l.orders.push_back(o);
    l.qty += o.open;
    find_[name(o.trader, o.id)] = std::prev(l.orders.end());
    waiting_[o.trader]++;
    say_level(o.stock, o.side, o.price, l);
  }
  // Takes a waiting order out of the line. The caller says what became of it, and then the level.
  Order take_out(Place at) {
    const Order o = *at;
    Line& l = stocks_[o.stock].side[o.side].at(o.price);
    l.qty -= o.open;
    l.orders.erase(at);
    find_.erase(name(o.trader, o.id));
    waiting_[o.trader]--;
    return o;
  }
  void after_leaving(const Order& o) {
    Side& side = stocks_[o.stock].side[o.side];
    auto l = side.find(o.price);
    say_level(o.stock, o.side, o.price, l->second);
    if (l->second.orders.empty()) side.erase(l);
  }
  void trade(Order& in, std::uint32_t limit, bool waits) {
    Why stop = None;
    std::uint32_t trades = 0;
    Side& there = stocks_[in.stock].side[1 - in.side];
    for (auto best = facing(in, limit); in.open && !stop && best != there.end(); best = facing(in, limit)) {
      Line& l = best->second;
      const std::uint32_t price = best->first, before = trades;
      while (in.open && !l.orders.empty()) {
        Order& first = l.orders.front();
        if (first.trader == in.trader) stop = OwnOrder;
        else if (trades == kMostTrades) stop = TooManyTrades;
        if (stop) break;
        trades++;
        const std::uint32_t n = std::min(in.open, first.open);
        in.open -= n, in.filled += n;
        first.open -= n, first.filled += n;
        l.qty -= n;
        say(Traded, None, first, 0, n, price, true);
        say(Traded, None, in, 0, n, price);
        if (!first.open) take_out(l.orders.begin());
      }
      if (trades > before) say_level(in.stock, std::uint8_t(1 - in.side), price, l);
      if (l.orders.empty()) there.erase(best);
    }
    if (!in.open) return;
    if (waits && !stop) return wait(in);
    const std::uint32_t left = in.open;
    in.open = 0;
    say(Canceled, stop ? stop : NoMoreToTrade, in, 0, left, in.price);
  }
  Why look_at(std::uint32_t price, std::uint32_t qty) const {
    return price == 0 || price >= limits_.prices ? BadPrice : qty == 0 || qty > kMostQty ? BadQty : None;
  }
  void enter(const Ask& a) {
    const bool market = a.act == Market, waits = a.act == Limit || a.act == OnlyWait;
    if (a.side > 1) return refuse(a, BadCommand);
    if (Why bad = look_at(market ? 1 : a.price, a.qty)) return refuse(a, bad);
    if (waits && find_.size() >= limits_.orders) return refuse(a, BookFull);
    Order in{a.id, market ? 0 : a.price, a.qty, 0, a.line, a.trader, a.stock, a.side, a.act == OnlyWait};
    if (a.act == OnlyWait && facing(in, a.price) != stocks_[a.stock].side[1 - a.side].end()) return refuse(a, WouldTrade);
    say(Accepted, None, in, a.id, a.qty, in.price);
    trade(in, !market ? a.price : a.side ? 1 : limits_.prices - 1, waits);
  }
  void end(Place at, const Ask& a, Why why) {
    Order o = take_out(at);
    const std::uint32_t left = o.open;
    o.open = 0;
    say(Canceled, why, o, a.id, left, o.price);
    after_leaving(o);
  }
  void replace(Place at, const Ask& a) {
    if (Why bad = look_at(a.price, a.qty)) return refuse(a, bad);
    Order& old = *at;
    if (a.qty <= old.filled) return end(at, a, AlreadyFilled);
    const std::uint32_t left = a.qty - old.filled;
    const bool stays = a.price == old.price && left <= old.open;
    if (!stays && old.only_wait && facing(old, a.price) != stocks_[old.stock].side[1 - old.side].end()) return refuse(a, WouldTrade);
    Order now = old;
    now.price = a.price, now.open = left, now.line = a.line;
    say(Replaced, None, now, a.id, a.qty, a.price);  // Under its old name. From here on it has the new one.
    now.id = a.id;
    if (!stays) {
      after_leaving(take_out(at));
      return trade(now, a.price, true);
    }
    find_.erase(name(old.trader, old.id));
    find_[name(now.trader, now.id)] = at;
    const std::uint32_t less = old.open - left;
    old = now;
    if (!less) return;
    Line& l = stocks_[now.stock].side[now.side].at(now.price);
    l.qty -= less;
    say_level(now.stock, now.side, now.price, l);
  }

 public:
  explicit PlainBook(Limits limits = {}) : limits_(limits), stocks_(limits.stocks) {}

  // Adds what this command does to `out`, in order.
  void apply(const Ask& a, std::vector<Said>& out) {
    out_ = &out;
    if (a.act > Replace) return refuse(a, BadCommand);
    if (a.stock == 0 || a.stock >= limits_.stocks) return refuse(a, UnknownStock);
    if (a.act < Cancel) return enter(a);
    const auto at = a.target >> 48 ? find_.end() : find_.find(name(a.trader, a.target));
    if (at == find_.end()) return refuse(a, UnknownOrder);
    if (at->second->stock != a.stock) return refuse(a, OtherStock, at->second->stock);
    if (a.act == Cancel) return end(at->second, a, Asked);
    replace(at->second, a);
  }
  std::size_t waiting() const { return find_.size(); }
  std::uint32_t waiting(std::uint16_t trader) const { return waiting_[trader]; }
  // What is left of an order that waits, or 0.
  std::uint32_t open(std::uint16_t trader, std::uint64_t id) const {
    const auto at = find_.find(name(trader, id));
    return at == find_.end() ? 0 : at->second->open;
  }
  template <class F>  // f(stock, side, price, shares, the orders, oldest first)
  void each_level(F&& f) const {
    for (std::size_t n = 0; n < stocks_.size(); n++)
      for (int side = 0; side < 2; side++)
        for (auto& [price, l] : stocks_[n].side[side]) f(std::uint16_t(n), std::uint8_t(side), price, l.qty, l.orders);
  }
  // How many wait at one price, and with how many shares. Nobody: two zeros.
  std::pair<std::uint64_t, std::uint32_t> level(std::uint16_t stock, std::uint8_t side, std::uint32_t price) const {
    if (stock >= stocks_.size() || side > 1) return {};
    const auto& there = stocks_[stock].side[side];
    const auto l = there.find(price);
    return l == there.end() ? std::pair<std::uint64_t, std::uint32_t>{} : std::pair{l->second.qty, std::uint32_t(l->second.orders.size())};
  }
};
}  // namespace flux::day
