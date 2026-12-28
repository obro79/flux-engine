// Follows one day of Nasdaq's price messages, keeps every order that is on the book,
// and stops at the first message that can not be true.
//
// A message is wrong if it can not be read, if it speaks of a stock, an order or a
// trade that is not there, if it takes more shares from an order than are left, or if
// the day's events are out of order. After that nothing can be trusted.
//
// Other things only look odd: a code that the document does not list, fields that do not
// go together, a time before the last one, a match number used twice. They are counted, with the first
// place of each, and the day goes on. The document does not say that times never go
// back, and codes were added over the years.
//
// Where the document says nothing, this is what is done here: an order for no shares can
// not be added, since one with no shares left is gone. To take 0 shares from an order
// changes nothing and is right. So is a cancel that takes all of them, though those are
// meant to come as a delete. A cross can be broken like any other trade, though the
// document's list of what can be broken leaves it out.
//
// Not looked at: whether an order number is used again after the order is gone (all
// numbers of a day would have to be kept), whether bids stay below asks, whether a stock
// was halted when it traded (one that the morning's trading actions leave out counts as
// halted), whether only stocks listed on Nasdaq are paused, and whether an execution "with
// price" really has another price than its order.
#pragma once
#include <array>
#include <map>
#include <unordered_map>
#include <vector>

#include "itch.hpp"

namespace flux::itch {
class Day {
 public:
  struct Order {
    u64 left;
    u32 price;
    u16 locate;
    bool sell;
  };
  struct Shares {  // `added` is always the sum of the next four and what is left on the book.
    u64 added, executed, cancelled, deleted, replaced;
    u64 not_printed;  // Those of `executed` that are told again in a cross.
    u64 hidden, crossed, broken;
  };
  struct Odd {
    u64 count, first;  // How often, and the number of the first such message.
  };

  // Empty if the message is right, or what is wrong with it. A wrong message changes nothing but the counts.
  std::string take(std::string_view m) {
    wrong_.clear();
    messages_++;
    if (m.empty()) return "a message with no bytes";
    const std::string name = m[0] > ' ' && m[0] <= '~' ? std::string("type ") + m[0] : "type number " + std::to_string(u8(m[0]));
    const size_t n = length_of(m[0]);
    if (!n) return name + " does not exist";
    if (m.size() != n) return name + " has " + std::to_string(n) + " bytes, not " + std::to_string(m.size());
    read(m, [&](const auto& x) {
      if (event_ == kEvents.npos && x.head.type != 'S') return wrong("comes before the event that starts the day");
      if (event_ == kEvents.size() - 1) return wrong("comes after the event that ends the day");
      on(x);
      if (!wrong_.empty()) return;
      counts_[u8(x.head.type)]++;
      const u64 t = x.head.time;
      if (t < time_) odd("time before that of an earlier message");
      if (t >= kDay) odd("time after midnight");
      time_ = std::max(time_, t);
      if (const char* field = unlisted(x)) odd(name + " with an unlisted " + field);
      if (const char* what = inconsistent(x)) odd(name + " with " + what);
      if (!right_locate(x)) odd(name + " with a stock number, which should be 0");  // Any other wrong number ended the day above.
    });
    return wrong_.empty() ? "" : name + " " + wrong_;
  }
  // To be asked at the end of the file.
  std::string finish() const { return event_ == kEvents.size() - 1 ? "" : "the day ends without its last event"; }

  u64 messages() const { return messages_; }  // The wrong one included.
  u64 count(char type) const { return counts_[u8(type)]; }
  const Shares& shares() const { return shares_; }
  const std::unordered_map<u64, Order>& orders() const { return orders_; }
  const std::map<std::string, Odd>& odd() const { return odd_; }
  size_t stocks() const { return locates_.size(); }
  u64 left() const {
    u64 n = 0;
    for (auto& [ref, o] : orders_) n += o.left;
    return n;
  }

