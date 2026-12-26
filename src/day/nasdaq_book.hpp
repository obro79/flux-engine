// Nasdaq's book, kept by doing what its messages say: add this order, take shares
// from that one. Nothing here ever matches. It is what our matching core is compared
// with, so it shares no code with match.hpp: a mistake there must not repeat here.
#pragma once
#include <map>
#include <vector>

#include "../common.hpp"

namespace flux::day {
class NasdaqBook {
 public:
  struct Order {
    u64 ref;              // Nasdaq's number for it.
    u64 born;             // The number of the message that made it.
    u32 price, open;
    u32 before, after;    // Neighbours in line at this price. 0 is nobody.
    u32 next;             // Another order whose number belongs in the same place of the table.
    u32 line;             // Our exchange knows it by this line of the tape. 0: it does not have it.
    u32 filled;           // What our exchange has traded of it, over all its replacements.
    u16 stock;
    u8 side;              // 0 buys, 1 sells.
    u8 trader;
  };
  struct Level {
    u32 first = 0, last = 0, count = 0;
  };
  using Side = std::map<u32, Level>;  // By price.

 private:
  static constexpr size_t kHeads = 1 << 21;  // Nasdaq counts its orders up, so the lowest bits spread them well.
  std::vector<Order> at_ = std::vector<Order>(1);
  std::vector<u32> free_;
  std::vector<u32> head_ = std::vector<u32>(kHeads);
  std::vector<std::array<Side, 2>> sides_ = std::vector<std::array<Side, 2>>(65536);

 public:
  Order& operator[](u32 i) { return at_[i]; }
  const Order& operator[](u32 i) const { return at_[i]; }
  size_t size() const { return at_.size() - 1 - free_.size(); }
  const Side& side(u16 stock, u8 side) const { return sides_[stock][side]; }

  u32 find(u64 ref) const {  // 0 if it is not there.
    u32 i = head_[ref % kHeads];
    while (i && at_[i].ref != ref) i = at_[i].next;
    return i;
  }
  // Goes to the end of the line at its price. The number must be a new one.
  u32 add(const Order& o) {
    u32 i = u32(at_.size());
    if (free_.empty()) at_.push_back(o);
    else i = free_.back(), free_.pop_back(), at_[i] = o;
    Level& l = sides_[o.stock][o.side][o.price];
    at_[i].before = l.last, at_[i].after = 0;
    (l.last ? at_[l.last].after : l.first) = i;
    l.last = i;
    l.count++;
    u32& head = head_[o.ref % kHeads];
    at_[i].next = head, head = i;
    return i;
  }
  void remove(u32 i) {
    const Order& o = at_[i];
    Side& side = sides_[o.stock][o.side];
    const auto level = side.find(o.price);
    Level& l = level->second;
    (o.before ? at_[o.before].after : l.first) = o.after;
    (o.after ? at_[o.after].before : l.last) = o.before;
    if (!--l.count) side.erase(level);
    u32* at = &head_[o.ref % kHeads];
    while (*at != i) at = &at_[*at].next;
    *at = o.next;
    free_.push_back(i);
  }

  // The best price on a side, or 0. Highest bid, lowest ask.
  u32 best(u16 stock, u8 side) const {
    const Side& s = sides_[stock][side];
    return s.empty() ? 0 : side ? s.begin()->first : s.rbegin()->first;
  }
  // Would an order at this price trade at once?
  bool meets(u16 stock, u8 side, u32 price) const {
    const u32 other = best(stock, side ^ 1);
    return other && (side ? other >= price : other <= price);
  }
  bool crossed(u16 stock) const {
    const u32 bid = best(stock, 0);
    return bid && meets(stock, 0, bid);
  }
};
}  // namespace flux::day
