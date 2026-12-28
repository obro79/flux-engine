// The rules of OUCH on the judge's own books, where they are not the ones of plain_book.hpp:
//
//   - Numbers only have to rise, in each channel. An order with one that is not higher is a repeat,
//     and nothing happens.
//   - Only-wait: accepted, and canceled at once if it would trade.
//   - Replace: the new order always goes to the back. It is only-wait if it says so itself. If the old one is
//     gone nothing happens, and the number is not used up.
//   - Cancel: the order may trade so much in all from now on. It keeps its place and its number. If
//     that takes nothing away, nothing happens, and nobody is told anything.
#pragma once
#include "plain_book.hpp"

namespace flux::day {
enum class Way : std::uint8_t { Enter, Swap, Less };  // Which message of OUCH it is.

class PlainOuch : public PlainBook {
  std::unordered_map<std::uint64_t, std::uint32_t> last_;  // The highest number in each channel of each trader.

  std::uint32_t& last(const Ask& a) { return last_[std::uint64_t(a.trader) << 32 | a.id >> 32]; }
  void go_in(Order& in, bool market, bool waits) {
    if (in.only_wait && facing(in, in.price) != stocks_[in.stock].side[1 - in.side].end()) {
      const std::uint32_t left = in.open;
      in.open = 0;
      return say(Canceled, WouldTrade, in, 0, left, in.price);
    }
    trade(in, !market ? in.price : in.side ? 1 : limits_.prices - 1, waits);
  }
  void enter_new(const Ask& a) {
    if (std::uint32_t(a.id) <= last(a)) return;
    last(a) = std::uint32_t(a.id);
    const bool market = a.act == Market, waits = a.act == Limit || a.act == OnlyWait;
    if (waits && find_.size() >= limits_.orders) return refuse(a, BookFull);
    Order in{a.id, market ? 0 : a.price, a.qty, 0, a.line, a.trader, a.stock, a.side, a.act == OnlyWait};
    say(Accepted, None, in, a.id, a.qty, in.price);
    go_in(in, market, waits);
  }
  void swap(const Ask& a, bool only_wait) {
    const auto at = find_.find(name(a.trader, a.target));
    if (at == find_.end() || std::uint32_t(a.id) <= last(a)) return;
    last(a) = std::uint32_t(a.id);
    Order now = take_out(at->second);
    after_leaving(now);
    now.price = a.price, now.open = a.qty > now.filled ? a.qty - now.filled : 0, now.line = a.line, now.only_wait = only_wait;
    say(Replaced, None, now, a.id, a.qty, a.price);
    now.id = a.id;
    if (now.open) go_in(now, false, true);
  }
  void less(const Ask& a, bool again) {
    const auto at = find_.find(name(a.trader, a.target));
    if (at == find_.end()) return;
    Order& o = *at->second;
    const std::uint32_t left = a.qty > o.filled ? a.qty - o.filled : 0;
    // On the tape the order has the name of this line from now on, whether that changed anything or not.
    if (a.act == Replace && !again && left) o.line = a.line;
    if (left >= o.open) return;
    if (!left) return end(at->second, a, Asked);
    const std::uint32_t gone = o.open - left;
    o.open = left;
    Line& l = stocks_[o.stock].side[o.side].at(o.price);
    l.qty -= gone;
    say(Canceled, Asked, o, 0, gone, o.price);
    say_level(o.stock, o.side, o.price, l);
  }

 public:
  using PlainBook::PlainBook;
  // `again`: this line was here before, and is only repeated.
  void apply(const Ask& a, Way way, bool only_wait, bool again, std::vector<Said>& out) {
    out_ = &out;
    if (way == Way::Enter) enter_new(a);
    else if (way == Way::Swap) swap(a, only_wait);
    else less(a, again);
  }
  // The highest number that was used in this channel. A replace that came too late uses none.
  std::uint32_t used(std::uint16_t trader, std::uint64_t id) const {
    const auto at = last_.find(std::uint64_t(trader) << 32 | id >> 32);
    return at == last_.end() ? 0 : at->second;
  }
  // Who trades next on this side: price and shares, or two zeros.
  std::pair<std::uint32_t, std::uint32_t> front(std::uint16_t stock, std::uint8_t side) const {
    const Side& there = stocks_[stock].side[side];
    if (there.empty()) return {};
    const auto& [price, l] = side ? *there.begin() : *there.rbegin();
    return {price, l.orders.front().open};
  }
};
}  // namespace flux::day