 private:
  static constexpr std::string_view kEvents = "OSQMEC";
  static constexpr u64 kDay = 86'400'000'000'000;
  struct Match {
    u64 shares;  // Only those that count as volume.
    u16 locate;
    bool broken;
  };
  std::string wrong_;
  size_t event_ = kEvents.npos;
  u64 messages_ = 0, time_ = 0;
  std::array<u64, 256> counts_{};
  Shares shares_{};
  std::vector<Alpha<8>> stock_;  // By locate number, as far as there are any. Blank: not in the directory.
  std::map<std::string, u16, std::less<>> locates_;
  std::unordered_map<u64, Order> orders_;
  std::unordered_map<u64, Match> matches_;
  std::map<std::string, Odd> odd_;

  void wrong(std::string why) { wrong_ = std::move(why); }
  void odd(const std::string& what) {
    Odd& o = odd_[what];
    if (!o.count++) o.first = messages_;
  }
  std::string name_of(u16 locate) const { return locate < stock_.size() ? stock_[locate].shown() : ""; }
  // Each of the next functions says what is wrong itself, and then gives false or nullptr.
  bool stock(u16 locate, const Alpha<8>& name) {
    if (locate < stock_.size() && stock_[locate] == name && !name.text().empty()) return true;
    const std::string known = name_of(locate), number = "stock number " + std::to_string(locate);
    if (known.empty()) return wrong("names " + number + ", which is not in the directory"), false;
    return wrong("calls " + number + " \"" + name.shown() + "\", but it is " + known), false;
  }
  bool no_stock(u16 locate) { return !locate || (wrong("has stock number " + std::to_string(locate) + ", but is about no stock"), false); }
  Order* order(u64 ref, u16 locate) {
    auto it = orders_.find(ref);
    if (it == orders_.end()) return wrong("names order " + std::to_string(ref) + ", which is not on the book"), nullptr;
    if (it->second.locate == locate) return &it->second;
    return wrong("has stock number " + std::to_string(locate) + ", but order " + std::to_string(ref) + " is for number " + std::to_string(it->second.locate)), nullptr;
  }
  // Room for these shares in the day's volume. If all of them fit in one number, so do those that are broken.
  bool counts(u64 volume) {
    const u64 so_far = shares_.executed - shares_.not_printed + shares_.hidden + shares_.crossed;
    return so_far + volume >= so_far || (wrong("has more shares than can be counted"), false);
  }
  bool reduce(u64 ref, u16 locate, u64 n, u64& total, u64 volume = 0) {
    Order* o = order(ref, locate);
    if (!o) return false;
    if (n > o->left) return wrong("takes " + std::to_string(n) + " shares from order " + std::to_string(ref) + ", which has " + std::to_string(o->left)), false;
    if (!counts(volume)) return false;
    total += n;
    if (!(o->left -= n)) orders_.erase(ref);
    return true;
  }
  void match(u64 number, u16 locate, u64 shares) {
    if (!matches_.try_emplace(number, Match{shares, locate, false}).second) odd("match number used before");
    if (closed()) odd("trade outside system hours");  // After them only broken trades and deletes are announced.
  }
  template <class T>
  void add(const T& m) {
    if (!stock(u16(m.head.locate), m.stock)) return;
    if (!one_of(m.side, "BS")) return wrong("is neither to buy nor to sell");
    put(m.order, {m.shares, u32(m.price), u16(m.head.locate), m.side == 'S'});
  }
  void put(u64 ref, const Order& o) {
    if (!o.left) return wrong("adds an order for no shares");
    if (!orders_.try_emplace(ref, o).second) return wrong("adds order " + std::to_string(ref) + ", which is already on the book");
    shares_.added += o.left;
    if (closed()) odd("new order outside system hours");
  }
  bool closed() const { return event_ < kEvents.find('S') || event_ >= kEvents.find('E'); }

