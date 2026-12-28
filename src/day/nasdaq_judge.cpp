// The judge of a day that was played in Nasdaq's published formats. It says the same words as
// judge.cpp, and shares with it the notes of what was sent, the stops and the faults.
//
//   nasdaq_judge --tape T --sent S --ready R --heard H --seen P0 --seen P1 --faults F --speed 1 --allow-ms 1000 --log D0 --log D1
//   nasdaq_judge  the same without --log: from outside, by what a trader and the public got, and nothing else
//
// It includes nothing from src/nasdaq. The formats are written down here once more, by the offsets
// of the documents, and so is what a line of the tape becomes in OUCH.
//
// With the logs, the order of everything is theirs. From outside nobody sees that order, but it is not
// needed: orders for different stocks never meet, and the player sends a line only when the one before
// it in the same stock is answered or came from the same connection. So for each stock the tape's own order is the
// right one, and what one stock did is one row of messages in each stream. Then these are the promises:
//
//   1  Outside: each line of the tape was done once, in the tape's order in its stock. It follows from 3.
//      With the logs: each account's messages are in there in the order they were sent, none is missing, and
//      one that was sent again changed nothing.
//   2  An account's answers come in the order in which it sent.
//   3  Every message of OUCH is the one that our own books give: accepted, replaced, executed, canceled.
//      Every field but the time and two numbers. Those have to agree in all streams.
//   4  The trades are the ones that the tape expects.
//   5  Every message of ITCH is the one that our own books give. And a book that is built from ITCH alone has
//      after each step the same shares and orders at each price that changed.
//   6  Both logs are the same, record by record, with the messages of clients in them. Only with the logs.
//   7  Bought = sold, for the same money, and so on, from the messages of OUCH alone.
//   8  As in judge.cpp.
//
// With the logs, each message also has to have the time that the log gives it.
//
// What is not checked, because the formats have no place for it: whether a follower knew that its prices
// were old. How long after the answer the price came is measured and printed. And from outside nobody sees what
// time it was in the exchange. There a time is compared with the other messages about the same thing, it may not
// go back, and if it stood still for long while messages came, the judge does not say KEPT. A clock that is
// wrong by the same all day is not noticed. in_words() says so.
//
// Three fields can be another number, and nobody outside can tell: the time in the answer to a question, as long as it
// stays between its neighbours, which channel that answer is about, if the next number is the same there, and
// when the first event of the prices was. tests/nasdaq_day.py names them, and says why.
#define JUDGE_WITHOUT_MAIN
#include <tuple>
#include <utility>

#include "judge.cpp"
#include "plain_ouch.hpp"

namespace flux::day {
// Numbers in both formats have the highest byte first.
inline u64 number(View m, size_t at, size_t size) {
  u64 n = 0;
  for (size_t i = 0; i < size; i++) n = n << 8 | u8(m[at + i]);
  return n;
}
struct NotedRow {  // Then the message, and zeros up to a multiple of 8.
  i64 when;
  u32 number;
  u16 who, size;
};
static_assert(sizeof(NotedRow) == 16);
struct Got {
  i64 when = 0;
  View m;
  u32 number = 0;  // In its stream.
  u64 row = 0;
};
struct Tail {  // What a client wrote follows its command in the log, in pieces of 46 bytes.
  char text[46];
  u16 magic;
};
static_assert(sizeof(Tail) == 48);
inline constexpr u16 kOutside = 0x3245, kTail = 0x3254;
enum Outside : u8 { kDay = 9, kList, kAccount, kOpenDay, kEndDay, kEnter, kRefuse, kSwap, kReduce, kQuery = 22 };

// A file of notes, read once from front to back. Somebody who wants the next message about one stock in one stream
// gets it, and what lies before it is kept for the others.
class Reader {
  View file_;
  size_t at_ = 0;
  u64 row_ = 0;
  i64 last_ = 0;
  std::unordered_map<u32, u32> next_;               // Of each stream.
  std::unordered_map<u32, std::deque<Got>> ready_;  // By stream and stock.
  size_t kept_ = 0;

 public:
  const char* what;
  Reader(View file, const char* w) : file_(file), what(w) {}
  static u32 key(u16 who, u16 stock) { return u32(who) << 16 | stock; }
  u64 rows() const { return row_; }
  size_t kept() const { return kept_; }
  const std::unordered_map<u32, std::deque<Got>>& left() const { return ready_; }
  // route(who, got) looks at each message when it comes, and says which stock it is about. 0: none.
  template <class Route>
  bool more(Route&& route) {
    NotedRow h;
    if (at_ + sizeof h > file_.size()) return false;
    memcpy(&h, file_.data() + at_, sizeof h);
    if (!h.when) {
      if (!all_zero(file_.substr(at_))) throw CannotJudge{std::string(what) + ": row " + text(row_ + 1) + " was never finished, and there are more"};
      return at_ = file_.size(), false;
    }
    if (h.when < last_) throw CannotJudge{std::string(what) + ": the times go back at row " + text(row_ + 1)};
    if (h.size > file_.size() - at_ - sizeof h) throw CannotJudge{std::string(what) + ": the notes end in the middle of a row"};
    last_ = h.when, row_++;
    const Got g{h.when, file_.substr(at_ + sizeof h, h.size), h.number, row_};
    at_ += sizeof h + ((h.size + 7u) & ~7u);
    u32& next = next_.try_emplace(h.who, 1).first->second;
    if (h.number != next) throw Broken{h.who ? 3 : 5, 0, std::string(what) + ": message " + text(h.number) + " came where " + text(next) + " belongs. Row " + text(row_)};
    next++;
    ready_[key(h.who, route(h.who, g))].push_back(g), kept_++;
    return true;
  }
  template <class Route>
  std::optional<Got> take(u16 who, u16 stock, Route&& route) {
    auto& q = ready_[key(who, stock)];  // References into the map stay good when it grows.
    while (q.empty())
      if (!more(route)) return {};
    const Got g = q.front();
    q.pop_front(), kept_--;
    return g;
  }
};

class NasdaqJudge : public Judge<PlainOuch> {
  struct Lane {  // One channel of one account.
    std::vector<u32> lines;  // Number n is lines[n - 1].
    size_t next = 0;         // Log: so many are in it.
  };
  struct Name {  // A number that was given to an order, and to whom.
    u16 trader;
    u64 id;
  };
  struct Sums {
    u64 open, filled;
  };
  struct Public {  // One who follows ITCH, and the book that the messages alone give.
    Reader in;
    u32 used = 0;  // Log: the last message that was compared.
    u64 newest = 0, trades = 0;  // Numbers of orders and trades only go up.
    u64 time = 0;
    std::optional<std::pair<i64, u64>> began;  // When the first message came, and the time in it.
    i64 heard = 0;                             // When the newest came.
    struct One {
      u16 stock;
      u8 side;
      u32 price;
      u64 open;
    };
    struct There {
      u64 shares = 0;
      u32 orders = 0;
    };
    std::unordered_map<u64, One> orders;
    std::map<std::array<u32, 3>, There> levels;
    std::map<u16, u64> listed;  // And when.
    std::set<u16> trading;
    std::optional<u64> opened;  // The time in the event that begins the day.
    std::string setup;  // The letters of the events so far.
    u64 missing = 0, missing_at = 0;  // So many never came. And when the first of them happened, if an answer told that.
    std::vector<i64> late;  // How long after the first answer about the same thing.
  };
  struct Expect {  // One message of ITCH that has to come.
    char type;
    u64 order, order2, match;
    u32 shares, price;
    u8 side;
  };

