// The matching core of the exchange, for one instrument.
//
// One command in, events out. The best price trades first, and among orders at
// one price the oldest trades first. No event depends on a clock, a random number
// or an address, so the same commands always give the same events. That is what
// lets the exchange be rebuilt from its log.
//
// Everything is allocated once, up front. Orders live in one array and point at
// each other by position. Prices are whole numbers of ticks, and each price has
// its own place in an array, so finding a price is an index and not a search.
#pragma once
#include <algorithm>
#include <bit>
#include <random>
#include <vector>

#include "common.hpp"

namespace flux {
inline constexpr u32 kPrices = 1u << 18;  // Prices run from 1 to kPrices - 1.
inline constexpr u32 kMaxQty = 1'000'000'000;
inline constexpr u16 kTraders = 256;          // Traders run from 1 to kTraders - 1.
// Changing either of these changes what a logged command does, so they are part
// of the log's meaning.
inline constexpr u32 kMaxOrders = 1u << 20;  // Waiting at once.
// One command trades with at most this many waiting orders. What is left of it is
// canceled, and the trader may send it again. Without this, one huge order could
// hold up everyone for as long as the book is deep.
inline constexpr u32 kMaxTrades = 1000;

enum class Act : u8 { Limit, Market, Ioc, PostOnly, Cancel, Replace, Login, Begin };  // The core refuses the last two.
enum class What : u8 { Accepted, Traded, Canceled, Replaced, Rejected, LevelSet, Welcome, Refused };  // Nor does it send the last two.
enum class Why : u8 { None, Asked, NoMoreToTrade, OwnOrder, AlreadyFilled, BadPrice, BadQty, BadCommand, UnknownOrder, WouldTrade, BookFull,
                      AlreadyDone, NumberGap, NotLoggedIn, UnknownReport, TooManyTrades, TakenOver };

// What a trader sends, what the log keeps and what the core reads are one struct.
struct Command {
  i64 t;        // When the exchange took it. Set by the exchange, never trusted from outside.
  u64 id;       // The trader's own number for this command: 1, 2, 3 and so on.
  u64 target;   // Cancel and Replace: the id of the order meant.
  i64 program;  // The name of the program that sent it. Each start of a program is a new one. The answer repeats it.
  u32 price, qty;
  u16 trader;  // 0 is the exchange itself.
  Act act;
  u8 side;  // 0 buys, 1 sells
  u32 magic;
};
static_assert(sizeof(Command) == 48);

struct Event {
  u64 order;    // The trader's id for the order this is about. Rejected: the command's target.
  u64 request;  // The command this answers, or 0. Every command gets exactly one answer.
  u64 qty;
  u32 price, open;  // `open` is what is left of the order. LevelSet: how many orders are there. Rejected: always 0.
  u16 trader;
  What what;
  Why why;
  u8 side;
  bool maker;  // Traded: this is the order that was waiting in the book.
  bool operator==(const Event&) const = default;
};

// Which prices have orders. One bit for each price, one bit for each 64 of
// those, and one for each 64 again. Finding the best price is three steps
// however far apart the prices are.
class PriceSet {
  u64 top_ = 0;
  std::array<u64, 64> mid_{};
  std::array<u64, 4096> low_{};
  static u32 last(u64 w) { return 63 - u32(std::countl_zero(w)); }
  static u32 first(u64 w) { return u32(std::countr_zero(w)); }

