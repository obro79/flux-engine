// The matching core of the exchange, for many stocks at once.
//
// One command in, events out. The best price trades first, and among orders at
// one price the oldest trades first. No order depends on another stock. No event
// depends on a clock, a random number or an address, so the same commands always
// give the same events. That is what lets the exchange be rebuilt from its log.
//
// The orders of all stocks live in one array and point at each other by position.
// Prices are whole numbers of ticks. Those with orders hang on pages of 16 places,
// and a page exists only where prices part. So an empty stock costs 8 bytes, and
// finding a price takes at most eight steps, however far apart the prices are.
//
// Room for everything is set aside once, up front, but the system hands out memory
// only when it is first used. So memory follows the fullest the books have been. It
// is used again and never given back. Nobody can make it more than 152 bytes for each
// order: 32 for itself, 32 for a price of its own, 72 for a page and 16 for lists.
#pragma once
#include <algorithm>
#include <bit>
#include <random>
#include <vector>

#include "common.hpp"

namespace flux {
inline constexpr u32 kMaxQty = 1'000'000'000;
inline constexpr u32 kFilled = (1u << 31) - 1;  // Changes nothing: an amount fits in 31 bits. Without it gcc is not sure of that.
inline constexpr u16 kTraders = 256;  // Traders run from 1 to kTraders - 1.
// Changing any of these changes what a logged command does, so they are part
// of the log's meaning.
inline constexpr u16 kStocks = 1u << 14;     // Stocks run from 1 to kStocks - 1.
inline constexpr u32 kPrices = 1u << 30;     // Prices run from 1 to kPrices - 1.
inline constexpr u32 kMaxOrders = 1u << 22;  // Waiting at once, in all stocks together.
// One command trades with at most this many waiting orders. What is left of it is
// canceled, and the trader may send it again. Without this, one huge order could
// hold up everyone for as long as the book is deep.
inline constexpr u32 kMaxTrades = 1000;

enum class Act : u8 { Limit, Market, Ioc, PostOnly, Cancel, Replace, Login, Begin };  // The core refuses the last two.
enum class What : u8 { Accepted, Traded, Canceled, Replaced, Rejected, LevelSet, Welcome, Refused };  // Nor does it send the last two.
enum class Why : u8 { None, Asked, NoMoreToTrade, OwnOrder, AlreadyFilled, BadPrice, BadQty, BadCommand, UnknownOrder, WouldTrade, BookFull,
                      AlreadyDone, NumberGap, NotLoggedIn, UnknownReport, TooManyTrades, TakenOver, UnknownStock, OtherStock };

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
  u16 stock;
  u16 magic;  // kCommandMagic, or this is something else.
};
static_assert(sizeof(Command) == 48);
// Commands used to end in a 32-bit magic and had no stock. The upper half of that
// one is where the new magic is now. It must differ, or an old log would pass for
// one about stock 0x4d43.
inline constexpr u16 kCommandMagic = 0x3243;
static_assert(kCommandMagic != 0x31444d43 >> 16);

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
  u16 stock;   // Rejected with OtherStock: the one that the order is for.
  bool operator==(const Event&) const = default;
};

// Things of one kind, named by their place in an array. A place given back is the
// next one handed out, so the array only grows when more are in use than ever before.
// It never moves: all its room was asked for at the start. Place 0 stays unused, so
// that 0 can mean none.
template <class T>
class Pool {
  size_t room_;
  std::vector<T> all_;
  std::vector<u32> free_;

 public:
  explicit Pool(size_t room) : room_(room) {
    all_.reserve(room + 1), free_.reserve(room);
    all_.emplace_back();
  }
  // A plain copy of a list has only the room that it needs now, and would move later.
  Pool(const Pool& o) : Pool(o.room_) { all_ = o.all_, free_ = o.free_; }
  Pool(Pool&&) = default;
  Pool& operator=(Pool&&) = default;
  T& operator[](u32 i) { return all_[i]; }
  const T& operator[](u32 i) const { return all_[i]; }
  u32 take() {  // Holds whatever was there before.
    if (free_.empty()) return all_.emplace_back(), u32(all_.size() - 1);
    const u32 i = free_.back();
    free_.pop_back();
    return i;
  }
  void give(u32 i) { free_.push_back(i); }
  size_t used() const { return all_.size() - 1 - free_.size(); }
  bool full() const { return used() == room_; }
  void clear() { all_.resize(1), free_.clear(); }
};