  const bool log_;
  std::unordered_map<u32, Lane> lanes_;  // By trader and channel.
  std::vector<u32> number_, order_;      // Of each line: its number, and the line whose number the order has.
  std::vector<Way> way_;
  std::vector<bool> only_wait_;
  u32 scale_ = 1;
  std::optional<Reader> told_;
  std::unordered_map<u16, u32> used_;      // Log: of each account, the last message that was compared.
  std::unordered_map<u16, std::array<u64, 4>> newest_;  // Of each account: the highest time and order number, when it had sent what was answered last, and the highest number of a trade.
  std::unordered_map<u64, u64> ref_;       // An order, by its owner and their number: the exchange's number for it.
  std::vector<u64> names_;                 // All of those, to see at the end that no two are the same, and none is missing.
  std::unordered_map<u64, Sums> sums_;
  u64 other_sold_ = 0;
  std::vector<Public> public_;
  std::vector<std::pair<i64, u32>> answers_;  // When, and to which line.
  std::vector<Expect> want_;
  struct Block {  // Outside: what one account was told about one line of the tape.
    u16 trader;
    bool own;  // The line is its own.
    u32 first, last, line, price;  // Numbers in its stream, and the first message of ITCH about the line. 0: none.
  };
  std::vector<Block> blocks_;
  struct Last {
    i64 when = 0;
    char letter = 0;
  };
  std::unordered_map<u16, Last> last_told_;    // The last message of each account.
  std::unordered_map<u16, u32> never_told_;    // Accounts that did not get a message, and the line it was about.
  i64 first_ = 0;  // When the first answer about the command at hand was heard.
  u64 t_ = 0;      // The time in the messages about it.
  i64 last_heard_at_ = 0;
  u64 unheard_ = 0, not_sent_ = 0, silent_ = 0;
  std::vector<u16> accounts_;  // Log: in the order in which they were made.
  bool open_ = false;
  std::unordered_map<u32, u32> named_;  // Of each lane, the highest number that an answer had.
  std::optional<u64> day_began_;        // Outside: the time in the first message of the accounts.
  // By how much our clock was at least ahead of the time in what we heard: in the answers to questions, and in all others.
  i64 question_ahead_ = INT64_MAX, ahead_ = INT64_MAX;
  struct DayClock {  // Log: what time it is in the messages. The last gateway said it, and the exchange's clock counts on from there.
    i64 wall = 0, at = 0, midnight = 0;
    u64 time = 0;
    bool day = false;
  } clock_;

 public:
  u64 again = 0, queries = 0, setup = 0, canceled_late = 0;
  std::array<u64, 128> letters{}, public_letters{};
  explicit NasdaqJudge(const Notes& notes) : Judge(notes), log_(!notes.logs.empty()) {}
  std::string times;  // What a follower saw of the time, for people.
  std::vector<i64> late() const { return public_.empty() ? std::vector<i64>{} : public_[0].late; }

  Verdict run() {
    try {
      read_tape(), read_lanes(), read_faults(), read_sent([&](u32 n) { return line(n).stock; });
      if (!notes_.seen) unknown("the notes of the price followers are missing. Say none if there were none");
      else for (View f : *notes_.seen) public_.push_back({.in = Reader(f, "a price follower"), .began = {}, .orders = {}, .levels = {}, .listed = {}, .trading = {}, .opened = {}, .setup = {}, .late = {}});
      told_.emplace(*notes_.heard, "what the accounts heard");
      books_.emplace(limits_), print_.resize(limits_.stocks);
      log_ ? by_the_logs() : by_the_tape();
      close();
      v_.word = !v_.unknown.empty() ? Word::NotKnown : !v_.stopped.empty() ? Word::Stopped : Word::Kept;
      if (v_.word != Word::Stopped) v_.promise = 0;
    } catch (const Broken& e) {
      v_.word = Word::Broken, v_.promise = e.promise, v_.line = e.line, v_.why = e.why;
    } catch (const CannotJudge& e) {
      v_.word = Word::NotKnown, v_.unknown.push_back(e.why);
    }
    return std::move(v_);
  }

 private:
  static u64 owner(u16 trader, u64 id) { return u64(trader) << 48 | id; }
  static u8 channel(u16 stock) { return u8(stock % 256); }
  static u32 lane(u16 trader, u64 id) { return u32(trader) << 8 | u32(id >> 32); }
  u64 id(u32 n) const { return u64(channel(line(n).stock)) << 32 | number_[n]; }  // Of the order that line n makes.
  [[noreturn]] void bad_tape(u32 n, const char* why) const { throw CannotJudge{"line " + text(n) + " of the tape " + why + ", which has no place in OUCH"}; }