  void on(const SystemEvent& m) {
    if (!no_stock(u16(m.head.locate))) return;
    const size_t at = kEvents.find(m.event);
    if (at == kEvents.npos) return wrong("has an event that does not exist");
    if (event_ == kEvents.npos ? at != 0 : at <= event_) return wrong(std::string("has event ") + m.event + " out of order");
    event_ = at;
  }
  void on(const StockDirectory& m) {
    const u16 locate = u16(m.head.locate);
    const std::string name(m.stock.text());
    if (!locate || name.empty()) return wrong("has no stock");
    if (!name_of(locate).empty() && !stock(locate, m.stock)) return;
    if (auto [it, is_new] = locates_.try_emplace(name, locate); !is_new && it->second != locate)
      return wrong("gives " + m.stock.shown() + " number " + std::to_string(locate) + ", but it has " + std::to_string(it->second));
    if (locate >= stock_.size()) stock_.resize(locate + 1u, "");
    stock_[locate] = m.stock;
  }
  void on(const BreakerLevels& m) { no_stock(u16(m.head.locate)); }
  void on(const BreakerStatus& m) { no_stock(u16(m.head.locate)); }
  void on(const IpoQuotingPeriod& m) {
    // The document wants 0 here, but the message is about a stock. See itch.hpp.
    if (m.head.locate) return void(stock(u16(m.head.locate), m.stock));
    if (!locates_.contains(m.stock.text())) wrong("names " + m.stock.shown() + ", which is not in the directory");
  }
  void on(const AddOrder& m) { add(m); }
  void on(const AddOrderNamed& m) { add(m); }
  void on(const Executed& m) {
    if (reduce(m.order, u16(m.head.locate), m.shares, shares_.executed, m.shares)) match(m.match, u16(m.head.locate), m.shares);
  }
  void on(const ExecutedAtPrice& m) {
    if (!one_of(m.printable, "YN")) return wrong("does not say if it counts as volume");
    const u64 volume = m.printable == 'Y' ? u64(m.shares) : 0;
    if (!reduce(m.order, u16(m.head.locate), m.shares, shares_.executed, volume)) return;
    shares_.not_printed += m.shares - volume;
    match(m.match, u16(m.head.locate), volume);
  }
  void on(const Cancelled& m) { reduce(m.order, u16(m.head.locate), m.shares, shares_.cancelled); }
  void on(const Deleted& m) {
    if (Order* o = order(m.order, u16(m.head.locate))) reduce(m.order, o->locate, o->left, shares_.deleted);
  }
  void on(const Replaced& m) {
    Order* old = order(m.order, u16(m.head.locate));
    if (!old) return;
    const Order was = *old;
    put(m.new_order, {m.shares, u32(m.price), was.locate, was.sell});
    if (wrong_.empty()) reduce(m.order, was.locate, was.left, shares_.replaced);
  }
  void on(const HiddenTrade& m) {
    if (!stock(u16(m.head.locate), m.stock) || !counts(m.shares)) return;
    shares_.hidden += m.shares;
    match(m.match, u16(m.head.locate), m.shares);
  }
  void on(const CrossTrade& m) {
    if (!stock(u16(m.head.locate), m.stock) || !counts(m.shares)) return;
    shares_.crossed += m.shares;
    match(m.match, u16(m.head.locate), m.shares);
  }
  void on(const BrokenTrade& m) {
    auto it = matches_.find(m.match);
    if (it == matches_.end()) return wrong("breaks match " + std::to_string(m.match) + ", which there never was");
    if (it->second.locate != m.head.locate) return wrong("breaks match " + std::to_string(m.match) + " of another stock");
    if (it->second.broken) return odd("trade broken twice");
    it->second.broken = true;
    shares_.broken += it->second.shares;
  }
  template <class T>
  void on(const T& m) {  // The rest say something about a stock, and that is all there is to check.
    stock(u16(m.head.locate), m.stock);
  }
};
}  // namespace flux::itch