 public:
  void insert(u32 p) {
    low_[p >> 6] |= u64(1) << (p & 63);
    mid_[p >> 12] |= u64(1) << (p >> 6 & 63);
    top_ |= u64(1) << (p >> 12);
  }
  void erase(u32 p) {
    low_[p >> 6] &= ~(u64(1) << (p & 63));
    if (low_[p >> 6]) return;  // Another price in this 64 is still in use.
    mid_[p >> 12] &= ~(u64(1) << (p >> 6 & 63));
    if (mid_[p >> 12]) return;
    top_ &= ~(u64(1) << (p >> 12));
  }
  u32 highest() const {  // 0 when empty, which is never a price.
    if (!top_) return 0;
    u32 a = last(top_), b = a << 6 | last(mid_[a]);
    return b << 6 | last(low_[b]);
  }
  u32 lowest() const {
    if (!top_) return 0;
    u32 a = first(top_), b = a << 6 | first(mid_[a]);
    return b << 6 | first(low_[b]);
  }
};
static_assert(kPrices == 64 * 64 * 64);

// Finds an order by who sent it and their id for it. A flat table: look where
// the key belongs, then at the next place, until it or a hole turns up.
class OrderIndex {
  struct Entry {
    u64 key;  // 0 is a hole.
    u32 slot;
  };
  std::vector<Entry> at_;
  size_t mask_;
  int shift_;
  // Mixed into every key. Traders choose their ids, and one who could work out where
  // each belongs could make a row so long that every search in it is slow.
  u64 secret_ = u64(std::random_device()()) << 32 | std::random_device()();
  size_t home(u64 key) const { return size_t((key ^ secret_) * 0x9E3779B97F4A7C15u >> shift_); }

 public:
  explicit OrderIndex(size_t orders) : at_(std::bit_ceil(orders * 2)), mask_(at_.size() - 1), shift_(64 - std::countr_zero(at_.size())) {}
  static u64 key(u16 trader, u64 id) { return u64(trader) << 48 | id; }
  u32 find(u64 key) const {
    for (size_t i = home(key);; i = (i + 1) & mask_) {
      if (at_[i].key == key) return at_[i].slot;
      if (!at_[i].key) return 0;
    }
  }
  void insert(u64 key, u32 slot) {
    size_t i = home(key);
    while (at_[i].key) i = (i + 1) & mask_;
    at_[i] = {key, slot};
  }
  // find() stops at a hole, so a hole must not cut an entry off from its home.
  // Say A and B both belong at place 2, and C at 4:   2:A  3:B  4:C
  // Erase A. B is 1 past its home and the hole is 1 behind it, so B may move
  // back into it. The hole is now 3. C is at home, 0 past it. Moved to 3 it would
  // sit before its home, where nobody looks, so it stays:   2:B  3:-  4:C
  // The rule: move back when the hole is no further behind than home is.
  void erase(u64 key) {
    size_t hole = home(key);
    while (at_[hole].key != key) hole = (hole + 1) & mask_;
    for (size_t i = (hole + 1) & mask_; at_[i].key; i = (i + 1) & mask_) {
      size_t past_home = (i - home(at_[i].key)) & mask_;  // The mask makes both right when they wrap
      size_t past_hole = (i - hole) & mask_;              // around the end of the table.
      if (past_hole <= past_home) {
        at_[hole] = at_[i];
        hole = i;
      }
    }
    at_[hole].key = 0;
  }
};

class Matcher {
  struct Order {
    u64 id;
    u32 price, open, filled;
    u32 before, after;  // Neighbours in the queue. 0 is nobody.
    u16 trader;
    u8 side;
    bool post;
  };
  struct Queue {  // Everyone waiting at one price, oldest first.
    u64 qty;
    u32 first, last, count;
  };
  struct Side {
    PriceSet prices;
    std::vector<Queue> at = std::vector<Queue>(kPrices);
  };
  std::vector<Order> order_;
  std::vector<u32> free_;
  OrderIndex index_;
  std::array<Side, 2> side_;
  std::vector<Event>* out_ = nullptr;

  void say(What what, Why why, const Order& o, u64 request, u64 qty, bool maker = false) {
    out_->push_back({o.id, request, qty, o.price, o.open, o.trader, what, why, o.side, maker});
  }
  void reject(const Command& c, Why why) { out_->push_back({c.target, c.id, c.qty, c.price, 0, c.trader, What::Rejected, why, u8(c.side & 1), false}); }
  void say_level(u8 side, u32 price) {
    const Queue& q = side_[side].at[price];
    out_->push_back({0, 0, q.qty, price, q.count, 0, What::LevelSet, Why::None, side, false});
  }
  static Why check(u32 price, u32 qty) {
    return price == 0 || price >= kPrices ? Why::BadPrice : qty == 0 || qty > kMaxQty ? Why::BadQty : Why::None;
  }
  u32 find(const Command& c) const {
    if (c.target >> 48) return 0;  // Would reach into another trader's keys.
    return index_.find(OrderIndex::key(c.trader, c.target));
  }
  bool crosses(u8 side, u32 limit) const {
    u32 p = best(side ^ 1);
    return p && (side ? p >= limit : p <= limit);
  }

