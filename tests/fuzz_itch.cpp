// Nasdaq's price messages. The first byte picks one of two ways to use the rest:
//   - even: it is a day file, with any bytes at all
//   - odd: it is a list of messages of right length, after the start of a day with three
//     stocks. Order numbers, stocks and shares are small, so that they often fit together.
//     More stocks can be listed on the way.
//
// What must hold:
//   - what was read gives the same bytes when written again
//   - every share added is executed, cancelled, deleted, replaced or left, and none is
//     there twice
//   - in the second way, a plain list of the stocks and orders agrees with the day on which
//     messages are right, and on what is left of each order
#include <map>
#include <string>

#include "fuzz_help.hpp"
#include "nasdaq/itch_day.hpp"
using namespace flux;
using namespace flux::itch;

namespace {
void check(std::string_view m) {
  bool called = false;
  const bool good = read(m, [&](const auto& x) {
    called = true;
    MUST(nasdaq::raw(x) == m);
    unlisted(x);
  });
  MUST(good == called && good == (!m.empty() && length_of(m[0]) == m.size()));
}
void check(const Day& day) {
  const auto& s = day.shares();
  for (auto& [ref, o] : day.orders()) MUST(o.left > 0);
  MUST(s.added == s.executed + s.cancelled + s.deleted + s.replaced + day.left());
  MUST(s.not_printed <= s.executed && s.broken <= s.executed - s.not_printed + s.hidden + s.crossed);
}

void any_file(std::string_view file) {
  Day day;
  std::string again;
  std::string_view left = file, m;
  while (size_t n = first_in_file(left, m)) {
    MUST(n == m.size() + 2 && n <= left.size());
    left.remove_prefix(n);
    add_to_file(again, m);
    check(m);
    if (!day.take(m).empty()) break;
  }
  MUST(file.starts_with(again));
  check(day);
}

constexpr const char* kStocks[] = {"", "ACME", "B", "WXYZWXYZ"};
struct Mine {
  u64 left, locate;
};
struct Orders {  // The plain list. Each function says if its message is right, and does it.
  std::map<u64, Mine> all;
  std::map<u64, std::string> stocks;
  u64 room = ~0ull;  // How many shares can still be traded before the day's volume does not fit in 8 bytes.
  bool list(u64 locate, std::string_view name) {  // At any time of the day. Again is fine, if number and name still belong together.
    if (!locate || name.empty()) return false;
    for (auto& [number, known] : stocks)
      if ((number == locate) != (known == name)) return false;
    stocks[locate] = name;
    return true;
  }
  bool add(u64 ref, u64 locate, std::string_view name, char side, u64 n) {
    if (!stocks.contains(locate) || name != stocks[locate] || (side != 'B' && side != 'S') || !n || all.contains(ref)) return false;
    all[ref] = {n, locate};
    return true;
  }
  bool trade(u64 n) {
    if (n > room) return false;
    room -= n;
    return true;
  }
  bool trade(u64 locate, std::string_view name, u64 n) { return stocks.contains(locate) && name == stocks[locate] && trade(n); }
  bool take(u64 ref, u64 locate, u64 n, u64 volume = 0) {
    if (!all.contains(ref) || all[ref].locate != locate || all[ref].left < n || !trade(volume)) return false;
    all[ref].left -= n;
    if (!all[ref].left) all.erase(ref);
    return true;
  }
  bool replace(u64 ref, u64 now, u64 locate, u64 n) {
    if (!all.contains(ref) || all[ref].locate != locate || all.contains(now) || !n) return false;
    all.erase(ref);
    all[now] = {n, locate};
    return true;
  }
};

void many_messages(Input in) {
  Day day;
  Orders orders;
  auto say = [&](const auto& m) { MUST(day.take(nasdaq::raw(m)).empty()); };
  auto event = make<SystemEvent>(0, 0);
  event.event = 'O';
  say(event);
  for (u64 i = 1; i <= 3; i++) {
    auto m = make<StockDirectory>(i, 0);
    m.stock = kStocks[i];
    say(m);
    MUST(orders.list(i, kStocks[i]));
  }
  constexpr std::string_view kTypes = "SRHYLVWKJhAFECXDUPQBINO";
  while (!in.left.empty()) {
    const u8 step = in.number(), how = in.number();
    std::string m(in.bytes(length_of(kTypes[step % kTypes.size()])));
    m.resize(length_of(kTypes[step % kTypes.size()]));
    m[0] = kTypes[step % kTypes.size()];
    const bool over = day.finish().empty();
    std::string wrong;
    read(m, [&]<class T>(const T& any) {
      T x = any;
      const u64 locate = how & 128 ? u64(x.head.locate) : how % 4;
      x.head.locate = locate;
      if (how & 64) {
        // As it came.
      } else {
        if constexpr (requires { x.stock; }) x.stock = kStocks[locate % 4];
        if constexpr (requires { x.order; }) x.order = x.order % 8;
        if constexpr (requires { x.new_order; }) x.new_order = x.new_order % 8;
        if constexpr (requires { x.match; }) x.match = x.match % 8;
        if constexpr (requires { x.side; }) x.side = how & 4 ? 'B' : 'S';
        if constexpr (requires { x.printable; }) x.printable = how & 4 ? 'Y' : 'N';
        if constexpr (requires { x.shares; }) x.shares = x.shares % 16;
      }
      check(nasdaq::raw(x));
      wrong = day.take(nasdaq::raw(x));
      const bool good = wrong.empty();
      if (over) {
        MUST(!good);
        return;
      }
      if constexpr (std::is_same_v<T, StockDirectory>) MUST(good == orders.list(locate, x.stock.text()));
      if constexpr (std::is_same_v<T, AddOrder> || std::is_same_v<T, AddOrderNamed>) MUST(good == orders.add(x.order, locate, x.stock.text(), x.side, x.shares));
      if constexpr (std::is_same_v<T, Executed>) MUST(good == orders.take(x.order, locate, x.shares, x.shares));
      if constexpr (std::is_same_v<T, Cancelled>) MUST(good == orders.take(x.order, locate, x.shares));
      if constexpr (std::is_same_v<T, ExecutedAtPrice>) MUST(good == ((x.printable == 'Y' || x.printable == 'N') && orders.take(x.order, locate, x.shares, x.printable == 'Y' ? u64(x.shares) : 0)));
      if constexpr (std::is_same_v<T, Deleted>) MUST(good == (orders.all.contains(x.order) && orders.take(x.order, locate, orders.all[x.order].left)));
      if constexpr (std::is_same_v<T, Replaced>) MUST(good == orders.replace(x.order, x.new_order, locate, x.shares));
      if constexpr (std::is_same_v<T, HiddenTrade> || std::is_same_v<T, CrossTrade>) MUST(good == orders.trade(locate, x.stock.text(), x.shares));
    });
    check(day);
    MUST(day.stocks() == orders.stocks.size());
    MUST(day.orders().size() == orders.all.size());
    for (auto& [ref, o] : orders.all) MUST(day.orders().at(ref).left == o.left && day.orders().at(ref).locate == o.locate);
  }
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Input in(data, size);
  if (in.number() % 2) many_messages(in);
  else any_file(in.left);
  return 0;
}