  // What each line is in OUCH. The player has worked it out for itself.
  void read_lanes() {
    scale_ = 10'000 / head_.ticks;
    number_.resize(head_.lines + 1), order_.resize(head_.lines + 1), way_.resize(head_.lines + 1), only_wait_.resize(head_.lines + 1);
    for (u32 n = 1; n <= head_.lines; n++) {
      const TapeLine l = line(n);
      if (l.act != Cancel && (!l.qty || l.qty > 999'999 || (l.act != Market && (!l.price || u64(l.price) * scale_ >= limits_.prices)))) bad_tape(n, "has a size or a price");
      if (!l.stock || l.stock >= limits_.stocks || l.trader > 255) bad_tape(n, "has a stock or a trader");
      if (l.act < Cancel) {
        way_[n] = Way::Enter, order_[n] = n, only_wait_[n] = l.act == OnlyWait;
      } else {
        const TapeLine old = l.target ? line(l.target) : TapeLine{};
        if (!l.target || old.act == Cancel || old.stock != l.stock || old.side != l.side) bad_tape(n, "means no order, or another stock or side");
        const bool stays = l.act == Cancel || (old.act != Market && l.price == old.price && l.qty <= old.qty);
        way_[n] = stays ? Way::Less : Way::Swap;
        order_[n] = stays ? order_[l.target] : n;
        only_wait_[n] = l.act == Replace && only_wait_[l.target];
      }
      Lane& there = lanes_[lane(l.trader, u64(channel(l.stock)) << 32)];
      there.lines.push_back(n);
      number_[n] = u32(there.lines.size());
    }
  }

  // ---- The two ways to know the order.
  void by_the_tape() {
    for (u32 n = 1; n <= head_.lines; n++) {
      if (sent(n)) line_ = n, one(n, false);
      else not_sent_++;
    }
  }
  void by_the_logs() {
    for (auto& files : notes_.logs)
      if (files.empty() || files[0].empty()) throw CannotJudge{"the first file of a log is missing, so nobody knows how it began"};
    if (notes_.logs.size() > 2) throw CannotJudge{"there are more than two copies"};
    LogOf a(notes_.logs[0], notes_.logs.size() > 1 ? "copy 1" : "the exchange", 1);
    std::optional<LogOf> b;
    if (notes_.logs.size() > 1) b.emplace(notes_.logs[1], "copy 2", 6);
    View more, more2;
    for (Logged c, d;;) {
      const bool one = a.next(c, &more), two = b && b->next(d, &more2);
      if (!one && !two) break;
      if (one && two) {
        v_.copied++;
        if (memcmp(&c, &d, sizeof c) || more != more2) throw Broken{6, 0, "the two copies differ at record " + text(a.seq())};
      }
      record(one ? c : d, one ? more : more2, std::max(a.seq(), b ? b->seq() : 0));
    }
    if (b && a.seq() != b->seq()) stopped(6, std::string(a.seq() < b->seq() ? "copy 1" : "copy 2") + " did not get the last " + text(std::max(a.seq(), b->seq()) - std::min(a.seq(), b->seq())) + " records");
    if (b && !v_.copied) unknown("no record of the two copies was compared");
    u64 silent = 0, first = 0;
    for (auto& [k, l] : lanes_)
      for (size_t i = l.next; i < l.lines.size(); i++) {
        if (!sent(l.lines[i])) not_sent_++;
        else if (!silent++ || l.lines[i] < first) first = l.lines[i];
      }
    if (silent) stopped(8, text(silent) + " lines were sent and are not in the log. The first is line " + text(first));
  }
  // More does not fit into the 6 bytes that ITCH has for it.
  static constexpr i64 kLatest = (i64(1) << 48) - 1;
  void tells_time(i64 t, i64 wall) {
    if (wall >= clock_.midnight && (!clock_.day || wall - clock_.midnight <= kLatest)) clock_.wall = wall, clock_.at = t;
    clock_.time = std::max(clock_.time, u64(std::clamp<i64>(clock_.wall + (t - clock_.at) - clock_.midnight, 0, kLatest)));
  }
  void begins_day(View said) {
    i64 midnight;
    if (clock_.day || said.size() < sizeof midnight) return;
    memcpy(&midnight, said.data(), sizeof midnight);
    if (midnight > clock_.wall || midnight < clock_.wall - i64(25) * 3600 * 1'000'000'000) throw Broken{1, 0, "the day in the log did not begin at the midnight before it"};
    clock_.day = true, clock_.midnight = midnight, clock_.time = u64(std::min(clock_.wall - midnight, kLatest));
  }
  // What the client wrote, or what the gateway wrote for it, without the 24 bytes of the gateway's own. The first 8
  // of those are the time at which it got the message.
  std::string words(View more, u64 seq, i64& wall) const {
    std::string all;
    for (size_t at = 0; at < more.size(); at += sizeof(Tail)) {
      Tail t;
      if (more.size() - at < sizeof t || (memcpy(&t, more.data() + at, sizeof t), t.magic != kTail)) throw Broken{1, 0, "record " + text(seq) + " of the log ends in something else than the words of a client"};
      all.append(t.text, sizeof t.text);
    }
    const size_t size = all.size() < 2 ? 0 : size_t(u8(all[0])) + size_t(u8(all[1])) * 256;
    if (size < 24 || size > all.size() - 2) throw Broken{1, 0, "record " + text(seq) + " of the log has no stamp of a gateway"};
    memcpy(&wall, all.data() + 2, sizeof wall);
    return all.substr(26, size - 24);
  }
  void record(const Logged& c, View more, u64 seq) {
    if (c.t <= last_time_) throw Broken{1, 0, "the times in the log do not go up at record " + text(seq)};
    last_time_ = c.t;
    if (c.magic == kLoggedMagic && !c.trader && c.act == Begin && more.empty()) {
      // It can be another machine from here on, with another clock. The day goes on from where it was.
      clock_.wall = clock_.midnight + i64(clock_.time), clock_.at = c.t;
      return void(v_.sessions++);
    }
    if (c.magic != kOutside) throw Broken{1, 0, "record " + text(seq) + " of the log is not from a gateway"};
    i64 wall = 0;
    const std::string said = words(more, seq, wall);
    tells_time(c.t, wall);
    if (c.act == kDay) begins_day(said);
    first_ = 0, t_ = clock_.time;
    switch (c.act) {
      case kDay:
        setup++;
        if (!said.empty() && v_.logins++ == 0) events("O");
        return;
      case kList:
        setup++, listed(c.stock, said);
        return;
      case kAccount:
        setup++, accounts_.push_back(c.trader);
        if (open_) started(c.trader);
        return;
      case kOpenDay:
        setup++;
        if (std::exchange(open_, true)) return;
        for (u16 trader : accounts_) started(trader);
        return events("SQ");
      case kQuery: {
        queries++;
        const u32 last = books_->used(c.trader, c.id);
        if (const auto g = next(c.trader, 0)) {
          if (g->m[0] != 'Q') wrong(*g, c.trader, 0, "what came is not the answer to a question");
          if (number(g->m, 9, 4) != last + 1u) wrong(*g, c.trader, 0, "the next number is " + text(number(g->m, 9, 4)) + ", and by the log the last one that was used is " + text(last));
          options(*g, c.trader, 0, 13, u8(c.id >> 32), false), at_its_time(*g, c.trader);
        } else unheard_++;
        return;
      }
      case kEnter:
      case kSwap:
      case kReduce: return order(c, seq);
      default: throw Broken{1, 0, "record " + text(seq) + " of the log is a command that nobody on the tape gives: act " + text(c.act)};
    }
  }
  bool is(const Logged& c, u32 n) const {
    const TapeLine l = line(n);
    const Way way = way_[n];
    const u64 target = way == Way::Enter ? 0 : id(order_[l.target]);
    // How it is meant stands where our own orders have the program: number of pieces, kind, sale, bad, group, code.
    const u64 rest = u64(c.program) >> 8;
    const u64 kind = way == Way::Less ? 0 : l.act == Replace ? u64(only_wait_[n] ? OnlyWait : Limit) : u64(l.act), sale = way == Way::Swap ? 3 : 0;
    return c.act == (way == Way::Enter ? kEnter : way == Way::Swap ? kSwap : kReduce) && c.trader == l.trader && c.id == (way == Way::Less ? 0 : id(n)) && c.target == target &&
           c.qty == (l.act == Cancel ? 0 : l.qty) && c.price == (way == Way::Less || l.act == Market ? 0 : l.price * scale_) && c.side == (way == Way::Enter ? l.side : 0) &&
           c.stock == (way == Way::Enter ? l.stock : 0) && rest == (kind | sale << 8);
  }
  void order(const Logged& c, u64 seq) {
    const u64 any = c.act == kReduce ? c.target : c.id;
    const auto at = lanes_.find(lane(c.trader, any));
    if (at == lanes_.end()) throw Broken{1, 0, "record " + text(seq) + " of the log is from an account that is not on the tape, or in a channel that it does not use"};
    Lane& l = at->second;
    if (l.next < l.lines.size() && is(c, l.lines[l.next])) {
      line_ = l.lines[l.next++];
      if (!sent(line_)) unknown("line " + text(line_) + " is in the log, and there is no note that it was sent");
      return one(line_, false);
    }
    for (size_t i = l.next; i--;)
      if (is(c, l.lines[i])) return again++, one(l.lines[i], true);
    const std::string where = l.next < l.lines.size() ? ", where line " + text(l.lines[l.next]) + " belongs" : ", after the last line of its channel";
    for (size_t i = l.next + 1; i < l.lines.size(); i++)
      if (is(c, l.lines[i])) throw Broken{1, l.lines[l.next], "record " + text(seq) + " of the log is line " + text(l.lines[i]) + where};
    throw Broken{1, 0, "record " + text(seq) + " of the log is no line of the tape" + where};
  }

  // ---- One line of the tape, or a repeat of it, and all that has to be heard about it.
  void one(u32 n, bool repeat) {
    const TapeLine l = line(n);
    said_.clear(), want_.clear(), first_ = 0, t_ = clock_.time;  // Outside that is 0, and the first message says it.
    const Ask a{way_[n] == Way::Less ? 0 : id(n), way_[n] == Way::Enter ? 0 : id(order_[l.target]), l.price, l.act == Cancel ? 0 : l.qty, l.trader, l.stock, l.act, l.side, n};
    books_->apply(a, way_[n], only_wait_[n], repeat, said_);
    if (repeat) {
      if (!said_.empty()) throw Broken{1, n, "line " + text(n) + " came again, and by the rules it would be done twice"};
      return;
    }
    v_.in_log++, v_.waiting = books_->waiting(), v_.most_waiting = std::max(v_.most_waiting, v_.waiting);
    trades(n);
    if (head_.from == From::MadeUp && v_.different) throw Broken{4, n, "line " + text(n) + " did not trade as the tape says it should"};
    if (said_.empty()) silent_++;
    const size_t before = blocks_.size();
    answers(n, l);
    const u32 price = prices(l.stock);
    for (size_t i = before; i < blocks_.size(); i++) blocks_[i].price = price;
  }
  void answers(u32 n, const TapeLine& l) {
    u64 before = 0, mine = 0;  // The exchange's numbers: of the order that was replaced, and of this one.
    u64 match = 0;
    const u64 me = way_[n] == Way::Less ? id(order_[n]) : id(n);
    const size_t begin = blocks_.size();
    const auto goes = [&] {
      if (before) want_.push_back({'D', std::exchange(before, 0), 0, 0, 0, 0, 0});
    };
    for (const Said& s : said_) {
      if (s.what == Level) continue;
      const auto g = next(s.trader, l.stock);
      if (g && !first_) first_ = g->when;
      if (g && !log_) {
        const auto b = std::find_if(blocks_.begin() + i64(begin), blocks_.end(), [&](const Block& x) { return x.trader == s.trader; });
        if (b == blocks_.end()) blocks_.push_back({s.trader, s.trader == l.trader, g->number, g->number, n, 0});
        else b->last = g->number;
      }
      const auto check = [&](const char* what, u64 is, u64 should) {
        if (g && is != should) wrong(*g, s.trader, n, std::string(what) + " is " + text(is) + " and not " + text(should));
      };
      const auto same = [&](const char* what, View is, View should) {
        if (g && is.substr(0, should.size()) == should && is.find_first_not_of(' ', should.size()) == View::npos) return;
        if (g) wrong(*g, s.trader, n, std::string(what) + " is \"" + std::string(is) + "\" and not \"" + std::string(should) + "\"");
      };
      const auto begins = [&](char type, size_t size, u64 order) {
        if (!g) return void(unheard_++);
        if (g->m[0] != type || g->m.size() < size) wrong(*g, s.trader, n, std::string("it is of type ") + g->m[0] + " and not " + type);
        const u64 t = number(g->m, 1, 8);
        if (t_ && t != t_) wrong(*g, s.trader, n, "its time is " + text(t) + ", and another message about the same thing says " + text(t_));
        t_ = t;
        check("the number of the order", number(g->m, type == 'U' ? 13 : 9, 4), u32(order));
        options(*g, s.trader, n, size, channel(l.stock), (type == 'A' || type == 'U') && only_wait_[n]);
      };
      if (s.what == Accepted || s.what == Replaced) {
        const bool now = s.what == Replaced;
        const size_t o = now ? 4 : 0;  // Replaced has two numbers of the client.
        begins(now ? 'U' : 'A', 64 + o, me);
        if (now) before = std::exchange(ref_[owner(s.trader, s.order)], 0), ref_.erase(owner(s.trader, s.order));
        if (g) {
          const View m = g->m;
          if (now) check("the number of the old order", number(m, 9, 4), u32(s.order));
          check("the side", u64(m[13 + o]), s.side ? 'S' : 'B');
          check("the quantity", number(m, 14 + o, 4), s.open);
          same("the stock", m.substr(18 + o, 8), "S" + text(l.stock));
          check("the price", number(m, 26 + o, 8), l.act == Market ? 0x7FFFFFFF : u64(l.price) * scale_);
          same("time in force and display", m.substr(34 + o, 2), l.act == Market || l.act == TradeNow ? "3Y" : "0Y");
          same("capacity, sweep, cross and state", m.substr(44 + o, 4), s.open ? "PNNL" : "PNND");
          same("the client's text", m.substr(48 + o, 14), text(n));
          mine = number(m, 36 + o, 8);
          if (s.open) ref_[owner(s.trader, me)] = mine;
          answered_by(n, g->when);
        }
        if (now && !s.open) goes();
      } else if (s.what == Traded) {
        begins('E', 36, s.order);
        if (g) {
          check("the quantity", number(g->m, 13, 4), s.qty);
          check("the price", number(g->m, 17, 8), u64(s.price) * scale_);
          check("whether it had waited", u64(g->m[25]), s.maker ? 'A' : 'R');
          const u64 m = number(g->m, 26, 8);
          if (!s.maker && match) check("the number of the trade", m, match);
          match = m;
        }
        if (s.maker) goes(), want_.push_back({'E', ref(s), 0, match, u32(s.qty), 0, 0});
        else if (!want_.empty() && !want_.back().match) want_.back().match = match;
        if (!s.maker) match = 0;
        if (!s.open) ref_.erase(owner(s.trader, s.order));
      } else if (s.what == Canceled) {
        const bool own = s.why == OwnOrder;
        begins(own ? 'D' : 'C', own ? 32 : 18, s.order);
        const char reason = s.why == Asked ? 'U' : own ? 'Q' : s.why == WouldTrade ? 'G' : s.why == NoMoreToTrade && (l.act == TradeNow || l.act == Market) ? 'I' : 'Z';
        if (g) {
          check("the quantity", number(g->m, 13, 4), s.qty);
          check("the reason", u64(g->m[17]), u64(reason));
          if (own) {
            const auto [price, open] = books_->front(s.stock, s.side ^ 1);
            check("the shares that did not trade", number(g->m, 18, 4), std::min<u64>(open, s.qty));
            check("the price that it met", number(g->m, 22, 8), u64(price) * scale_);
            same("liquidity and strategy", g->m.substr(30, 2), "RW");
          }
          if (s.why == Asked) answered_by(n, g->when);
        }
        goes();
        if (s.why == Asked) want_.push_back({s.open ? 'X' : 'D', ref(s), 0, 0, s.open ? u32(s.qty) : 0, 0, 0});
        if (!s.open) ref_.erase(owner(s.trader, s.order));
      } else {  // Only if the books were full.
        begins('J', 31, me);
        if (g) check("the reason", number(g->m, 13, 2), 0x0A), same("the client's text", g->m.substr(15, 14), text(n)), answered_by(n, g->when);
      }
    }
    if (way_[n] == Way::Less) return;
    if (const u32 open = books_->open(l.trader, me)) want_.push_back({before ? 'U' : 'A', before ? before : mine, before ? mine : 0, 0, open, l.price * scale_, l.side});
  }
  u64 ref(const Said& s) const {
    const auto i = ref_.find(owner(s.trader, s.order));
    return i == ref_.end() ? 0 : i->second;  // 0: its answer was not heard, so nobody knows.
  }
  // Log: a message that is about no order.
  void at_its_time(const Got& g, u16 trader) const {
    if (const u64 t = number(g.m, 1, 8); t != t_) wrong(g, trader, 0, "its time is " + text(t) + ", and by the log it is " + text(t_));
  }
  void at_its_time(const Public& f, const Got& g) const {
    if (const u64 t = number(g.m, 5, 6); t != t_) wrong(f, g, "its time is " + text(t) + ", and by the log it is " + text(t_));
  }
  void answered_by(u32 n, i64 when) {
    if (when < sent(n)) return unknown("the notes say that line " + text(n) + " was answered before it was sent");
    answers_.push_back({when, n});
  }
  std::optional<Got> next(u16 trader, u16 stock) {
    auto g = told_->take(trader, stock, [&](u16 who, const Got& x) { return about(who, x); });
    if (!g) return never_told_.try_emplace(trader, line_), g;
    v_.reports++, last_heard_at_ = std::max(last_heard_at_, g->when);
    if (u32& used = used_[trader]; log_) {
      if (g->number != used + 1) wrong(*g, trader, line_, "by the log it is too early");
      used++;
    }
    return g;
  }
  [[noreturn]] void wrong(const Got& g, u16 trader, u32 n, const std::string& why) const {
    throw Broken{3, n, "account T" + text(trader) + ", message " + text(g.number) + ": " + why + ". Row " + text(g.row)};
  }
  // Only what we asked for may be repeated: the channel, and that the order may only wait.
  void options(const Got& g, u16 trader, u32 n, size_t from, u8 want, bool post) const {
    const bool may_be_left_out = std::string_view("CDJQ").find(g.m[0]) != View::npos;
    View rest = g.m.substr(from);
    if (rest.empty() && may_be_left_out && !want) return;
    // The two bytes of length are within the fixed part for those that always have them.
    if (!may_be_left_out) rest = g.m.substr(from - 2);
    if (rest.size() < 2 || number(rest, 0, 2) != rest.size() - 2) wrong(g, trader, n, "the length of its options is wrong");
    rest.remove_prefix(2);
    u8 has = 0;
    bool waits = false;
    while (!rest.empty()) {
      const size_t size = u8(rest[0]);
      if (size != 2 || rest.size() < 3) wrong(g, trader, n, "an option of a wrong size");
      if (rest[1] == 28 && !has && rest[2]) has = u8(rest[2]);
      else if (rest[1] == 12 && !waits && rest[2] == 'P') waits = true;
      else wrong(g, trader, n, "an option that nobody asked for, " + text(u8(rest[1])));
      rest.remove_prefix(3);
    }
    if (has != want) wrong(g, trader, n, "the channel is " + text(has) + " and not " + text(want));
    if (waits != post) wrong(g, trader, n, "it does not say as we did whether it may only wait");
  }

  // Each message of OUCH as it is read: which stock is it about? And the sums, which know no rule.
  u16 about(u16 trader, const Got& g) {
    const View m = g.m;
    const auto bad = [&](const std::string& why) { wrong(g, trader, 0, why); };
    static constexpr std::array<std::pair<char, size_t>, 8> kSizes{{{'S', 10}, {'A', 64}, {'U', 68}, {'C', 18}, {'D', 32}, {'E', 36}, {'J', 29}, {'Q', 13}}};
    const auto kind = std::find_if(kSizes.begin(), kSizes.end(), [&](auto& k) { return !m.empty() && k.first == m[0]; });
    if (kind == kSizes.end() || m.size() < kind->second) bad("it is of no type that belongs here, or too short");
    letters[size_t(m[0])]++;
    last_told_[trader] = {g.when, m[0]};
    auto& newest = newest_[trader];
    if (number(m, 1, 8) < newest[0]) bad("its time goes back");
    newest[0] = number(m, 1, 8);
    if (newest[0] > u64(kLatest)) bad("its time is " + text(newest[0]) + ", and no day is so long");
    if (m[0] == 'S') {
      if (g.number != 1 || m.size() != 10 || m[9] != 'S') bad("an event that is not the start of the day, or not at the start");
      // The accounts of a day are all made before it opens. So it starts for all of them in one moment.
      if (!log_ && std::exchange(day_began_, newest[0]).value_or(newest[0]) != newest[0]) bad("the day started at another time for another account");
      return 0;
    }
    if (g.number == 1) bad("the day did not begin with its start");
    const size_t from = kind->second;  // Where its options begin.
    u8 channel = 0;
    for (size_t i = from + (m[0] == 'A' || m[0] == 'U' || m[0] == 'E' ? 0 : 2); i + 2 < m.size(); i += 1 + u8(m[i]))
      if (m[i + 1] == 28) channel = u8(m[i + 2]);
    if (m[0] == 'Q') {
      if (!log_) queries++, v_.reports++;
      // Which channel it asked about is not in its notes. So only the number for the channel that it names is compared.
      options(g, trader, 0, 13, channel, false);
      const auto used = named_.find(u32(trader) << 8 | channel);
      // Who uses a number is told so, in this same stream. So the next free one is one more than the highest that was heard.
      // Not so many as were sent: a cancel has none, and a replace that came too late uses none.
      const u64 is = number(m, 9, 4), last = used == named_.end() ? 0 : used->second;
      if (is != last + 1) bad("the next number is " + text(is) + ", and the last one that was used before is " + text(last));
      question_ahead_ = std::min(question_ahead_, g.when - i64(number(m, 1, 8)));
      return 0;
    }
    const u32 ref = u32(number(m, m[0] == 'U' ? 13 : 9, 4));
    const auto l = lanes_.find(u32(trader) << 8 | channel);
    if (l == lanes_.end() || !ref || ref > l->second.lines.size()) bad("it is about an order that is not on the tape");
    const u32 n = l->second.lines[ref - 1];
    if (m[0] == 'A' || m[0] == 'U' || m[0] == 'J') {
      u32& highest = named_[u32(trader) << 8 | channel];
      highest = std::max(highest, ref);
      if (u64(sent(n)) < newest[2]) throw Broken{2, n, "account T" + text(trader) + " got the answer to line " + text(n) + " after that to a line that it sent later. Row " + text(g.row)};
      newest[2] = u64(sent(n));
    }
    if (m[0] == 'A' || m[0] == 'U') {
      const u64 name = number(m, m[0] == 'A' ? 36 : 40, 8);
      if (name <= newest[1]) bad("the exchange's number for it, " + text(name) + ", is not higher than " + text(newest[1]));
      newest[1] = name, names_.push_back(name);
    }
    ahead_ = std::min(ahead_, g.when - i64(newest[0]));
    if (m[0] == 'E') {
      const u64 trade = number(m, 26, 8);
      if (trade <= newest[3]) bad("trade " + text(trade) + " came after trade " + text(newest[3]));
      newest[3] = trade;
    }
    add_up(trader, u64(channel) << 32, g);
    return line(n).stock;
  }
  void add_up(u16 trader, u64 high, const Got& g) {
    const View m = g.m;
    const u64 me = owner(trader, high | number(m, m[0] == 'U' ? 13 : 9, 4));
    const auto bad = [&](const std::string& why) { throw Broken{7, 0, "account T" + text(trader) + ", message " + text(g.number) + ": " + why}; };
    if (m[0] == 'J') return;
    if (m[0] == 'A') {
      if (!sums_.insert({me, {number(m, 14, 4), 0}}).second) bad("two orders have the same number");
      return;
    }
    const auto at = sums_.find(m[0] == 'U' ? owner(trader, high | number(m, 9, 4)) : me);
    if (at == sums_.end()) bad("something happened to an order that is not open");
    Sums s = at->second;
    if (m[0] == 'U') {
      s.open = number(m, 18, 4), sums_.erase(at);
      if (s.open && !sums_.insert({me, s}).second) bad("two orders have the same number");
      return;
    }
    const u64 qty = number(m, 13, 4);
    if (!qty || qty > s.open) bad(text(qty) + " shares of an order that has " + text(s.open));
    s.open -= qty;
    if (m[0] == 'E') {
      s.filled += qty;
      // The side stands only in the message that made the order. So the one who had waited and the one who came are added up.
      const bool came = m[25] == 'R';
      (came ? other_sold_ : v_.bought) += qty;
      (came ? got_ : paid_) += static_cast<unsigned __int128>(qty) * number(m, 17, 8);
    }
    if (s.open) at->second = s;
    else sums_.erase(at);
  }

  // ---- The public.
  std::optional<Got> next(Public& f, u16 stock) {
    auto g = f.in.take(0, stock, [&](u16 who, const Got& x) { return public_about(f, who, x); });
    if (!g && !f.missing) f.missing_at = t_;
    if (g && log_ && g->number != ++f.used) wrong(f, *g, "by the log it is too early");
    if (g) v_.seen++;
    return g;
  }
  [[noreturn]] void wrong(const Public& f, const Got& g, const std::string& why) const { throw Broken{5, line_, std::string(f.in.what) + ", message " + text(g.number) + ": " + why + ". Row " + text(g.row)}; }
  u16 public_about(Public& f, u16 who, const Got& g) {
    const View m = g.m;
    static constexpr std::array<std::pair<char, size_t>, 8> kSizes{{{'S', 12}, {'R', 39}, {'H', 25}, {'A', 36}, {'E', 31}, {'X', 23}, {'D', 19}, {'U', 35}}};
    const auto kind = std::find_if(kSizes.begin(), kSizes.end(), [&](auto& k) { return !m.empty() && k.first == m[0]; });
    if (who || kind == kSizes.end() || m.size() != kind->second) wrong(f, g, "it is of no type that belongs here, or has a wrong length");
    if (&f == &public_[0]) public_letters[size_t(m[0])]++;
    if (number(m, 3, 2)) wrong(f, g, "a tracking number, and the exchange has none");
    if (number(m, 5, 6) < f.time) wrong(f, g, "its time goes back");
    f.time = number(m, 5, 6), f.heard = g.when;
    if (!f.began) f.began = {g.when, f.time};
    const u16 stock = u16(number(m, 1, 2));
    if (m[0] == 'S') {
      f.setup += m[11];
      if (!View("OSQ").starts_with(f.setup) || stock) wrong(f, g, "an event that does not belong here");
      // The day and the market begin in one moment.
      if (m[11] == 'S') f.opened = f.time;
      if (m[11] == 'Q' && f.time != f.opened) wrong(f, g, "the market opened at another time than the day began");
      return 0;
    }
    if (m[0] == 'R' || m[0] == 'H') {
      if (m[0] == 'R' ? !f.listed.insert({stock, f.time}).second : !f.listed.contains(stock) || !f.trading.insert(stock).second) wrong(f, g, m[0] == 'R' ? "a stock that was there before" : "a stock that was not named, or was allowed before");
      if (f.time != f.listed[stock]) wrong(f, g, "a stock was named at another time than it was allowed");
      // The exchange knows nothing of the company. So the rest is the same for all: lots of 100, and it trades.
      const View same = m[0] == 'R' ? View("  \0\0\0dNCZ T    \0\0\0\0N", 20) : View("T     ");
      const std::string name = "S" + text(stock);
      if (m.substr(11, 8) != name + std::string(8 - name.size(), ' ') || m.substr(19) != same) wrong(f, g, "another name for the stock, or something else about it");
      return 0;
    }
    if (f.setup != "OSQ" || !f.trading.contains(stock)) wrong(f, g, "an order before the market was open, or for a stock that nobody said may be traded");
    // Numbers of orders and trades only go up, so none comes twice.
    if (m[0] == 'A' || m[0] == 'U') {
      const u64 name = number(m, m[0] == 'A' ? 11 : 19, 8);
      if (name <= f.newest) wrong(f, g, "the number of a new order, " + text(name) + ", is not higher than " + text(f.newest));
      f.newest = name;
    } else if (m[0] == 'E') {
      const u64 trade = number(m, 23, 8);
      if (trade != f.trades + 1) wrong(f, g, "trade " + text(trade) + " came after trade " + text(f.trades));
      f.trades = trade;
    }
    return stock;
  }
  // The start, by the logs. By the tape it is only looked at in public_about().
  void events(View letters_) {
    for (auto& f : public_)
      for (char c : letters_)
        if (const auto g = next(f, 0); g ? g->m[0] != 'S' || g->m[11] != c : (f.missing++, false)) wrong(f, *g, std::string("the event ") + c + " belongs here");
        else if (g) at_its_time(f, *g);
  }
  void listed(u16 stock, const std::string& name) {
    for (auto& f : public_)
      for (char c : {'R', 'H'})
        if (const auto g = next(f, 0); g ? g->m[0] != c || number(g->m, 1, 2) != stock || name != "S" + text(stock) : (f.missing++, false)) wrong(f, *g, "stock " + text(stock) + " belongs here");
        else if (g) at_its_time(f, *g);
  }
  void started(u16 trader) {
    if (const auto g = next(trader, 0); g ? g->m[0] != 'S' : (unheard_++, false)) wrong(*g, trader, 0, "the start of the day belongs here");
    else if (g) at_its_time(*g, trader);
  }
  // Returns the number of the first message that the first follower got about it.
  u32 prices(u16 stock) {
    u32 first = 0;
    v_.changes += want_.size();
    for (auto& f : public_) {
      bool all = true;
      for (Expect& e : want_) {
        const auto g = next(f, stock);
        if (!g) {
          f.missing++, all = false;
          continue;
        }
        if (!first && &f == &public_[0]) first = g->number;
        const View m = g->m;
        const auto check = [&](const char* what, u64 is, u64 should) {
          if (is != should) wrong(f, *g, std::string(what) + " is " + text(is) + " and not " + text(should));
        };
        if (m[0] != e.type) wrong(f, *g, std::string("it is of type ") + m[0] + " and not " + e.type);
        if (t_) check("the time", number(m, 5, 6), t_);
        if (e.order) check("the number of the order", number(m, 11, 8), e.order);
        if (e.type == 'A') {
          check("the side", u64(m[19]), e.side ? 'S' : 'B');
          check("the shares", number(m, 20, 4), e.shares);
          const std::string name = "S" + text(stock);
          if (m.substr(24, 8) != name + std::string(8 - name.size(), ' ')) wrong(f, *g, "another name for the stock");
          check("the price", number(m, 32, 4), e.price);
        } else if (e.type == 'U') {
          if (e.order2) check("the number of the new order", number(m, 19, 8), e.order2);
          check("the shares", number(m, 27, 4), e.shares);
          check("the price", number(m, 31, 4), e.price);
        } else if (e.type != 'D') {
          check("the shares", number(m, 19, 4), e.shares);
          if (e.type == 'E' && e.match) check("the number of the trade", number(m, 23, 8), e.match);
        }
        build(f, *g, stock);
        if (first_) f.late.push_back(g->when - first_);
      }
      if (!all) continue;
      // The book that the messages alone give, against our own.
      for (const Said& s : said_) {
        if (s.what != Level) continue;
        const auto should = books_->level(stock, s.side, s.price);
        const auto at = f.levels.find({stock, s.side, s.price * scale_});
        const typename Public::There is = at == f.levels.end() ? typename Public::There{} : at->second;
        if (is.shares != should.first || is.orders != should.second)
          throw Broken{5, line_, "the book from ITCH has " + text(is.shares) + " shares of " + text(is.orders) + " orders at a price, and ours has " + text(should.first) + " of " + text(should.second)};
        v_.good_checked++;
      }
    }
    return first;
  }
  // Does what the message says, and knows no rule.
  void build(Public& f, const Got& g, u16 stock) {
    const View m = g.m;
    const u64 order = number(m, 11, 8);
    const auto put = [&](u64 name, const typename Public::One& o) {
      f.orders[name] = o;
      auto& l = f.levels[{o.stock, o.side, o.price}];
      l.shares += o.open, l.orders++;
    };
    if (m[0] == 'A') return put(order, {stock, u8(m[19] == 'S'), u32(number(m, 32, 4)), number(m, 20, 4)});
    const auto at = f.orders.find(order);
    if (at == f.orders.end() || at->second.stock != stock) wrong(f, g, "it is about an order that is not in the book");
    typename Public::One& o = at->second;
    const u64 gone = m[0] == 'D' || m[0] == 'U' ? o.open : number(m, 19, 4);
    if (!gone || gone > o.open) wrong(f, g, text(gone) + " shares of an order that has " + text(o.open));
    const auto level = f.levels.find({o.stock, o.side, o.price});
    level->second.shares -= gone, o.open -= gone;
    if (o.open) return;
    if (!--level->second.orders) f.levels.erase(level);
    const typename Public::One old = o;
    f.orders.erase(at);
    if (m[0] == 'U') put(number(m, 19, 8), {stock, old.side, u32(number(m, 31, 4)), number(m, 27, 4)});
  }

  // ---- After the last line.
  void close() {
    const auto rest = [&](Reader& in, int promise, auto&& route) {
      while (in.more(route)) {}
      for (auto& [k, q] : in.left())
        for (const Got& g : q) {
          // Outside, nobody knows when these came by the exchange's order. They were looked at when they were read.
          if (!log_ && !(k & 0xFFFF)) continue;
          throw Broken{promise, 0, std::string(in.what) + ": message " + text(g.number) + (k >> 16 ? " of account T" + text(k >> 16) : "") + " is about something that " + (log_ ? "is not in the log" : "no line of the tape gives") + ". Row " + text(g.row)};
        }
    };
    rest(*told_, 3, [&](u16 who, const Got& x) { return about(who, x); });
    std::sort(names_.begin(), names_.end());
    if (const auto two = std::adjacent_find(names_.begin(), names_.end()); two != names_.end()) throw Broken{3, 0, "two orders have the exchange's number " + text(*two)};
    // The exchange counts them. An order that never waited is not in the prices, so only a hole in the row shows a wrong number.
    if (!unheard_ && !names_.empty() && names_.back() != names_.size()) throw Broken{3, 0, "the exchange numbered " + text(names_.size()) + " orders, and the highest number is " + text(names_.back())};
    // At the end each account asks once more, when all has been answered. If that has its answer, then nothing before it is still on its way.
    i64 all_told = 0;
    for (auto& [who, l] : last_told_)
      if (l.letter != 'Q') all_told = std::max(all_told, l.when);
    for (auto& [who, n] : never_told_)
      if (const Last l = last_told_[who]; l.letter == 'Q' && l.when >= all_told) throw Broken{3, n, "account T" + text(who) + " was never told something about line " + text(n) + ", and what came later is here"};
    // Nothing in the prices has the time of an answer to a question, and after the last one nothing comes. So look how far it is ahead of all the others.
    if (!log_ && ahead_ != INT64_MAX && question_ahead_ < ahead_ - kStands) unknown("the time in the answer to a question is " + ms(ahead_ - question_ahead_) + " ahead of all other messages. A clock was wrong, or it is not true");
    v_.followers = public_.size();
    one_order();
    followers_agree();
    for (auto& f : public_) {
      rest(f.in, 5, [&](u16 who, const Got& x) { return public_about(f, who, x); });
      if (f.missing && f.missing_at && f.time > f.missing_at) throw Broken{5, 0, std::string(f.in.what) + " has later messages, and lacks " + text(f.missing) + " from before"};
      if (f.setup != "OSQ") unknown("a price follower did not hear the market open");
      if (!log_) time_went_on(f);
      if (!log_ && day_began_ && f.opened && *day_began_ != *f.opened) throw Broken{5, 0, std::string(f.in.what) + " heard the day begin at " + text(*f.opened) + ", and the accounts at " + text(*day_began_)};
      v_.unseen = std::max(v_.unseen, f.missing);
      if (f.missing) stopped(5, "a price follower never got the last " + text(f.missing) + " messages");
      else whole_book(f);
    }
    if (v_.different && !v_.expected) unknown("the tape expects nothing");
    std::sort(answers_.begin(), answers_.end());
    for (auto& [when, n] : answers_) answered(n, when);
    last_heard_ = last_heard_at_;
    if (not_sent_) unknown("the tape was not played to its end: " + text(not_sent_) + " lines were never sent");
    // Whoever has no answer to that last question may lack more, and nobody would know.
    u64 no_answer = 0;
    for (auto& [who, l] : last_told_) no_answer += l.letter != 'Q';
    if (no_answer && !not_sent_ && !unheard_) stopped(8, text(no_answer) + " accounts have no answer to their last question, whether there is more to hear");
    if (unheard_) stopped(8, text(unheard_) + " messages were never heard by the accounts");
    else if (!v_.stopped.size()) balance();
    print_books(!not_sent_ && !unheard_ && v_.stopped.empty());
    canceled_late = silent_;
    end_of_day();
  }
  // Outside: orders for different stocks can have the same time, down to the nanosecond, and then no time tells which was first. But it was
  // the same one for everybody. So each account hears about one line after another, in the order of the prices, and about its own in the order in which it sent them.
  void one_order() {
    std::sort(blocks_.begin(), blocks_.end(), [](const Block& a, const Block& b) { return std::tie(a.trader, a.first) < std::tie(b.trader, b.first); });
    Block last{};
    u32 price = 0, own = 0;
    for (const Block& b : blocks_) {
      if (b.trader != last.trader) last = {}, price = own = 0;
      const std::string who = "account T" + text(b.trader) + ", message " + text(b.first) + ": ";
      if (b.first <= last.last) throw Broken{3, b.line, who + "it came between two about line " + text(last.line)};
      if (b.price && b.price < price) throw Broken{5, b.line, who + "it came after one about line " + text(last.line) + " or before, and the prices say it the other way round"};
      if (b.own && own && sent(b.line) < sent(own)) throw Broken{2, b.line, who + "line " + text(own) + " was sent later, and answered before"};
      price = std::max(price, b.price), own = b.own ? b.line : own, last = b;
    }
  }
  // Message N is the same for everybody. By itself each stream can be fine: two messages of one time and of different
  // stocks may be in any order.
  void followers_agree() const {
    if (!notes_.seen || notes_.seen->empty()) return;
    const View a = (*notes_.seen)[0];
    for (size_t f = 1; f < notes_.seen->size(); f++) {
      const View b = (*notes_.seen)[f];
      NotedRow x, y;
      for (size_t i = 0, k = 0; i + sizeof x <= a.size() && k + sizeof y <= b.size(); i += sizeof x + ((x.size + 7u) & ~7u), k += sizeof y + ((y.size + 7u) & ~7u)) {
        memcpy(&x, a.data() + i, sizeof x), memcpy(&y, b.data() + k, sizeof y);
        if (!x.when || !y.when) break;
        if (a.substr(i + sizeof x, x.size) != b.substr(k + sizeof y, y.size)) throw Broken{5, 0, "message " + text(x.number) + " is not the same for two price followers"};
      }
    }
  }
  // Outside: the clock may be wrong, and may stand still until another machine's clock is as far. For how long, only the log can say.
  static constexpr i64 kStands = 10'000'000'000;
  void time_went_on(const Public& f) {
    if (!f.began) return;
    const i64 heard = f.heard - f.began->first, went = i64(f.time - f.began->second);
    if (times.empty()) times = "went on for " + ms(went) + " while they were heard for " + ms(heard);
    if (heard - went > kStands) unknown("the times in the messages of " + std::string(f.in.what) + " went on for " + ms(went) + ", and they were heard for " + ms(heard) + ". A clock was wrong, or they are not true");
  }
  void whole_book(const Public& f) {
    size_t levels = 0;
    books_->each_level([&](u16 stock, u8 side, u32 price, u64 shares, const std::list<Order>& orders) {
      const auto at = f.levels.find({stock, side, price * scale_});
      if (at == f.levels.end() || at->second.shares != shares || at->second.orders != orders.size()) throw Broken{5, 0, "at the end the book from ITCH is not ours"};
      levels++;
    });
    if (levels != f.levels.size()) throw Broken{5, 0, "at the end the book from ITCH has " + text(f.levels.size()) + " prices, and ours " + text(levels)};
    v_.pictures++;
  }
  void balance() {
    if (v_.bought != other_sold_ || paid_ != got_) throw Broken{7, 0, "those who had waited traded " + text(v_.bought) + " shares, those who came " + text(other_sold_) + ", or not for the same money"};
    for (auto& [me, s] : sums_)
      if (books_->open(u16(me >> 48), me << 16 >> 16) != s.open) throw Broken{7, 0, "account T" + text(me >> 48) + ": the messages leave an order open with " + text(s.open) + ", and the book does not"};
    if (sums_.size() != books_->waiting()) throw Broken{7, 0, "the book has " + text(books_->waiting()) + " orders waiting, and the messages leave " + text(sums_.size())};
    v_.added_up = true;
  }
};

inline std::string in_words(const Verdict& v, const Notes& notes, const NasdaqJudge& j) {
  const bool log = !notes.logs.empty();
  std::string out = std::string(name(v.word)) + (log ? " by the logs, in Nasdaq's formats" : " from outside, by OUCH and ITCH alone");
  const auto add = [&](const std::string& s) { out += "\n" + s; };
  if (v.word == Word::Broken) {
    add("  promise " + text(v.promise) + (v.line ? ", line " + text(v.line) + " of the tape" : "") + ": " + v.why);
    add("  What comes after it was not looked at.");
  }
  for (auto& s : v.unknown) add("  not known: " + s);
  for (auto& s : v.stopped) add("  stopped: " + s);
  if (!v.finished || !v.in_log) return out + "\n";
  const auto count = [](const auto& letters) {
    std::string s;
    for (size_t c = 0; c < letters.size(); c++)
      if (letters[c]) s += std::string(s.empty() ? "" : ", ") + char(c) + " " + text(letters[c]);
    return s;
  };
  if (log) add("  1  lines in the log, each once and in the order of its account: " + text(v.in_log) + " of " + text(v.lines) + ", in " + text(v.sessions) + " sessions. " + text(j.again) + " came again and changed nothing");
  else add("  1  lines done once, in the tape's order in their stock: " + text(v.in_log) + " of " + text(v.lines));
  add("  3  messages of OUCH heard and right: " + text(v.reports) + " (" + count(j.letters) + "). " + text(j.canceled_late) + " cancels came too late, and nothing was said about them");
  add("  4  fingerprint " + hex(v.fingerprint) + (v.compared_fingerprint ? ", the same as in the other run" : notes.same_as ? ", not compared with the other run, because this one is not whole" : ", compared with nothing") + ". " + text(v.trades) + " trades");
  if (v.expected) add("     lines with trades, and they are as the tape expects: " + text(v.with_trades - v.different) + " of " + text(v.with_trades) + (v.different ? ". The first that did not is line " + text(v.first_different) : ""));
  if (v.followers) add("  5  messages of ITCH seen and right: " + text(v.seen) + ", by " + text(v.followers) + (v.followers > 1 ? " followers together" : " follower") + " (the first: " + count(j.public_letters) + "). Prices compared with the book built from them: " + text(v.good_checked));
  else add("  5  prices: not judged, nobody followed them");
  if (log) add("     the times in all messages are those that the log gives. Whether that clock was right is not known");
  else add("     the times in the messages " + (j.times.empty() ? "were only compared with each other" : j.times) + ". Whether they are right nobody sees from outside");
  if (auto late = j.late(); !late.empty()) {
    std::sort(late.begin(), late.end());
    const auto part = [&](double p) { return ms(late[size_t(double(late.size() - 1) * p)]); };
    add("     a price came this long after the first answer about it, or before it: half " + part(0.5) + ", 99% within " + part(0.99) + ", all within " + part(1) + ". Nothing in ITCH says that a price is old");
  }
  if (log) add(notes.logs.size() > 1 ? "  6  records the same in both copies: " + text(v.copied) : std::string("  6  one log was given, so there was nothing to compare it with"));
  if (!v.added_up) add("  7  not added up, because not every message was heard");
  else add("  7  bought = sold = " + text(v.bought) + ", and nothing appeared or vanished. Waiting at the end: " + text(v.waiting));
  add("  8  longest stop " + ms(v.longest) + ", " + text(v.stops.size()) + " stops, " + ms(v.stopped_for) + " in all. Longest wait for one answer " + ms(v.latest) + ", " + text(v.late) + " lines over 50 ms, counted from when they were due");
  if (notes.ready) add("     the player itself was at most " + ms(v.player_late) + " late. Without that the longest stop is " + ms(v.surely));
  if (!v.faults.empty() && v.word == Word::Kept) add("     " + text(v.faults.size()) + " faults, 0 broke a promise. That still allows " + percent(limit95(double(v.faults.size()))) + " for each fault (95% limit)");
  if (v.faults.empty()) add("     no fault was planned, so this says nothing about faults");
  if (v.from_nasdaq) add("  Recorded from Nasdaq: do not publish this, or pictures of it.");
  return out + "\n";
}
}  // namespace flux::day

#ifndef NASDAQ_JUDGE_WITHOUT_MAIN
int main(int argc, char** argv) try {
  using namespace flux::day;
  const Options o = read_options(argc, argv);
  NasdaqJudge j(o.notes);
  const Verdict v = j.run();
  return say(v, in_words(v, o.notes, j), o.json);
} catch (const std::exception& e) {
  fprintf(stderr, "nasdaq_judge: %s\n", e.what());
  return 4;
}
#endif