  // The last in line at its price.
  void queue(const Order& o) {
    u32 i = free_.back();
    free_.pop_back();
    Queue& q = side_[o.side].at[o.price];
    order_[i] = o;
    order_[i].before = q.last;
    order_[i].after = 0;
    if (q.last) order_[q.last].after = i;
    else q.first = i;
    q.last = i;
    q.qty += o.open;
    if (q.count++ == 0) side_[o.side].prices.insert(o.price);
    index_.insert(OrderIndex::key(o.trader, o.id), i);
  }
  void rest(const Order& o) {
    queue(o);
    say_level(o.side, o.price);
  }
  void remove(u32 i) {
    const Order& o = order_[i];
    Queue& q = side_[o.side].at[o.price];
    if (o.before) order_[o.before].after = o.after;
    else q.first = o.after;
    if (o.after) order_[o.after].before = o.before;
    else q.last = o.before;
    q.qty -= o.open;
    if (--q.count == 0) side_[o.side].prices.erase(o.price);
    index_.erase(OrderIndex::key(o.trader, o.id));
    free_.push_back(i);
  }

  // Trades as much as the limit allows. Something else may stop it first, and
  // then the reason is returned and what is left must be canceled. One is the
  // trader's own order: the older one keeps its place and the newer one gives way.
  Why take(Order& in, u32 limit) {
    u8 other = in.side ^ 1;
    u32 trades = 0;
    while (in.open && crosses(in.side, limit)) {
      u32 price = best(other);
      Queue& q = side_[other].at[price];
      Why stop = Why::None;
      u32 before = trades;
      while (in.open && q.first) {
        Order& maker = order_[q.first];
        if (maker.trader == in.trader) stop = Why::OwnOrder;
        else if (trades == kMaxTrades) stop = Why::TooManyTrades;
        if (stop != Why::None) break;
        trades++;
        u32 n = std::min(in.open, maker.open);
        in.open -= n, in.filled += n;
        maker.open -= n, maker.filled += n;
        q.qty -= n;
        say(What::Traded, Why::None, maker, 0, n, true);
        say(What::Traded, Why::None, in, 0, n);
        out_->back().price = price;  // The waiting order's price, which may be better than the limit.
        if (!maker.open) remove(q.first);
      }
      if (trades > before) say_level(other, price);
      if (stop != Why::None) return stop;
    }
    return Why::None;
  }
  void trade_then_rest(Order& in, bool rests, u32 limit) {
    Why stop = take(in, limit);
    if (!in.open) return;
    if (stop == Why::None && rests) return rest(in);
    u32 left = in.open;
    in.open = 0;
    say(What::Canceled, stop == Why::None ? Why::NoMoreToTrade : stop, in, 0, left);
  }