// The prices that have orders, for every side of every stock. A root is all that a
// side keeps: 0 if nobody waits there, the level if there is one price, and else a page.
//
// A page splits prices by 4 of their bits. All prices below it agree on the bits
// above those, and at least two of its places are in use. So steps in which there is
// nothing to choose are left out, and there are always fewer pages than levels. Larger
// pages would save steps, and a hostile trader could make us waste more memory on them.
class Prices {
 public:
  struct Level {  // Everyone waiting at one price, oldest first.
    u64 qty;
    u32 first, last, count;
    u32 price;
    u16 stock;
    u8 side;
  };

 private:
  struct Page {
    u32 base;   // What the prices below have in common: price >> shift >> kBits.
    u16 used;   // One bit for each place.
    u16 shift;  // A multiple of kBits.
    std::array<u32, 16> at;  // A level, or a page if kIsPage is set.
  };
  static constexpr u32 kBits = 4, kLast = 15;
  static u32 place(u32 price, u32 shift) { return price >> shift & kLast; }
  static constexpr u32 kIsPage = 1u << 31;
  static_assert(kMaxOrders < kIsPage && kPrices <= 1u << 30);
  Pool<Level> level_;
  Pool<Page> page_;

 public:
  explicit Prices(size_t room) : level_(room), page_(room) {}
  bool full() const { return level_.full(); }
  void clear() { level_.clear(), page_.clear(); }  // The roots are no good after this.
  Level& operator[](u32 level) { return level_[level]; }
  const Level& operator[](u32 level) const { return level_[level]; }

  u32 find(u32 root, u32 price) const {  // The level at this price, or 0.
    while (root & kIsPage) {
      const Page& g = page_[root ^ kIsPage];
      const u32 i = place(price, g.shift);
      if (price >> g.shift >> kBits != g.base || !(g.used >> i & 1)) return 0;
      root = g.at[i];
    }
    return root && level_[root].price == price ? root : 0;
  }
  // The level at this price. If there was none it is new, and nobody waits there yet.
  u32 insert(u32& root, u16 stock, u8 side, u32 price) {
    u32* link = &root;
    for (;;) {
      const u32 here = *link;
      if (!here) {
        const u32 l = level_.take();
        level_[l] = {0, 0, 0, 0, price, stock, side};
        return *link = l;
      }
      u32 other;  // A price that is already here.
      if (here & kIsPage) {
        Page& g = page_[here ^ kIsPage];
        other = g.base << kBits << g.shift;
        if (price >> g.shift >> kBits == g.base) {
          const u32 i = place(price, g.shift);
          if (!(g.used >> i & 1)) g.used = u16(g.used | 1u << i), g.at[i] = 0;
          link = &g.at[i];
          continue;
        }
      } else if (other = level_[here].price; other == price) {
        return here;
      }
      // The two part at the highest bit in which they differ. A new page goes there.
      const u32 shift = u32(31 - std::countl_zero(price ^ other)) / kBits * kBits, n = page_.take();
      Page& g = page_[n];
      g.base = price >> shift >> kBits, g.shift = u16(shift);
      g.used = u16(1u << place(price, shift) | 1u << place(other, shift));
      g.at[place(other, shift)] = here;
      g.at[place(price, shift)] = 0;
      *link = n | kIsPage;
      link = &g.at[place(price, shift)];
    }
  }
  void erase(u32& root, u32 price) {  // It must be there.
    u32 *link = &root, *above = nullptr;
    while (*link & kIsPage) {
      Page& g = page_[*link ^ kIsPage];
      above = link, link = &g.at[place(price, g.shift)];
    }
    level_.give(*link);
    if (!above) return void(root = 0);
    const u32 n = *above ^ kIsPage;
    Page& g = page_[n];
    g.used = u16(g.used & ~(1u << place(price, g.shift)));
    if (!std::has_single_bit(g.used)) return;
    *above = g.at[size_t(std::countr_zero(g.used))];  // Nothing left to choose here.
    page_.give(n);
  }
  u32 best(u32 root, u8 side) const {  // The lowest for sellers, the highest for buyers. 0 if there is none.
    while (root & kIsPage) {
      const Page& g = page_[root ^ kIsPage];
      root = g.at[size_t(side ? std::countr_zero(g.used) : 15 - std::countl_zero(g.used))];
    }
    return root;
  }
  // f(level), from the lowest price that is not below `from` to the highest, for as
  // long as f says true. Returns whether it always did.
  template <class F>
  bool each(u32 root, u32 from, F&& f) const {
    if (!root) return true;
    if (!(root & kIsPage)) return level_[root].price < from || f(level_[root]);
    const Page& g = page_[root ^ kIsPage];
    u32 left = g.used;
    if (const u32 lowest = g.base << kBits << g.shift; from > lowest) {  // Some of its places are below.
      const u32 below = (from - lowest) >> g.shift;
      left = below > kLast ? 0 : left >> below << below;
    }
    for (; left; left &= left - 1)
      if (!each(g.at[size_t(std::countr_zero(left))], from, f)) return false;
    return true;
  }
  size_t levels() const { return level_.used(); }
  size_t pages() const { return page_.used(); }
};

