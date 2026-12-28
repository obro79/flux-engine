// Nasdaq's price messages, their packets and their files. The bytes of every message
// were worked out by hand from the tables in Nasdaq's documents, not by this code.
// Needs python3 for the made-up day, and itch_tool in the same folder as this program.
#include <sys/wait.h>
#include <unistd.h>

#include <deque>
#include <filesystem>
#include <functional>
#include <random>
#include <set>
#include <vector>

#include "nasdaq/itch_day.hpp"
#include "nasdaq/mold.hpp"
using namespace flux;
using namespace flux::itch;
using nasdaq::raw;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)
// Says what it got, too.
#define SAME(got, want) \
  do { \
    const std::string g(got), w(want); \
    if (g != w) return fprintf(stderr, "%s:%d: %s\n  got  \"%s\"\n  want \"%s\"\n", __FILE__, __LINE__, #got, g.c_str(), w.c_str()), 1; \
  } while (0)

namespace {
std::string folder;  // Where this program is.

// Two hex digits for each byte, spaces between fields. 'abc' is text.
std::string hex(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == ' ') continue;
    if (s[i] == '\'') {
      for (i++; s[i] != '\''; i++) out += s[i];
      continue;
    }
    auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    out += char(digit(s[i]) * 16 + digit(s[i + 1])), i++;
  }
  return out;
}
bool refuses(std::string_view m) {
  // In memory of its own size, so that a memory checker sees one byte too many.
  const std::vector<char> exact(m.begin(), m.end());
  bool called = false;
  return !read({exact.data(), exact.size()}, [&](const auto&) { called = true; }) && !called;
}

struct Example {
  const char* bytes;
  std::string built;
  std::function<bool(std::string_view)> right;  // Reads the bytes and looks at every field.
};
template <class T>
Example example(const char* bytes, T m, std::function<bool(const T&)> fields) {
  auto right = [fields](std::string_view s) {
    bool good = false;
    const bool taken = read(s, [&](const auto& x) {
      if constexpr (std::is_same_v<std::decay_t<decltype(x)>, T>)
        good = x.head.type == T::kType && x.head.locate == 0x0102 && x.head.tracking == 0x0304 && x.head.time == 0x05060708090aULL && fields(x) && raw(x) == s;
    });
    return taken && good;
  };
  m.head = {T::kType, 0x0102, 0x0304, 0x05060708090aULL};
  return {bytes, std::string(raw(m)), right};
}

