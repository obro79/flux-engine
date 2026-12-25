// The rules of src/day/translate.hpp, one small day at a time: which lines our exchange
// gets for some of Nasdaq's messages, and in which box each message ends.
#include <cstdlib>
#include <filesystem>
#include <unistd.h>

#include "day/translate.hpp"
using namespace flux;
using namespace flux::day;

#define CHECK(x) \
  do { \
    if (!(x)) fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), exit(1); \
  } while (0)

namespace {
constexpr u32 kDollar = 10'000;

struct Tape {
  TapeHead head;
  std::vector<TapeLine> lines;
  std::vector<TapeTrade> trades;
};

// Writes messages for one stock, and takes them through a translator with a tape.
struct Small {
  std::string path = std::filesystem::temp_directory_path() / ("day_rules." + std::to_string(getpid()));
  TapeWriter writer{path, From::MadeUp, kTicks};
  Translator day{&writer};
  std::vector<Difference> found;
  u64 now = 1000;

  explicit Small(bool start = true, char state = 'T') {
    day.different = [this](const Difference& d) { found.push_back(d); };
    auto r = itch::make<itch::StockDirectory>(1, now);
    r.stock = "ABC";
    give(r);
    if (start) day.start();
    trading(state);
  }
  template <class T>
  void give(const T& m) { day.take(nasdaq::raw(m)); }
  void trading(char state) {
    auto h = itch::make<itch::TradingAction>(1, now);
    h.stock = "ABC", h.state = state, h.reason = "";
    give(h);
  }
  void add(u64 ref, char side, u32 shares, u32 price) {
    auto a = itch::make<itch::AddOrder>(1, ++now);
    a.order = ref, a.side = side, a.shares = shares, a.stock = "ABC", a.price = price;
    give(a);
  }
  void trade(u64 ref, u32 shares, bool same_time = false) {
    auto e = itch::make<itch::Executed>(1, now += !same_time);
    e.order = ref, e.shares = shares, e.match = 1;
    give(e);
  }
  void trade_at(u64 ref, u32 shares, u32 price, char printable = 'Y') {
    auto c = itch::make<itch::ExecutedAtPrice>(1, ++now);
    c.order = ref, c.shares = shares, c.match = 1, c.printable = printable, c.price = price;
    give(c);
  }
  void less(u64 ref, u32 shares) {
    auto x = itch::make<itch::Cancelled>(1, ++now);
    x.order = ref, x.shares = shares;
    give(x);
  }
  void remove(u64 ref) {
    auto d = itch::make<itch::Deleted>(1, ++now);
    d.order = ref;
    give(d);
  }
  void replace(u64 ref, u64 with, u32 shares, u32 price) {
    auto u = itch::make<itch::Replaced>(1, ++now);
    u.order = ref, u.new_order = with, u.shares = shares, u.price = price;
    give(u);
  }
  // Ends the day. Everything has to fit, whatever happened.
  Tape end() {
    CHECK(day.compare() == "");
    CHECK(day.count(Ours) == 0 && day.count(MovedWrong) == 0);
    writer.finish();
    Tape t;
    FILE* f = fopen(path.c_str(), "rb");
    CHECK(f && fread(&t.head, sizeof t.head, 1, f) == 1);
    CHECK(t.head.magic == kTapeMagic && t.head.ticks == kTicks && t.head.zero == 0);
    t.lines.resize(t.head.lines), t.trades.resize(t.head.trades);
    CHECK(fread(t.lines.data(), sizeof(TapeLine), t.lines.size(), f) == t.lines.size());
    CHECK(fread(t.trades.data(), sizeof(TapeTrade), t.trades.size(), f) == t.trades.size());
    CHECK(fgetc(f) == EOF);
    fclose(f);
    remove_file();
    u32 crc = crc32(t.lines.data(), t.lines.size() * sizeof(TapeLine));
    CHECK(crc32(t.trades.data(), t.trades.size() * sizeof(TapeTrade), crc) == t.head.crc);
    u64 standing = 0, want = 0;
    i64 due = 0;
    for (auto& l : t.lines) {
      standing += !l.due;
      CHECK(l.due >= due && l.want == want);
      due = l.due, want += l.wants;
    }
    CHECK(standing == t.head.standing && want == t.head.trades);
    return t;
  }
  void remove_file() { std::filesystem::remove(path); }
};

bool is(const TapeLine& l, Act act, u8 side, u32 price, u32 qty, u32 target) {
  return l.act == u8(act) && l.side == side && l.price == price && l.qty == qty && l.target == target && l.stock == 1;
}

void one_order_that_takes_many() {
  Small s;
  s.add(1, 'S', 100, 10 * kDollar), s.add(2, 'S', 200, 10 * kDollar), s.add(3, 'S', 300, 11 * kDollar);
  s.trade(1, 100), s.trade(2, 200, true), s.trade(3, 50, true);  // One time: one order.
  s.trade(3, 50), s.trade(3, 50);                                // Two times: two.
  Tape t = s.end();
  CHECK(s.day.count(Same) == 5 && s.found.empty() && t.lines.size() == 6);
  CHECK(is(t.lines[3], Act::Ioc, 0, 11 * kDollar, 350, 0) && t.lines[3].wants == 3);
  CHECK(t.trades[0].line == 1 && t.trades[1].line == 2 && t.trades[2].line == 3 && t.trades[2].qty == 50);
  CHECK(t.lines[4].wants == 1 && t.lines[5].wants == 1);
  for (int i = 0; i < 3; i++) CHECK(t.lines[size_t(i)].trader <= s.day.makers);
  for (int i = 3; i < 6; i++) CHECK(t.lines[size_t(i)].trader > s.day.makers);
}
void no_more_than_one_command_may() {
  Small s;
  for (u64 i = 1; i <= kMaxTrades + 5; i++) s.add(i, 'B', 10, kDollar);
  s.now++;
  for (u64 i = 1; i <= kMaxTrades + 5; i++) s.trade(i, 10, true);
  Tape t = s.end();
  CHECK(s.day.count(Same) == kMaxTrades + 5 && t.lines.size() == kMaxTrades + 7);
  CHECK(t.lines[kMaxTrades + 5].wants == kMaxTrades && t.lines[kMaxTrades + 6].wants == 5);
}
void a_replaced_order_goes_to_the_back() {
  Small s;
  s.add(1, 'B', 100, 5 * kDollar), s.add(2, 'B', 100, 5 * kDollar);
  s.replace(1, 3, 100, 5 * kDollar);  // Nothing changed, and still it is last now.
  s.trade(2, 100), s.trade(3, 40);
  s.replace(3, 4, 70, 6 * kDollar);  // 40 of it traded, so our exchange has to be told 110.
  s.trade(4, 70);
  Tape t = s.end();
  CHECK(s.day.count(Same) == 3 && s.found.empty() && t.lines.size() == 8);
  CHECK(is(t.lines[2], Act::Cancel, 0, 0, 0, 1) && is(t.lines[3], Act::PostOnly, 0, 5 * kDollar, 100, 0));
  CHECK(is(t.lines[6], Act::Replace, 0, 6 * kDollar, 110, 4));
  CHECK(t.trades[2].line == 7 && t.trades[2].qty == 70);  // It is known by the line that replaced it.
}
void fewer_shares_keep_the_place() {
  Small s;
  s.add(1, 'B', 100, 5 * kDollar), s.add(2, 'B', 100, 5 * kDollar);
  s.trade(1, 10), s.less(1, 30), s.trade(1, 60), s.trade(2, 1), s.remove(2);
  Tape t = s.end();
  CHECK(s.day.count(Same) == 3 && s.day.count(Moved) == 4 && s.found.empty());
  CHECK(is(t.lines[3], Act::Replace, 0, 5 * kDollar, 70, 1) && is(t.lines[6], Act::Cancel, 0, 0, 0, 2));
  CHECK(s.day.resting() == 0);
}
void out_of_line_is_different() {
  Small s;
  s.add(1, 'S', 100, 7 * kDollar), s.add(2, 'S', 100, 7 * kDollar), s.add(3, 'S', 100, 8 * kDollar);
  s.trade(2, 30);  // Not the oldest.
  s.trade(3, 30);  // Not the best price.
  s.trade(1, 100), s.trade(2, 70), s.trade(3, 70);  // And after that all is as before.
  Tape t = s.end();
  // Our exchange only takes the shares off. So one that does all right trades as the tape expects.
  CHECK(is(t.lines[3], Act::Replace, 1, 7 * kDollar, 70, 2) && is(t.lines[4], Act::Replace, 1, 8 * kDollar, 70, 3));
  CHECK(t.trades.size() == 3 && t.trades[1].line == 4 && t.trades[2].line == 5);
  CHECK(s.day.count(Different) == 2 && s.day.count(Same) == 3);
  CHECK(s.found[0].cause == Older && s.found[0].order == 2 && s.found[0].first == 1 && s.found[0].ahead == 1);
  CHECK(s.found[1].cause == BetterPrice && s.found[1].order == 3 && s.found[1].ahead == 2);
}
void out_of_line_inside_one_order() {  // All with one time. Only the middle one is wrong.
  Small s;
  for (u64 i = 1; i <= 4; i++) s.add(i, 'S', 100, 7 * kDollar);
  s.trade(1, 100), s.trade(3, 100, true), s.trade(2, 100, true), s.trade(4, 100, true);
  s.end();
  CHECK(s.day.count(Different) == 1 && s.day.count(Same) == 3 && s.found[0].order == 3);
}
void the_file_may_say_why() {
  Small s;
  s.add(9, 'B', 100, 7 * kDollar), s.add(5, 'B', 100, 7 * kDollar), s.add(12, 'B', 100, 7 * kDollar);
  s.trade(5, 100);                          // Has a lower number than the one before it.
  s.trade_at(12, 100, 7 * kDollar + 100);   // Bought for a cent more than it showed.
  s.trade_at(9, 50, 7 * kDollar + 100);     // This one was first anyway.
  s.trade_at(9, 50, 7 * kDollar);           // An ordinary trade in the other message.
  s.end();
  CHECK(s.found.size() == 2 && s.found[0].cause == ShownLate && s.found[1].cause == BetterHidden);
  CHECK(s.day.count(Different) == 2 && s.day.count(SameOther) == 1 && s.day.count(Same) == 1);
}
void a_better_price_has_to_beat_all() {
  Small s;
  s.add(1, 'S', 100, 7 * kDollar), s.add(2, 'S', 100, 7 * kDollar + 300), s.add(3, 'S', 100, 7 * kDollar + 300);
  s.trade_at(3, 10, 7 * kDollar + 100);  // Better than it showed, but order 1 was still better.
  s.trade_at(3, 10, 7 * kDollar - 100);
  s.end();
  CHECK(s.found.size() == 2 && s.found[0].cause == BetterPrice && s.found[1].cause == BetterHidden);
}
void nothing_is_sent_while_a_stock_is_halted() {
  Small s;
  s.add(1, 'B', 100, 5 * kDollar), s.add(2, 'B', 100, 5 * kDollar);
  s.trading('H');
  s.add(3, 'S', 100, 4 * kDollar), s.add(4, 'S', 100, 6 * kDollar), s.add(5, 'S', 50, 6 * kDollar);
  s.replace(1, 6, 100, 5 * kDollar);  // Our exchange loses it for now.
  s.remove(2);
  s.trade_at(3, 100, 4 * kDollar + 5000, 'N'), s.trade_at(6, 20, 4 * kDollar + 5000, 'N');  // The cross.
  CHECK(s.day.resting() == 0);
  s.trading('T');
  CHECK(s.day.resting() == 3);
  s.trade(4, 100), s.trade(5, 50), s.trade(6, 80);
  Tape t = s.end();
  CHECK(s.day.count(HeldHalt) == 4 && s.day.count(InCross) == 2 && s.day.count(Same) == 3 && s.found.empty());
  CHECK(s.day.sent_later == 3 && t.lines.size() == 10);
}
void executions_in_a_halt_are_not_compared() {
  Small s;
  s.add(1, 'B', 100, 5 * kDollar), s.trading('P'), s.trade(1, 60);
  s.end();
  CHECK(s.day.count(WhileHalted) == 1 && s.day.count(Same) + s.day.count(Different) == 0);
}
void bids_that_meet_asks_wait() {
  Small s;
  s.add(1, 'S', 100, 5 * kDollar), s.add(2, 'B', 100, 5 * kDollar), s.add(3, 'B', 100, 4 * kDollar);
  CHECK(s.day.resting() == 1 && s.day.count(HeldCrossed) == 2);
  s.trade(2, 10);  // Our exchange never had it. That does count.
  s.remove(1);
  CHECK(s.day.resting() == 2);
  s.trade(2, 90), s.trade(3, 100);
  s.end();
  CHECK(s.found.size() == 1 && s.found[0].cause == Crossed && s.day.count(Same) == 2);
}
void prices_we_do_not_take_and_parts_of_a_cent() {
  Small s;
  s.add(1, 'S', 100, 1'999'999'900), s.add(2, 'S', 100, 5001), s.add(3, 'S', 100, 6000);
  s.trade(2, 50), s.less(2, 10), s.replace(1, 4, 100, 1'999'999'800), s.remove(4);
  s.end();
  CHECK(s.day.count(Far) == 3 && s.day.count(SameParts) == 1 && s.day.count(MovedParts) == 2 && s.day.count(Moved) == 1);
  Small u;  // From out of range into it, and back.
  u.add(1, 'S', 100, 1'999'999'900), u.replace(1, 2, 100, 9 * kDollar), u.trade(2, 10), u.replace(2, 3, 90, 1'999'999'900);
  u.end();
  CHECK(u.day.count(Far) == 2 && u.day.count(Same) == 1 && u.day.resting() == 0);
}
void a_tape_begins_with_who_waits() {
  Small s(false);
  s.add(1, 'B', 100, 5 * kDollar), s.add(2, 'B', 100, 5 * kDollar), s.add(3, 'S', 100, 6 * kDollar);
  s.trade(1, 40), s.replace(2, 4, 100, 5 * kDollar), s.trade(4, 10);  // Before the start nothing is judged.
  s.day.start();
  s.trade(1, 60), s.trade(4, 90), s.trade(3, 100);
  Tape t = s.end();
  CHECK(t.head.standing == 3 && t.lines.size() == 6 && s.day.count(Same) == 3 && s.found.empty());
  CHECK(is(t.lines[0], Act::PostOnly, 0, 5 * kDollar, 60, 0) && is(t.lines[1], Act::PostOnly, 0, 5 * kDollar, 90, 0));
  CHECK(t.lines[2].due == 0 && t.lines[3].due == i64(s.now - 2) && t.head.first == t.lines[3].due && t.head.last == i64(s.now));
}
void a_wrong_file_is_refused() {
  auto refused = [](auto f) {
    Small s;
    s.add(1, 'B', 100, 5 * kDollar);
    bool no = false;
    try {
      f(s);
    } catch (const std::exception&) {
      no = true;
    }
    return no;
  };
  CHECK(refused([](Small& s) { s.trade(2, 10); }));
  CHECK(refused([](Small& s) { s.trade(1, 101); }));
  CHECK(refused([](Small& s) { s.trade(1, 0); }));
  CHECK(refused([](Small& s) { s.less(1, 101); }));
  CHECK(refused([](Small& s) { s.add(1, 'B', 100, 5 * kDollar); }));
  CHECK(refused([](Small& s) { s.add(2, 'X', 100, 5 * kDollar); }));
  CHECK(refused([](Small& s) { s.day.take("Q"); }));
  CHECK(refused([](Small& s) { s.day.take(std::string(40, 'z')); }));
  CHECK(!refused([](Small& s) { s.trade(1, 100); }));
}
}  // namespace

int main() {
  one_order_that_takes_many();
  no_more_than_one_command_may();
  a_replaced_order_goes_to_the_back();
  fewer_shares_keep_the_place();
  out_of_line_is_different();
  out_of_line_inside_one_order();
  the_file_may_say_why();
  a_better_price_has_to_beat_all();
  nothing_is_sent_while_a_stock_is_halted();
  executions_in_a_halt_are_not_compared();
  bids_that_meet_asks_wait();
  prices_we_do_not_take_and_parts_of_a_cent();
  a_tape_begins_with_who_waits();
  a_wrong_file_is_refused();
  puts("day_rules: ok");
}