// Every waiting order, and how to find one by who sent it and their id for it. Orders
// whose keys belong in the same place form a chain.
class Orders {
 public:
  struct Waiting {
    u64 key;
    u32 level, open;
    u32 filled : 31, post : 1;
    u32 before, after;  // Neighbours in the queue. 0 is nobody.
    u32 next;           // The rest of the chain.
  };
  static_assert(sizeof(Waiting) == 32 && kMaxQty < 1u << 31);

 private:
  Pool<Waiting> at_;
  std::vector<u32> head_;
  int shift_;
  // Traders choose their ids, and one who could work out where each belongs could make
  // a chain so long that every search in it is slow. The first step below mixes the key,
  // so that ids in a row do not stay in a row. The second multiplies by an odd number that
  // nobody knows. Whatever two keys are picked, they then meet in at most 2 of `head_.size()` cases.
  u64 secret_ = (u64(std::random_device()()) << 32 | std::random_device()()) | 1;
  u32& head(u64 key) {
    key *= 0x9E3779B97F4A7C15u;
    return head_[(key ^ key >> 32) * secret_ >> shift_];
  }

 public:
  explicit Orders(size_t room) : at_(room), head_(std::bit_ceil(std::max<size_t>(room, 2))), shift_(64 - std::countr_zero(head_.size())) {}
  static u64 key(u16 trader, u64 id) { return u64(trader) << 48 | id; }
  Waiting& operator[](u32 i) { return at_[i]; }
  const Waiting& operator[](u32 i) const { return at_[i]; }
  size_t used() const { return at_.used(); }
  bool full() const { return at_.full(); }
  u32 find(u64 key) {
    u32 i = head(key);
    while (i && at_[i].key != key) i = at_[i].next;
    return i;
  }
  u32 insert(u64 key) {
    const u32 i = at_.take();
    link(i, key);
    return i;
  }
  void erase(u32 i) {
    unlink(i);
    at_.give(i);
  }
  void rename(u32 i, u64 key) {
    unlink(i);
    link(i, key);
  }

 private:
  void link(u32 i, u64 key) {
    u32& h = head(key);
    at_[i].key = key, at_[i].next = h, h = i;
  }
  void unlink(u32 i) {
    u32* at = &head(at_[i].key);
    while (*at != i) at = &at_[*at].next;
    *at = at_[i].next;
  }
};