// Every field has a value of its own, so two that changed places would be seen.
std::vector<Example> examples() {
  std::vector<Example> all;
#define ADD(T, bytes, fields, ...) all.push_back(example<T>(bytes, T{{}, __VA_ARGS__}, [](const T& m) { return fields; }))
  ADD(SystemEvent, "'S' 0102 0304 05060708090a 'Q'", m.event == 'Q', 'Q');
  ADD(StockDirectory, "'R' 0102 0304 05060708090a 'ACME    ' 'G' 'D' 00000064 'Y' 'C' 'EN' 'P' 'N' 'Y' '2' 'T' 00000003 'X'",
      m.stock.text() == "ACME" && m.category == 'G' && m.financial == 'D' && m.round_lot == 100 && m.round_lots_only == 'Y' && m.classification == 'C' &&
          m.sub_type.text() == "EN" && m.authenticity == 'P' && m.short_sale_threshold == 'N' && m.ipo == 'Y' && m.luld_tier == '2' && m.etp == 'T' &&
          m.etp_leverage == 3 && m.inverse == 'X',
      "ACME", 'G', 'D', 100, 'Y', 'C', "EN", 'P', 'N', 'Y', '2', 'T', 3, 'X');
  ADD(TradingAction, "'H' 0102 0304 05060708090a 'ACME.A  ' 'P' ' ' 'T12 '", m.stock.text() == "ACME.A" && m.state == 'P' && m.reserved == ' ' && m.reason.text() == "T12",
      "ACME.A", 'P', ' ', "T12");
  ADD(ShortSaleRestriction, "'Y' 0102 0304 05060708090a 'ACME    ' '2'", m.stock.text() == "ACME" && m.action == '2', "ACME", '2');
  ADD(ParticipantPosition, "'L' 0102 0304 05060708090a 'MKR ' 'ACME    ' 'Y' 'P' 'W'",
      m.mpid.text() == "MKR" && m.stock.text() == "ACME" && m.primary == 'Y' && m.mode == 'P' && m.state == 'W', "MKR", "ACME", 'Y', 'P', 'W');
  // 5580, 5220 and 4800 with 8 decimals.
  ADD(BreakerLevels, "'V' 0102 0304 05060708090a 00000081eb644c00 00000079899fe400 0000006fc23ac000",
      m.level1 == 558000000000 && m.level2 == 522000000000 && m.level3 == 480000000000 && text(m.level1) == "5580.00000000", 558000000000, 522000000000, 480000000000);
  ADD(BreakerStatus, "'W' 0102 0304 05060708090a '3'", m.level == '3', '3');
  // 10:05 is 36,300 seconds. 17.00 dollars.
  ADD(IpoQuotingPeriod, "'K' 0102 0304 05060708090a 'NEWCO   ' 00008dcc 'A' 00029810",
      m.stock.text() == "NEWCO" && m.release == 36300 && m.qualifier == 'A' && m.price == 170000 && text(m.price) == "17.0000", "NEWCO", 36300, 'A', 170000);
  ADD(AuctionCollar, "'J' 0102 0304 05060708090a 'ACME    ' 000186a0 00019a28 00017318 00000002",
      m.stock.text() == "ACME" && m.reference == 100000 && m.upper == 105000 && m.lower == 95000 && m.extension == 2, "ACME", 100000, 105000, 95000, 2);
  ADD(OperationalHalt, "'h' 0102 0304 05060708090a 'ACME    ' 'B' 'T'", m.stock.text() == "ACME" && m.market == 'B' && m.action == 'T', "ACME", 'B', 'T');
  ADD(AddOrder, "'A' 0102 0304 05060708090a 0b0c0d0e0f101112 'B' 0000012c 'ACME    ' 0001e208",
      m.order == 0x0b0c0d0e0f101112ULL && m.side == 'B' && m.shares == 300 && m.stock.text() == "ACME" && m.price == 123400, 0x0b0c0d0e0f101112ULL, 'B', 300, "ACME", 123400);
  ADD(AddOrderNamed, "'F' 0102 0304 05060708090a 0b0c0d0e0f101112 'S' 0000012c 'ACMEWXYZ' 77359400 'NSDQ'",
      m.order == 0x0b0c0d0e0f101112ULL && m.side == 'S' && m.shares == 300 && m.stock.text() == "ACMEWXYZ" && text(m.price) == "200000.0000" && m.mpid.text() == "NSDQ",
      0x0b0c0d0e0f101112ULL, 'S', 300, "ACMEWXYZ", 2'000'000'000, "NSDQ");
  ADD(Executed, "'E' 0102 0304 05060708090a 0b0c0d0e0f101112 13141516 1718191a1b1c1d1e",
      m.order == 0x0b0c0d0e0f101112ULL && m.shares == 0x13141516 && m.match == 0x1718191a1b1c1d1eULL, 0x0b0c0d0e0f101112ULL, 0x13141516, 0x1718191a1b1c1d1eULL);
  ADD(ExecutedAtPrice, "'C' 0102 0304 05060708090a 0b0c0d0e0f101112 13141516 1718191a1b1c1d1e 'N' 1f202122",
      m.order == 0x0b0c0d0e0f101112ULL && m.shares == 0x13141516 && m.match == 0x1718191a1b1c1d1eULL && m.printable == 'N' && m.price == 0x1f202122,
      0x0b0c0d0e0f101112ULL, 0x13141516, 0x1718191a1b1c1d1eULL, 'N', 0x1f202122);
  ADD(Cancelled, "'X' 0102 0304 05060708090a 0b0c0d0e0f101112 13141516", m.order == 0x0b0c0d0e0f101112ULL && m.shares == 0x13141516, 0x0b0c0d0e0f101112ULL, 0x13141516);
  ADD(Deleted, "'D' 0102 0304 05060708090a 0b0c0d0e0f101112", m.order == 0x0b0c0d0e0f101112ULL, 0x0b0c0d0e0f101112ULL);
  ADD(Replaced, "'U' 0102 0304 05060708090a 0b0c0d0e0f101112 131415161718191a 1b1c1d1e 1f202122",
      m.order == 0x0b0c0d0e0f101112ULL && m.new_order == 0x131415161718191aULL && m.shares == 0x1b1c1d1e && m.price == 0x1f202122,
      0x0b0c0d0e0f101112ULL, 0x131415161718191aULL, 0x1b1c1d1e, 0x1f202122);
  ADD(HiddenTrade, "'P' 0102 0304 05060708090a 0000000000000000 'B' 13141516 'ACME    ' 1718191a 1b1c1d1e1f202122",
      m.order == 0 && m.side == 'B' && m.shares == 0x13141516 && m.stock.text() == "ACME" && m.price == 0x1718191a && m.match == 0x1b1c1d1e1f202122ULL,
      0, 'B', 0x13141516, "ACME", 0x1718191a, 0x1b1c1d1e1f202122ULL);
  ADD(CrossTrade, "'Q' 0102 0304 05060708090a 0b0c0d0e0f101112 'ACME    ' 13141516 1718191a1b1c1d1e 'O'",
      m.shares == 0x0b0c0d0e0f101112ULL && m.stock.text() == "ACME" && m.price == 0x13141516 && m.match == 0x1718191a1b1c1d1eULL && m.cross == 'O',
      0x0b0c0d0e0f101112ULL, "ACME", 0x13141516, 0x1718191a1b1c1d1eULL, 'O');
  ADD(BrokenTrade, "'B' 0102 0304 05060708090a 0b0c0d0e0f101112", m.match == 0x0b0c0d0e0f101112ULL, 0x0b0c0d0e0f101112ULL);
  ADD(Imbalance, "'I' 0102 0304 05060708090a 0b0c0d0e0f101112 131415161718191a 'S' 'ACME    ' 1b1c1d1e 1f202122 23242526 'A' '9'",
      m.paired == 0x0b0c0d0e0f101112ULL && m.imbalance == 0x131415161718191aULL && m.direction == 'S' && m.stock.text() == "ACME" && m.far == 0x1b1c1d1e &&
          m.near == 0x1f202122 && m.reference == 0x23242526 && m.cross == 'A' && m.variation == '9',
      0x0b0c0d0e0f101112ULL, 0x131415161718191aULL, 'S', "ACME", 0x1b1c1d1e, 0x1f202122, 0x23242526, 'A', '9');
  ADD(RetailInterest, "'N' 0102 0304 05060708090a 'ACME    ' 'A'", m.stock.text() == "ACME" && m.interest == 'A', "ACME", 'A');
  ADD(DirectListing, "'O' 0102 0304 05060708090a 'NEWCO   ' 'Y' 0b0c0d0e 0f101112 13141516 1718191a1b1c1d1e 1f202122 23242526",
      m.stock.text() == "NEWCO" && m.eligible == 'Y' && m.lowest == 0x0b0c0d0e && m.highest == 0x0f101112 && m.near == 0x13141516 &&
          m.near_time == 0x1718191a1b1c1d1eULL && m.lower_collar == 0x1f202122 && m.upper_collar == 0x23242526,
      "NEWCO", 'Y', 0x0b0c0d0e, 0x0f101112, 0x13141516, 0x1718191a1b1c1d1eULL, 0x1f202122, 0x23242526);
#undef ADD
  return all;
}

int every_message() {
  // The last field's offset and size in the document, added up by hand.
  const std::map<char, size_t> lengths{{'S', 12}, {'R', 39}, {'H', 25}, {'Y', 20}, {'L', 26}, {'V', 35}, {'W', 12}, {'K', 28}, {'J', 35}, {'h', 21}, {'A', 36}, {'F', 40},
                                       {'E', 31}, {'C', 36}, {'X', 23}, {'D', 19}, {'U', 35}, {'P', 44}, {'Q', 40}, {'B', 19}, {'I', 50}, {'N', 20}, {'O', 48}};
  for (int c = 0; c < 256; c++) CHECK(length_of(char(c)) == (lengths.contains(char(c)) ? lengths.at(char(c)) : 0));
  std::set<char> seen;
  for (const Example& e : examples()) {
    const std::string bytes = hex(e.bytes);
    CHECK(bytes == e.built);
    CHECK(bytes.size() == lengths.at(bytes[0]));
    CHECK(e.right(bytes));
    for (size_t n = 0; n < bytes.size(); n++) CHECK(refuses(bytes.substr(0, n)));
    CHECK(refuses(bytes + '\0') && refuses(bytes + bytes));
    seen.insert(bytes[0]);
  }
  CHECK(seen.size() == lengths.size());
  for (int c = 0; c < 256; c++)
    for (size_t n = 1; n < 70; n++) {
      std::string m(n, 'A');
      m[0] = char(c);
      CHECK(refuses(m) == (n != length_of(char(c))));
    }
  return 0;
}

int fields() {
  // Numbers at both ends of what fits, and one more than that.
  CHECK(raw(Big<2>(0xFFFF)) == "\xff\xff" && Big<2>(0xFFFF) == 0xFFFF);
  CHECK(raw(Big<4>(1)) == hex("00000001") && raw(Big<6>(0x010203040506)) == "\1\2\3\4\5\6");
  CHECK(Big<6>((1ull << 48) - 1) == (1ull << 48) - 1 && Big<8>(~0ull) == ~0ull);
  int refused = 0;
  auto no = [&](auto f) {
    try {
      f();
    } catch (const std::out_of_range&) {
      refused++;
    }
  };
  no([] { Big<2>(0x10000); });
  no([] { Big<4>(1ull << 32); });
  no([] { Big<6>(1ull << 48); });
  no([] { Alpha<4>("ABCDE"); });
  CHECK(refused == 4);
  CHECK(raw(Alpha<4>("AB")) == "AB  " && Alpha<4>("").text().empty() && Alpha<4>("ABCD").text() == "ABCD");
  CHECK(Alpha<4>("A B").text() == "A B" && Alpha<4>("A B").tidy() && !Alpha<4>(" AB").tidy() && Alpha<4>("AB").tidy() && Alpha<4>("").tidy());
  CHECK(!Alpha<4>(std::string_view("A\0", 2)).tidy() && !Alpha<4>("\xc3\xa9").tidy());
  SAME(Alpha<4>("a\x1b\xff").shown(), "a??");
  SAME(text(Price4(0)), "0.0000");
  SAME(text(Price4(1)), "0.0001");
  SAME(text(Price4(1234500)), "123.4500");
  SAME(text(Price8(1)), "0.00000001");
  SAME(text(Price8(~0ull)), "184467440737.09551615");
  return 0;
}

int codes() {
  auto m = make<StockDirectory>(1, 0);
  m.stock = "ACME", m.category = 'Q', m.financial = 'N', m.round_lots_only = 'N', m.classification = 'C', m.sub_type = "Z", m.authenticity = 'P';
  m.short_sale_threshold = ' ', m.ipo = ' ', m.luld_tier = '1', m.etp = 'N', m.inverse = 'N';
  CHECK(!unlisted(m));
  m.sub_type = "AI";
  CHECK(!unlisted(m));
  m.sub_type = "IA";
  SAME(unlisted(m), "issue sub-type");
  m.sub_type = "Z", m.category = 'B';
  SAME(unlisted(m), "market category");
  auto h = make<TradingAction>(1, 0);
  h.stock = "ACME", h.state = 'T', h.reason = "";
  CHECK(!unlisted(h));
  h.reason = "LUDP";
  CHECK(!unlisted(h));
  h.reason = "T4";
  SAME(unlisted(h), "reason");
  h.state = 'V';
  SAME(unlisted(h), "trading state");
  auto a = make<AddOrder>(1, 0);
  a.stock = "ACME", a.side = 'B', a.price = 2'000'000'000;
  CHECK(!unlisted(a));
  a.price = 2'000'000'001;
  SAME(unlisted(a), "price");
  // What goes together. m is a stock of our own market, so it has to say if it is a new issue.
  m.category = 'Q';
  SAME(inconsistent(m), "an IPO flag that does not fit its market");
  m.ipo = 'N';
  CHECK(!inconsistent(m));
  m.financial = ' ';
  SAME(inconsistent(m), "a financial status that does not fit its market");
  m.category = 'N';
  SAME(inconsistent(m), "an IPO flag that does not fit its market");
  m.ipo = ' ';
  CHECK(!inconsistent(m));
  auto p = make<HiddenTrade>(1, 0);
  p.side = 'B';
  CHECK(!inconsistent(p));
  p.side = 'S';
  CHECK(inconsistent(p));
  p.side = 'B', p.order = 1;
  CHECK(inconsistent(p));
  auto k = make<IpoQuotingPeriod>(0, 0);
  k.qualifier = 'C';
  CHECK(!inconsistent(k) && right_locate(k) && !right_locate(make<IpoQuotingPeriod>(1, 0)) && !right_locate(p = make<HiddenTrade>(0, 0)));
  k.price = 1;
  CHECK(inconsistent(k));
  k.qualifier = 'A', k.release = 86'399;
  CHECK(!inconsistent(k));
  k.release = 86'400;
  CHECK(inconsistent(k));
  return 0;
}

// A day with two stocks and two orders: 7 for 100 to buy ACME, 8 for 50 to sell WXYZ.
template <class T>
T with(T m, auto... set) {
  (set(m), ...);
  return m;
}
SystemEvent event(char c) { return with(make<SystemEvent>(0, 1), [&](auto& m) { m.event = c; }); }
StockDirectory directory(u64 locate, const char* name) { return with(make<StockDirectory>(locate, 1), [&](auto& m) { m.stock = name; }); }
AddOrder added(u64 locate, const char* name, u64 ref, char side, u64 shares) {
  return with(make<AddOrder>(locate, 1), [&](auto& m) { m.stock = name, m.order = ref, m.side = side, m.shares = shares, m.price = 10000; });
}
Executed executed(u64 locate, u64 ref, u64 shares, u64 match) {
  return with(make<Executed>(locate, 1), [&](auto& m) { m.order = ref, m.shares = shares, m.match = match; });
}
struct Small : Day {
  std::string first;  // What was wrong, if anything was.
  template <class... T>
  explicit Small(const T&... more) {
    all(event('O'), directory(1, "ACME"), directory(2, "WXYZ"), event('S'), event('Q'), added(1, "ACME", 7, 'B', 100), added(2, "WXYZ", 8, 'S', 50), more...);
  }
  template <class... T>
  void all(const T&... m) {
    ((first.empty() ? void(first = take(raw(m))) : void()), ...);
  }
};

int books() {
  auto cancelled = [](u64 locate, u64 ref, u64 n) { return with(make<Cancelled>(locate, 1), [&](auto& m) { m.order = ref, m.shares = n; }); };
  auto deleted = [](u64 locate, u64 ref) { return with(make<Deleted>(locate, 1), [&](auto& m) { m.order = ref; }); };
  auto replaced = [](u64 locate, u64 ref, u64 now, u64 n) { return with(make<Replaced>(locate, 1), [&](auto& m) { m.order = ref, m.new_order = now, m.shares = n, m.price = 20000; }); };
  auto broken = [](u64 locate, u64 match) { return with(make<BrokenTrade>(locate, 1), [&](auto& m) { m.match = match; }); };
  auto at_price = [](u64 ref, u64 n, u64 match, char print) { return with(make<ExecutedAtPrice>(1, 1), [&](auto& m) { m.order = ref, m.shares = n, m.match = match, m.printable = print, m.price = 1; }); };
  auto cross = [](u64 n, u64 match) { return with(make<CrossTrade>(1, 1), [&](auto& m) { m.stock = "ACME", m.shares = n, m.match = match, m.cross = 'O'; }); };
  auto hidden = [](u64 n, u64 match) { return with(make<HiddenTrade>(1, 1), [&](auto& m) { m.stock = "ACME", m.side = 'B', m.shares = n, m.match = match; }); };
  auto ipo = [](u64 locate, const char* name) { return with(make<IpoQuotingPeriod>(locate, 1), [&](auto& m) { m.stock = name, m.qualifier = 'A'; }); };

  // One order through everything that can happen to it. The numbers are worked out by hand.
  Small d(executed(1, 7, 30, 1), at_price(7, 20, 2, 'Y'), at_price(7, 5, 3, 'N'), cancelled(1, 7, 15), replaced(1, 7, 9, 400), cancelled(1, 9, 100),
          deleted(2, 8), cross(1000, 4), broken(1, 1), broken(1, 3), ipo(0, "ACME"), ipo(1, "ACME"));
  SAME(d.first, "");
  const Day::Shares& s = d.shares();
  CHECK(s.added == 550 && s.executed == 55 && s.not_printed == 5 && s.cancelled == 115 && s.deleted == 50 && s.replaced == 30 && s.crossed == 1000 && s.broken == 30);
  CHECK(d.orders().size() == 1 && d.orders().at(9).left == 300 && d.orders().at(9).price == 20000 && !d.orders().at(9).sell && d.left() == 300);
  CHECK(d.odd().size() == 2 && d.odd().contains("type K with a stock number, which should be 0"));  // The other is the directory, which leaves most codes out here.
  SAME(d.finish(), "the day ends without its last event");
  // The last share takes the order off, whichever way it goes.
  CHECK(Small(executed(1, 7, 100, 1)).orders().size() == 1 && Small(cancelled(1, 7, 100)).orders().size() == 1);
  // A number may be used again once its order is gone. That is not looked at.
  SAME(Small(deleted(1, 7), added(1, "ACME", 7, 'B', 1)).first, "");

  SAME(Small(executed(1, 7, 101, 1)).first, "type E takes 101 shares from order 7, which has 100");
  SAME(Small(executed(1, 7, 60, 1), executed(1, 7, 41, 2)).first, "type E takes 41 shares from order 7, which has 40");
  SAME(Small(cancelled(1, 7, 101)).first, "type X takes 101 shares from order 7, which has 100");
  SAME(Small(executed(1, 6, 1, 1)).first, "type E names order 6, which is not on the book");
  SAME(Small(executed(1, 7, 100, 1), deleted(1, 7)).first, "type D names order 7, which is not on the book");
  SAME(Small(replaced(1, 7, 9, 1), deleted(1, 7)).first, "type D names order 7, which is not on the book");
  SAME(Small(replaced(1, 6, 9, 1)).first, "type U names order 6, which is not on the book");
  SAME(Small(replaced(1, 7, 8, 1)).first, "type U adds order 8, which is already on the book");
  SAME(Small(replaced(1, 7, 7, 1)).first, "type U adds order 7, which is already on the book");
  SAME(Small(replaced(1, 7, 9, 0)).first, "type U adds an order for no shares");
  SAME(Small(deleted(2, 7)).first, "type D has stock number 2, but order 7 is for number 1");
  SAME(Small(added(1, "ACME", 8, 'B', 1)).first, "type A adds order 8, which is already on the book");
  SAME(Small(added(1, "ACME", 9, 'B', 0)).first, "type A adds an order for no shares");
  SAME(Small(added(1, "ACME", 9, 'b', 1)).first, "type A is neither to buy nor to sell");
  SAME(Small(added(3, "ACME", 9, 'B', 1)).first, "type A names stock number 3, which is not in the directory");
  SAME(Small(added(0, "", 9, 'B', 1)).first, "type A names stock number 0, which is not in the directory");
  SAME(Small(added(2, "ACME", 9, 'B', 1)).first, "type A calls stock number 2 \"ACME\", but it is WXYZ");
  SAME(Small(directory(1, "NEW")).first, "type R calls stock number 1 \"NEW\", but it is ACME");
  SAME(Small(directory(3, "ACME")).first, "type R gives ACME number 3, but it has 1");
  SAME(Small(directory(0, "NEW")).first, "type R has no stock");
  SAME(Small(directory(1, "ACME")).first, "");
  SAME(Small(at_price(7, 1, 1, ' ')).first, "type C does not say if it counts as volume");
  SAME(Small(broken(1, 1)).first, "type B breaks match 1, which there never was");
  SAME(Small(executed(1, 7, 1, 1), broken(2, 1)).first, "type B breaks match 1 of another stock");
  SAME(Small(cross(~0ull, 1), cross(1, 2)).first, "type Q has more shares than can be counted");
  // All that is traded has to fit in one number, whichever way it was traded. Otherwise the broken shares would not.
  SAME(Small(cross(~0ull, 1), hidden(1, 2)).first, "type P has more shares than can be counted");
  SAME(Small(hidden(1, 1), cross(~0ull, 2)).first, "type Q has more shares than can be counted");
  SAME(Small(cross(~0ull, 1), at_price(7, 1, 2, 'Y')).first, "type C has more shares than can be counted");
  SAME(Small(cross(~0ull, 1), at_price(7, 1, 2, 'N'), cancelled(1, 7, 1), hidden(0, 3)).first, "");
  Small full(cross(~0ull - 5, 1), hidden(5, 2), executed(1, 7, 1, 3));
  SAME(full.first, "type E has more shares than can be counted");
  CHECK(full.shares().executed == 0 && full.orders().at(7).left == 100);
  SAME(full.take(raw(broken(1, 1))) + full.take(raw(broken(1, 2))), "");
  CHECK(full.shares().broken == ~0ull);
  SAME(Small(ipo(0, "NONE")).first, "type K names NONE, which is not in the directory");
  SAME(Small(cancelled(1, 7, 0), executed(1, 7, 0, 1)).first, "");
  SAME(Small(directory(3, "N\nW"), directory(3, "\x1b[2J")).first, "type R calls stock number 3 \"?[2J\", but it is N?W");
  SAME(Small(event('S')).first, "type S has event S out of order");
  SAME(Small(event('Q')).first, "type S has event Q out of order");
  SAME(Small(event('x')).first, "type S has an event that does not exist");
  SAME(Small(make<BreakerLevels>(1, 1)).first, "type V has stock number 1, but is about no stock");
  SAME(Small(event('M'), event('E'), deleted(1, 7), event('C')).finish(), "");
  SAME(Small(event('C'), deleted(1, 7)).first, "type D comes after the event that ends the day");
  Day early;
  SAME(early.take(raw(directory(1, "ACME"))), "type R comes before the event that starts the day");
  Day late;
  SAME(late.take(raw(event('S'))), "type S has event S out of order");
  SAME(Day().take(""), "a message with no bytes");
  SAME(Day().take("a"), "type a does not exist");
  SAME(Day().take(std::string_view("\0", 1)), "type number 0 does not exist");
  SAME(Day().take("S"), "type S has 12 bytes, not 1");

  // Odd, but no reason to stop.
  auto later = added(1, "ACME", 9, 'B', 1);
  later.head.time = 86'400'000'000'000;
  Small odd(executed(1, 7, 1, 1), executed(1, 7, 1, 1), broken(1, 1), broken(1, 1), later, deleted(1, 9), event('E'), added(1, "ACME", 10, 'B', 1), executed(1, 10, 1, 2));
  SAME(odd.first, "");
  for (const char* what : {"match number used before", "trade broken twice", "time after midnight", "time before that of an earlier message", "new order outside system hours", "trade outside system hours"})
    CHECK(odd.odd().contains(what));
  CHECK(odd.odd().at("match number used before").first == 9 && odd.odd().at("time after midnight").first == 12 && odd.odd().at("time before that of an earlier message").count == 4);
  return 0;
}

// What a command prints, both ways, and how it ended.
std::pair<int, std::string> run(const std::string& command) {
  FILE* p = popen((command + " 2>&1").c_str(), "r");
  if (!p) return {-1, ""};
  std::string out;
  char b[4096];
  for (size_t n; (n = fread(b, 1, sizeof b, p)) > 0;) out.append(b, n);
  const int how = pclose(p);
  return {WIFEXITED(how) ? WEXITSTATUS(how) : -1, out};
}
struct Dir {
  std::string path;
  Dir() {
    char t[] = "/tmp/flux-prices-XXXXXX";
    path = mkdtemp(t);
  }
  ~Dir() { std::filesystem::remove_all(path); }
};
std::string slurp(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return "";
  std::string s;
  char b[4096];
  for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
  fclose(f);
  return s;
}
void spill(const std::string& path, std::string_view s) {
  FILE* f = fopen(path.c_str(), "wb");
  fwrite(s.data(), 1, s.size(), f);
  fclose(f);
}
std::vector<std::string> split(std::string_view file) {
  std::vector<std::string> all;
  std::string_view m;
  while (size_t n = first_in_file(file, m)) all.emplace_back(m), file.remove_prefix(n);
  return all;
}
std::string join(const std::vector<std::string>& all) {
  std::string out;
  for (auto& m : all) add_to_file(out, m);
  return out;
}

int made_up_days() {
  Dir dir;
  const std::string day = dir.path + "/day", want = dir.path + "/want", tool = "'" + folder + "/itch_tool' ";
  for (const char* size : {"--seed 1", "--seed 2 --rare yes", "--seed 3 --stocks 4 --orders 0", "--seed 4 --stocks 200 --orders 5000"}) {
    SAME(run("python3 tests/make_itch_day.py " + day + " --totals " + want + " " + size).second, "");
    auto [code, printed] = run(tool + "--strict yes --file " + day);
    SAME(printed, slurp(want));
    CHECK(code == 0);
    CHECK(run("cat " + day + " | " + tool) == std::pair(0, printed));  // From a pipe, as from gzip.
    CHECK(run("gzip -c " + day + " | gzip -dc | " + tool) == std::pair(0, printed));
    const std::string file = slurp(day);
    CHECK(join(split(file)) == file);
  }
  SAME(run("python3 tests/make_itch_day.py " + day + " --seed 4 --stocks 200 --orders 5000").second, "");
  const std::string again = slurp(day);
  run("python3 tests/make_itch_day.py " + day + " --seed 4 --stocks 200 --orders 5000");
  CHECK(slurp(day) == again && split(again).size() > 5000);

  // Still packed.
  run("gzip -f " + day);
  auto [code, printed] = run(tool + "--file " + day + ".gz");
  CHECK(code == 1 && printed.find("still packed") != printed.npos);

  // One message changed. The tool has to give its number and its place, counted here by hand.
  auto all = split(again);
  size_t at = 0, place = 0;
  while (all[at][0] != 'E') place += 2 + all[at++].size();
  auto stops = [&](const std::string& what) {
    spill(day, join(all));
    auto [ended, text] = run(tool + "--file " + day);
    const std::string end = "itch_tool: message " + std::to_string(at + 1) + ", at byte " + std::to_string(place) + ": " + what;
    if (ended == 1 && text.find(end) != text.npos) return true;
    return fprintf(stderr, "%s\nshould end with\n%s\n", text.c_str(), end.c_str()), false;
  };
  const std::string good = all[at];
  all[at].replace(19, 4, hex("ffffffff"));
  CHECK(stops("type E takes 4294967295 shares from order "));
  all[at] = good, all[at].replace(11, 8, 8, '\xff');
  CHECK(stops("type E names order 18446744073709551615, which is not on the book"));
  all[at] = good.substr(0, 30);
  CHECK(stops("type E has 31 bytes, not 30"));
  all[at] = "Z";
  CHECK(stops("type Z does not exist"));
  all[at] = "";  // The mark for the end, in the middle. What is wrong is behind it.
  spill(day, join(all));
  auto [ended, text] = run(tool + "--file " + day);
  CHECK(ended == 1 && text.find("at byte " + std::to_string(place + 2) + ": there is more after the end mark") != text.npos);
  return 0;
}

// A file cut at every byte is never taken for a whole day, and never read past its end.
int cut_files() {
  Dir dir;
  SAME(run("python3 tests/make_itch_day.py " + dir.path + "/day --stocks 4 --orders 20 --rare yes").second, "");
  const std::string file = slurp(dir.path + "/day");
  CHECK(file.size() > 5000);
  auto read_all = [](std::string_view bytes) -> std::string {
    FILE* f = tmpfile();
    fwrite(bytes.data(), 1, bytes.size(), f);
    rewind(f);
    FileReader r(f);
    Day day;
    std::string_view m;
    auto got = r.next(m);
    std::string wrong;
    for (; got == r.Message && wrong.empty(); got = r.next(m)) wrong = day.take(m);
    fclose(f);
    return !wrong.empty() ? wrong : got == r.End ? day.finish() : got == r.Cut ? "cut at " + std::to_string(r.place()) : "more at " + std::to_string(r.place());
  };
  SAME(read_all(file), "");
  SAME(read_all(file + std::string(2, '\0')), "");  // With the mark for the end.
  SAME(read_all(file + std::string(1, '\0')), "cut at " + std::to_string(file.size()));
  SAME(read_all(file + std::string(3, '\0')), "more at " + std::to_string(file.size() + 2));
  size_t begins = 0;  // Where the message that is cut begins.
  for (size_t n = 0; n < file.size(); n++) {
    const size_t next = begins + 2 + size_t(u8(file[begins])) * 256 + u8(file[begins + 1]);
    if (n == next) begins = next;
    SAME(read_all(std::string_view(file).substr(0, n)), n == begins ? "the day ends without its last event" : "cut at " + std::to_string(begins));
  }
  // Messages as long as a length can say, across the reader's pieces.
  std::string large;
  for (int i = 0; i < 20; i++) add_to_file(large, std::string(65535, char('a' + i)));
  FILE* f = tmpfile();
  fwrite(large.data(), 1, large.size(), f);
  rewind(f);
  FileReader r(f);
  std::string_view m;
  for (int i = 0; i < 20; i++) CHECK(r.next(m) == r.Message && m == std::string(65535, char('a' + i)) && r.place() == size_t(i) * 65537);
  CHECK(r.next(m) == r.End && r.place() == large.size());
  fclose(f);
  return 0;
}

struct Listener : mold::Receiver {
  using Receiver::Receiver;
  std::vector<std::string> got;
  u64 first = 0;
  bool in_order = true;
  void on_message(u64 n, std::string_view m) override {
    if (got.empty()) first = n;
    in_order &= n == first + got.size();
    got.emplace_back(m);
  }
};

int packets() {
  using namespace mold;
  const Session s("  20261225");
  // By hand: name, number 258, two messages of 3 and 0 bytes.
  const std::string two = hex("'  20261225' 0000000000000102 0002 0003 'abc' 0000");
  Writer w(s, 258);
  CHECK(w.packet() == hex("'  20261225' 0000000000000102 0000") && w.packet() == heartbeat(s, 258));
  CHECK(w.add("abc") && w.add("") && w.count() == 2 && w.packet() == two);
  CHECK(end_of_session(s, 258) == hex("'  20261225' 0000000000000102 ffff"));
  CHECK(question(s, 0x0102030405060708, 0x090a) == hex("'  20261225' 0102030405060708 090a"));
  Header h;
  CHECK(read_header(two, h) && h.session == s && h.first == 258 && h.count == 2);
  std::vector<std::pair<u64, std::string>> got;
  each_message(two, h, [&](u64 n, std::string_view m) { got.emplace_back(n, m); });
  CHECK((got == std::vector<std::pair<u64, std::string>>{{258, "abc"}, {259, ""}}));
  // Every cut, and every other count, is damage. But for a count of 0 or 65,535 a packet has no messages.
  for (size_t n = 0; n < two.size(); n++) {
    const std::vector<char> exact(two.begin(), two.begin() + long(n));
    CHECK(!read_header({exact.data(), exact.size()}, h));
  }
  CHECK(!read_header(two + "x", h) && !read_header(heartbeat(s, 1) + "x", h) && !read_header(end_of_session(s, 1) + "x", h));
  for (u32 count = 0; count < 65536; count++) {
    std::string p = two;
    p[18] = char(count >> 8), p[19] = char(count);
    CHECK(read_header(p, h) == (count == 2));
  }
  // Numbers that do not exist.
  CHECK(!read_header(heartbeat(std::string_view("SESSION\0\0\0", 10), 1), h) && read_header(heartbeat("A b", 1), h));
  CHECK(read_header(heartbeat(s, ~0ull), h) && !read_header(hex("'  20261225' ffffffffffffffff 0001 0000"), h));

  // Only what fits whole. 20 bytes, then 2 and the message each.
  Writer full(s, 1, 20 + 12 + 12);
  CHECK(full.add("0123456789") && !full.add("0123456789a") && full.add("0123456789") && !full.add("") && full.packet().size() == 44);
  Writer most(s, 1, 1 << 20);
  for (int i = 0; i < 65534; i++) CHECK(most.add(""));
  CHECK(!most.add("") && most.count() == 65534);  // One more would mean the end.
  CHECK(!Writer(s, 1, 1 << 20).add(std::string(65536, 'x')) && Writer(s, 1, 1 << 20).add(std::string(65535, 'x')));

  // Questions. The server has messages 3 to 9, each its number five times.
  auto get = [](u64 n) { return std::string(5, char('0' + n)); };
  std::string out;
  auto ask = [&](const std::string& q, size_t most_bytes = 20 + 3 * 7) { return answer(out, q, s, 3, 10, get, most_bytes); };
  CHECK(ask(question(s, 4, 2)) && out == hex("'  20261225' 0000000000000004 0002 0005 '44444' 0005 '55555'"));
  CHECK(ask(question(s, 4, 5)) && out.size() == 41 && out[19] == 3);
  CHECK(ask(question(s, 9, 65535)) && out == hex("'  20261225' 0000000000000009 0001 0005 '99999'"));
  CHECK(!ask(question(s, 2, 5)) && !ask(question(s, 10, 1)) && !ask(question(s, 0, 1)) && !ask(question(s, ~0ull, 9)) && !ask(question(s, 4, 0)));
  CHECK(!ask(question("20261225", 4, 2)) && !ask(question(s, 4, 2), 26) && ask(question(s, 4, 2), 27));
  CHECK(!ask(question(s, 4, 2).substr(1)) && !ask(question(s, 4, 2) + "x") && !ask(""));
  return 0;
}

int listening() {
  using namespace mold;
  using Got = Receiver::Got;
  const Session s("A"), other("B");
  auto packet = [&](u64 first, std::initializer_list<const char*> all, Session name = "A") {
    Writer w(name, first);
    for (auto m : all) w.add(m);
    return w.packet();
  };
  Listener l(10, 100);
  CHECK(l.receive(packet(1, {"1", "2"}), 0) == Got::Used && l.receive(packet(1, {"1", "2"}), 0) == Got::Old);  // Line A, then line B.
  CHECK(l.session() == s && l.receive(packet(3, {"x"}, other), 0) == Got::OtherSession && l.receive("x", 0) == Got::Damaged);
  CHECK(l.due() == l.kNever && l.ask(1000).empty());
  // Message 3 is lost on one line. The other brings it before it is time to ask.
  CHECK(l.receive(packet(4, {"4"}), 1000) == Got::Held && l.due() == 1010 && l.ask(1009).empty());
  CHECK(l.receive(packet(3, {"3"}), 1005) == Got::Used && l.next() == 5 && l.due() == l.kNever);
  // Lost on both. A heartbeat tells of it.
  CHECK(l.receive(heartbeat(s, 5), 2000) == Got::Old && l.due() == l.kNever && l.receive(heartbeat(s, 8), 2000) == Got::Old);
  CHECK(l.ask(2010) == question(s, 5, 3) && l.ask(2109).empty() && l.ask(2110) == question(s, 5, 3));
  // The answer has room for only one. The rest is asked for at once.
  CHECK(l.receive(packet(5, {"5"}), 2120) == Got::Used && l.ask(2120) == question(s, 6, 2));
  // Two holes: only the first is asked for, up to what is already here.
  CHECK(l.receive(packet(7, {"7"}), 2121) == Got::Held && l.receive(packet(9, {"9"}), 2121) == Got::Held && l.ask(2220) == question(s, 6, 1));
  CHECK(l.receive(packet(6, {"6", "7", "8"}), 2221) == Got::Used && l.next() == 10);  // Part new, part known.
  // The end. What is missing can still be asked for.
  CHECK(l.receive(end_of_session(s, 11), 3000) == Got::Old && !l.finished() && l.ask(3010) == question(s, 10, 1));
  CHECK(l.receive(packet(10, {"10", "11"}), 3011) == Got::AfterEnd && l.receive(end_of_session(s, 10), 3011) == Got::AfterEnd && l.receive(end_of_session(s, 12), 3011) == Got::AfterEnd);
  CHECK(l.receive(packet(10, {"10"}), 3012) == Got::Used && l.finished() && l.receive(end_of_session(s, 11), 3013) == Got::Old && l.heard() == 3013);
  CHECK(l.in_order && l.got == (std::vector<std::string>{"1", "2", "3", "4", "5", "6", "7", "8", "9", "10"}));
  // A program that starts again knows its session and where it was.
  Listener back(10, 100, 5, s);
  CHECK(back.receive(packet(1, {"x"}, other), 0) == Got::OtherSession && back.receive(packet(4, {"4", "5"}), 0) == Got::Used && back.got == std::vector<std::string>{"5"} && back.first == 5);
  // A liar far ahead. What comes in order is still used, and the memory has a limit.
  Listener lied(10, 100);
  std::string piece(1000, 'x');
  for (u64 i = 0; i < 10000; i++) lied.receive(packet(1'000'000 - i, {piece.c_str()}), 0);
  CHECK(lied.held() == 4194);  // 4 MiB of them.
  CHECK(lied.receive(packet(1, {"1"}), 0) == Got::Used && lied.next() == 2);
  Listener empty(10, 100);
  for (u64 i = 0; i < 70000; i++) empty.receive(packet(2 + i, {""}), 0);
  CHECK(empty.held() == 65536);
  CHECK(empty.receive(packet(1, {"1"}), 0) == Got::Used && empty.next() == 65538);  // The lowest were kept.
  lied.receive(heartbeat(s, ~0ull), 0);
  CHECK(lied.ask(20) == question(s, 2, 65534));

  // Two lines that lose, double and mix up packets, and a server that answers questions
  // with what fits, or not at all. Everybody has to end with everything.
  u64 asked = 0;
  for (u64 seed = 1; seed <= 300; seed++) {
    std::mt19937_64 rnd(seed);
    const u64 total = rnd() % 400, loss = rnd() % 60;
    auto text = [&](u64 n) { return std::string(n * 7 % 50, char('a' + n % 26)) + std::to_string(n); };
    Listener x(rnd() % 30, 40);
    std::deque<std::pair<i64, std::string>> way;  // When it arrives, and what.
    auto send = [&](i64 now, const std::string& p) {
      for (int line = 0; line < 2; line++)
        for (int copies = rnd() % 100 < loss ? 0 : 1 + (rnd() % 20 == 0); copies--;) way.emplace_back(now + 1 + i64(rnd() % 30), p);
    };
    u64 next = 1;
    i64 now = 0;
    for (; !x.finished(); now++) {
      CHECK(now < 200'000);
      if (next <= total && rnd() % 3 == 0) {
        Writer p(s, next, 200);
        for (u64 want = 1 + rnd() % 6; want-- && next <= total && p.add(text(next));) next++;
        send(now, p.packet());
      }
      if (now % 50 == 0) send(now, next > total ? end_of_session(s, next) : heartbeat(s, next));
      for (size_t i = way.size(); i--;)
        if (way[i].first <= now) {
          const std::string p = way[i].second;
          way.erase(way.begin() + long(i));
          CHECK(x.receive(p, now) != Got::Damaged);
        }
      const bool due = x.due() <= now;
      const std::string q = x.ask(now);
      CHECK(due == !q.empty());
      std::string a;
      if (!q.empty() && ++asked && rnd() % 100 >= loss && answer(a, q, s, 1, next, text, 150)) way.emplace_back(now + 5, a);
    }
    CHECK(x.in_order && x.got.size() == total && (!total || x.first == 1));
    for (u64 n = 1; n <= total; n++) CHECK(x.got[n - 1] == text(n));
  }
  CHECK(asked > 100);  // Or this tried nothing.
  return 0;
}
}  // namespace

int main(int, char** argv) {
  folder = std::filesystem::path(argv[0]).parent_path();
  if (folder.empty()) folder = ".";
  const std::pair<const char*, int (*)()> tests[] = {{"fields", fields}, {"every_message", every_message}, {"codes", codes}, {"books", books},
                                                     {"made_up_days", made_up_days}, {"cut_files", cut_files}, {"packets", packets}, {"listening", listening}};
  int bad = 0;
  for (auto [name, test] : tests) {
    const int failed = test();
    printf("%-14s %s\n", name, failed ? "FAILED" : "ok");
    bad |= failed;
  }
  return bad;
}