  void enter(const Command& c) {
    bool market = c.act == Act::Market, rests = c.act == Act::Limit || c.act == Act::PostOnly;
    if (c.side > 1) return reject(c, Why::BadCommand);
    if (Why bad = check(market ? 1 : c.price, c.qty); bad != Why::None) return reject(c, bad);
    if (rests && free_.empty()) return reject(c, Why::BookFull);
    if (c.act == Act::PostOnly && crosses(c.side, c.price)) return reject(c, Why::WouldTrade);
    Order in{c.id, market ? 0 : c.price, c.qty, 0, 0, 0, c.trader, c.side, c.act == Act::PostOnly};
    say(What::Accepted, Why::None, in, c.id, c.qty);
    trade_then_rest(in, rests, market ? (c.side ? 1 : kPrices - 1) : c.price);
  }
  void cancel(const Command& c) {
    u32 i = find(c);
    if (!i) return reject(c, Why::UnknownOrder);
    end(i, c.id, Why::Asked);
  }
  void end(u32 i, u64 request, Why why) {
    Order o = order_[i];
    remove(i);
    u32 left = o.open;
    o.open = 0;
    say(What::Canceled, why, o, request, left);
    say_level(o.side, o.price);
  }
  // The new quantity counts what already traded. A trader who asks for 10 while
  // 4 of them trade unseen ends with 10 in all, not 14. Asking for no more at the
  // same price keeps the order's place in the queue. Anything else loses it.
  void replace(const Command& c) {
    u32 i = find(c);
    if (!i) return reject(c, Why::UnknownOrder);
    if (Why bad = check(c.price, c.qty); bad != Why::None) return reject(c, bad);
    Order& o = order_[i];
    if (c.qty <= o.filled) return end(i, c.id, Why::AlreadyFilled);
    u32 open = c.qty - o.filled;
    bool stays = c.price == o.price && open <= o.open;
    if (!stays && o.post && crosses(o.side, c.price)) return reject(c, Why::WouldTrade);  // The old order is untouched.
    Order in = o;
    in.price = c.price, in.open = open;
    say(What::Replaced, Why::None, in, c.id, c.qty);  // From here on the order goes by the new id.
    in.id = c.id;
    if (stays) {
      side_[o.side].at[o.price].qty -= o.open - open;
      index_.erase(OrderIndex::key(o.trader, o.id));
      index_.insert(OrderIndex::key(in.trader, in.id), i);
      bool changed = o.open != open;
      o = in;
      if (changed) say_level(o.side, o.price);
    } else {
      u32 old = o.price;
      remove(i);
      say_level(in.side, old);
      trade_then_rest(in, true, in.price);
    }
  }

 public:
  explicit Matcher(u32 orders = kMaxOrders) : order_(orders + 1), index_(orders + 1) {
    free_.reserve(orders);
    for (u32 i = orders; i; i--) free_.push_back(i);  // Slot 0 stays unused, so 0 can mean nobody.
  }
  // Adds this command's events to `out`. Ids run from 1 to 2^48 - 1, and
  // the caller must not repeat one.
  void apply(const Command& c, std::vector<Event>& out) {
    out_ = &out;
    if (c.act <= Act::PostOnly) enter(c);
    else if (c.act == Act::Cancel) cancel(c);
    else if (c.act == Act::Replace) replace(c);
    else reject(c, Why::BadCommand);
  }
  u32 best(u8 side) const { return side ? side_[1].prices.lowest() : side_[0].prices.highest(); }
  size_t resting() const { return order_.size() - 1 - free_.size(); }

  // Writes the book into a snapshot, or reads one into this empty book. The orders
  // at each price, oldest first, are all there is to know. Which place in the array
  // each one gets is another matter, but no event ever tells.
  template <class Io>
  void carry(Io& io) {
    u64 n = resting();
    io(n);
    if constexpr (Io::kReads) {
      for (Order o; n; n--) {
        io(o);
        if (free_.empty()) throw std::runtime_error("a snapshot with more orders than the book has room for");
        queue(o);
      }
    } else {
      each_level([&](u8 s, u32 p, u64, u32) {
        for (u32 i = side_[s].at[p].first; i; i = order_[i].after) {
          Order o = order_[i];
          o.before = o.after = 0;
          io(o);
        }
      });
    }
  }

  template <class F>  // f(side, price, quantity, orders)
  void each_level(F&& f) const {
    for (u8 s = 0; s < 2; s++)
      for (u32 p = 1; p < kPrices; p++)
        if (auto& q = side_[s].at[p]; q.count) f(s, p, q.qty, q.count);
  }
  template <class F>  // f(side, price, trader, id, open, filled), oldest first at each price
  void each_order(F&& f) const {
    each_level([&](u8 s, u32 p, u64, u32) {
      for (u32 i = side_[s].at[p].first; i; i = order_[i].after) f(s, p, order_[i].trader, order_[i].id, order_[i].open, order_[i].filled);
    });
  }
};
}  // namespace flux