class Matcher {
  using Level = Prices::Level;
  using Waiting = Orders::Waiting;
  struct Order {  // One that is on its way in or out. A snapshot holds these too.
    u64 id;
    u32 price, open, filled;
    u16 trader, stock;
    u8 side;
    bool post;
    u8 zero[6];
  };
  Orders orders_;
  Prices prices_;
  std::vector<std::array<u32, 2>> root_ = std::vector<std::array<u32, 2>>(kStocks);  // Of each stock: who buys, who sells.
  std::array<u32, kTraders> waiting_{};  // How many orders each trader has here.
  std::vector<Event>* out_ = nullptr;

  void say(What what, Why why, const Order& o, u64 request, u64 qty, bool maker = false) {
    out_->push_back({o.id, request, qty, o.price, o.open, o.trader, what, why, o.side, maker, o.stock});
  }
  void reject(const Command& c, Why why) { out_->push_back({c.target, c.id, c.qty, c.price, 0, c.trader, What::Rejected, why, u8(c.side & 1), false, c.stock}); }
  // How much waits at this price now. If that is nothing, the level is gone after this.
  void say_level(u32 level) {
    const Level& q = prices_[level];
    out_->push_back({0, 0, q.qty, q.price, q.count, 0, What::LevelSet, Why::None, q.side, false, q.stock});
    if (!q.count) prices_.erase(root_[q.stock][q.side], q.price);
  }
  static Why check(u32 price, u32 qty) {
    return price == 0 || price >= kPrices ? Why::BadPrice : qty == 0 || qty > kMaxQty ? Why::BadQty : Why::None;
  }
  // The order that is meant, or 0, and then the trader is told why. A command never
  // touches an order for another stock, but the answer says which one that is. So a
  // trader who has lost the reports about his orders can still find and cancel them.
  u32 find(const Command& c) {
    const u32 i = c.target >> 48 ? 0 : orders_.find(Orders::key(c.trader, c.target));  // More would reach into another trader's keys.
    if (!i) return reject(c, Why::UnknownOrder), 0;
    Command there = c;
    there.stock = prices_[orders_[i].level].stock;
    if (there.stock != c.stock) return reject(there, Why::OtherStock), 0;
    return i;
  }
  // The best level on the other side, if an order with this limit may trade there.
  u32 meets(u16 stock, u8 side, u32 limit) const {
    const u32 l = prices_.best(root_[stock][side ^ 1], side ^ 1);
    return l && (side ? prices_[l].price >= limit : prices_[l].price <= limit) ? l : 0;
  }
  Order order(u32 i) const {
    const Waiting& w = orders_[i];
    const Level& q = prices_[w.level];
    return {w.key << 16 >> 16, q.price, w.open, w.filled, u16(w.key >> 48), q.stock, q.side, bool(w.post), {}};
  }

  // The last in line at its price. Returns the level, which the caller has to report.
  u32 queue(const Order& o) {
    const u32 l = prices_.insert(root_[o.stock][o.side], o.stock, o.side, o.price), i = orders_.insert(Orders::key(o.trader, o.id));
    Level& q = prices_[l];
    Waiting& w = orders_[i];
    w.level = l, w.open = o.open, w.filled = o.filled & kFilled, w.post = o.post, w.before = q.last, w.after = 0;
    if (q.last) orders_[q.last].after = i;
    else q.first = i;
    q.last = i;
    q.qty += o.open;
    q.count++;
    waiting_[o.trader]++;
    return l;
  }
  // The same: the level may be empty now, and stays until it is reported.
  u32 remove(u32 i) {
    const Waiting& w = orders_[i];
    const u32 l = w.level;
    Level& q = prices_[l];
    if (w.before) orders_[w.before].after = w.after;
    else q.first = w.after;
    if (w.after) orders_[w.after].before = w.before;
    else q.last = w.before;
    q.qty -= w.open;
    q.count--;
    waiting_[w.key >> 48]--;
    orders_.erase(i);
    return l;
  }

  // Trades as much as the limit allows. Something else may stop it first, and
  // then the reason is returned and what is left must be canceled. One is the
  // trader's own order: the older one keeps its place and the newer one gives way.
  Why take(Order& in, u32 limit) {
    u32 trades = 0;
    while (in.open) {
      const u32 l = meets(in.stock, in.side, limit);
      if (!l) break;
      Level& q = prices_[l];
      Why stop = Why::None;
      u32 before = trades;
      while (in.open && q.first) {
        const u32 i = q.first;
        Waiting& maker = orders_[i];
        if (maker.key >> 48 == in.trader) stop = Why::OwnOrder;
        else if (trades == kMaxTrades) stop = Why::TooManyTrades;
        if (stop != Why::None) break;
        trades++;
        u32 n = std::min(in.open, maker.open);
        in.open -= n, in.filled += n;
        maker.open -= n, maker.filled = (maker.filled + n) & kFilled;
        q.qty -= n;
        say(What::Traded, Why::None, order(i), 0, n, true);
        say(What::Traded, Why::None, in, 0, n);
        out_->back().price = q.price;  // The waiting order's price, which may be better than the limit.
        if (!maker.open) remove(i);
      }
      if (trades > before) say_level(l);
      if (stop != Why::None) return stop;
    }
    return Why::None;
  }
  void trade_then_rest(Order& in, bool rests, u32 limit) {
    Why stop = take(in, limit);
    if (!in.open) return;
    if (stop == Why::None && rests) return say_level(queue(in));
    u32 left = in.open;
    in.open = 0;
    say(What::Canceled, stop == Why::None ? Why::NoMoreToTrade : stop, in, 0, left);
  }

  void enter(const Command& c) {
    bool market = c.act == Act::Market, rests = c.act == Act::Limit || c.act == Act::PostOnly;
    if (c.side > 1) return reject(c, Why::BadCommand);
    if (Why bad = check(market ? 1 : c.price, c.qty); bad != Why::None) return reject(c, bad);
    if (rests && orders_.full()) return reject(c, Why::BookFull);
    if (c.act == Act::PostOnly && meets(c.stock, c.side, c.price)) return reject(c, Why::WouldTrade);
    Order in{c.id, market ? 0 : c.price, c.qty, 0, c.trader, c.stock, c.side, c.act == Act::PostOnly, {}};
    say(What::Accepted, Why::None, in, c.id, c.qty);
    trade_then_rest(in, rests, market ? (c.side ? 1 : kPrices - 1) : c.price);
  }
  void cancel(const Command& c) {
    const u32 i = find(c);
    if (!i) return;
    end(i, c.id, Why::Asked);
  }
  void end(u32 i, u64 request, Why why) {
    Order o = order(i);
    u32 left = o.open;
    o.open = 0;
    say(What::Canceled, why, o, request, left);
    say_level(remove(i));
  }
  // The new quantity counts what already traded. A trader who asks for 10 while
  // 4 of them trade unseen ends with 10 in all, not 14. Asking for no more at the
  // same price keeps the order's place in the queue. Anything else loses it.
  void replace(const Command& c) {
    const u32 i = find(c);
    if (!i) return;
    if (Why bad = check(c.price, c.qty); bad != Why::None) return reject(c, bad);
    Order in = order(i);
    if (c.qty <= in.filled) return end(i, c.id, Why::AlreadyFilled);
    u32 open = c.qty - in.filled, less = in.open - open;
    bool stays = c.price == in.price && open <= in.open;
    if (!stays && in.post && meets(c.stock, in.side, c.price)) return reject(c, Why::WouldTrade);  // The old order is untouched.
    in.price = c.price, in.open = open;
    say(What::Replaced, Why::None, in, c.id, c.qty);  // From here on the order goes by the new id.
    in.id = c.id;
    if (stays) {
      orders_.rename(i, Orders::key(in.trader, in.id));
      if (!less) return;
      const u32 l = orders_[i].level;
      orders_[i].open = open, prices_[l].qty -= less;
      say_level(l);
    } else {
      say_level(remove(i));
      trade_then_rest(in, true, in.price);
    }
  }

 public:
  explicit Matcher(u32 orders = kMaxOrders) : orders_(orders), prices_(orders) {}
  // Adds this command's events to `out`. Ids run from 1 to 2^48 - 1, and
  // the caller must not repeat one, whatever stock it is for.
  void apply(const Command& c, std::vector<Event>& out) {
    out_ = &out;
    if (c.act > Act::Replace) reject(c, Why::BadCommand);
    else if (c.stock == 0 || c.stock >= kStocks) reject(c, Why::UnknownStock);
    else if (c.act <= Act::PostOnly) enter(c);
    else if (c.act == Act::Cancel) cancel(c);
    else replace(c);
  }
  // The stock must be a known one, here and below.
  u32 best(u16 stock, u8 side) const {
    const u32 l = prices_.best(root_[stock][side], side);
    return l ? prices_[l].price : 0;
  }
  size_t resting() const { return orders_.used(); }
  size_t levels() const { return prices_.levels(); }  // Prices with orders, in all stocks.
  size_t pages() const { return prices_.pages(); }    // Always fewer than levels, or none.
  u32 waiting(u16 trader) const { return waiting_[trader]; }

  // Writes the books into a snapshot, or reads one into this empty core. The orders
  // at each price, oldest first, are all there is to know. Which place in the array
  // each one gets is another matter, but no event ever tells.
  template <class Io>
  void carry(Io& io) {
    u64 n = resting();
    io(n);
    if constexpr (Io::kReads) {
      for (Order o; n; n--) {
        io(o);
        if (orders_.full()) throw std::runtime_error("a snapshot with more orders than the book has room for");
        if (o.stock == 0 || o.stock >= kStocks || o.trader >= kTraders || o.side > 1 || check(o.price, o.open) != Why::None)
          throw std::runtime_error("a snapshot with an order that can not be");
        queue(o);
      }
    } else {
      for (u16 stock = 1; stock < kStocks; stock++)
        each_waiting(stock, [&](u32 i) { io(order(i)); });
    }
  }

  // Every price has a spot. They go up from stock to stock, and in each stock first
  // through the prices of the buyers and then through those of the sellers.
  static u64 spot(u16 stock, u8 side, u32 price) { return u64(stock) << 32 | u64(side) << 30 | price; }
  static_assert(kPrices <= 1u << 30);
  // f(stock, side, price, quantity, orders) from this spot on, for as long as f says true.
  template <class F>
  void each_level_from(u64 from, F&& f) const {
    for (u64 stock = from >> 32; stock < kStocks; stock++)
      for (u8 side = 0; side < 2; side++) {
        const u64 first = spot(u16(stock), side, 0);
        if (from >= first + kPrices) continue;
        if (!prices_.each(root_[stock][side], from > first ? u32(from - first) : 0, [&](const Level& q) { return f(q.stock, q.side, q.price, q.qty, q.count); })) return;
      }
  }
  template <class F>  // f(side, price, quantity, orders)
  void each_level(u16 stock, F&& f) const {
    for (u32 root : root_[stock]) prices_.each(root, 0, [&](const Level& q) { return f(q.side, q.price, q.qty, q.count), true; });
  }
  template <class F>  // f(side, price, trader, id, open, filled), oldest first at each price
  void each_order(u16 stock, F&& f) const {
    each_waiting(stock, [&](u32 i) {
      const Order o = order(i);
      f(o.side, o.price, o.trader, o.id, o.open, o.filled);
    });
  }

 private:
  template <class F>
  void each_waiting(u16 stock, F&& f) const {
    for (u32 root : root_[stock])
      prices_.each(root, 0, [&](const Level& q) {
        for (u32 i = q.first; i; i = orders_[i].after) f(i);
        return true;
      });
  }
};
}  // namespace flux
