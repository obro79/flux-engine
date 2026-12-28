// The commands that come from outside, given any bytes: those that nasdaq_gate puts into the
// log (Wish in match.hpp). The input is a list of steps on two connections to the exchange:
//   - a command from outside, with any value in any field, and any text behind it
//   - an OUCH message, translated as nasdaq_gate does it
//   - an order in our own format, in the same books
//   - raw bytes, or a piece of a command, so that the rest comes with the next step
//   - a restart, another gateway, or a pause
//
// What must hold:
//   - every record that gets into the log can be read back, by all who read it
//   - the rules in match.hpp, written a second time below in the slowest way, say the same about
//     every command, and so does an exchange that starts again from the log
//   - whoever follows the log (Edge) lives, whatever the log says, and what it tells the public
//     makes the books that the core has. A second one that begins with a state of the first one
//     says the same
//   - each message of a client becomes the command that NASDAQ-ORDERS.md says, and is refused with
//     a code from there
//   - if all came from OUCH messages, each answer is one that the document allows
//
// If the first byte is 200 or more, all orders come from clients and from our own format, and mostly
// make sense. Then a second, slow account says what each living order should look like: to
// its owner, and to the public. So what an order keeps or loses on its way is noticed: its group,
// its kind of sale, for whom it is, and whether the firm's name is shown.
#define SMALL_EXCHANGE  // See match.hpp.
#include "nasdaq/itch_day.hpp"
#include "nasdaq/rules.hpp"
#include "nasdaq/saved.hpp"
// The fuzzer looks for new ways through the engine, not through what checks it. That also saves a third of the time.
#pragma clang attribute push(__attribute__((no_sanitize("coverage"))), apply_to = function)
#define main match_main  // For its simple book. Its tests are not run here.
#include "match.cpp"
#undef main
#include <memory>
#include <set>

#include "fuzz_help.hpp"
#include "fuzz_ouch.hpp"
#include "gate_disk.hpp"
#include "venue_io.hpp"

namespace {
constexpr u32 kRoom = 10;  // Waiting orders. So few that the book is often full.
constexpr std::array<u32, 8> kPrice{1000, 1001, 1002, 1003, 2'000'000'000, kPrices - 1, kPrices, 0};
constexpr std::array<u16, 8> kStock{1, 1, 1, 1, 2, kStocks - 1, 0, kStocks};
constexpr NodeId kGate = 20, kOwn = 30;

// The rules once more, from the text above Wish. One list of orders, oldest first.
struct Slow : Simple {
  using Key = std::pair<u16, u64>;
  std::set<u16> accounts, blocked;
  std::map<Key, std::pair<u16, u8>> note;  // Group and kind of sale.
  std::map<std::pair<u16, u64>, u64> last;
  int day = 0;

  u32 next(u16 trader, u64 channel) { return u32(last[{trader, channel}] + 1); }  // 0 if there is none left, and that is always a repeat.
  auto find(u16 who, u64 id) { return std::find_if(all.begin(), all.end(), [&](auto& o) { return o.trader == who && o.id == id; }); }
  void end(u16 who, u64 id, Why why) {
    const auto i = find(who, id);
    const Order o = *i;
    all.erase(i);
    out.push_back({o.id, 0, o.open, o.price, 0, o.trader, What::Canceled, why, o.side, false, o.stock}), level(o.stock, o.side, o.price);
  }
  template <class F>
  void end_all(F which, Why why) {
    std::vector<Order> go;
    for (auto& o : all)
      if (which(o)) go.push_back(o);
    std::stable_sort(go.begin(), go.end(), [](auto& a, auto& b) { return std::tuple(a.stock, a.side, a.price) < std::tuple(b.stock, b.side, b.price); });
    for (auto& o : go) end(o.trader, o.id, why);
  }
  static Why wrong(Act kind, u32 price, u32 qty) {
    if (kind != Act::Market && (price < 1 || price > kPrices - 1)) return Why::BadPrice;
    return qty < 1 || qty > kMaxQty ? Why::BadQty : Why::None;
  }
  void go(Order o, Act kind) {
    const u32 limit = kind == Act::Market ? (o.side ? 0 : ~0u) : o.price;
    if (kind == Act::PostOnly && match(o.stock, o.side, limit) != all.end()) return out.push_back({o.id, 0, o.open, o.price, 0, o.trader, What::Canceled, Why::WouldTrade, o.side, false, o.stock});
    run(o, limit, kind == Act::Limit || kind == Act::PostOnly);
  }
  void take(const Command& c) {
    if (!from_outside(c)) {
      out.clear();
      return accounts.contains(c.trader) ? reject(c, Why::BadCommand) : apply(c);
    }
    out.clear();
    const Wish w = wish(c);
    if (c.act == Act::Day && !day) day = 1;
    if (c.act == Act::EndDay && day == 1) day = 2, end_all([&](auto& o) { return accounts.contains(o.trader); }, Why::DayOver);
    if (c.act == Act::Day || c.act == Act::EndDay || c.trader < 1 || c.trader > kTraders - 1) return;
    if (c.act == Act::Account && std::none_of(all.begin(), all.end(), [&](auto& o) { return o.trader == c.trader; })) accounts.insert(c.trader);
    const u64 channel = c.id >> 32, number = c.id & ~0u;
    if (!accounts.contains(c.trader) || channel > 255 || c.target >> 40) return;
    auto done = [&](u64 what) { out.push_back({0, c.id, what, 0, 0, c.trader, What::Done, Why::None, 0, false, c.stock}); };
    auto refuse = [&](Why why, u64 code = 0) { out.push_back({c.id, c.id, code, c.price, 0, c.trader, What::Rejected, why, u8(c.side % 2), false, c.stock}); };
    u64& newest = last[{c.trader, channel}];
    const auto old = find(c.trader, c.target);
    if (c.act == Act::Query) return done(newest);
    if (c.act == Act::Reduce || c.act == Act::Modify) {
      if (old == all.end()) return;
      const u32 left = c.qty > old->filled ? c.qty - old->filled : 0, less = old->open - left;
      if (c.act == Act::Reduce) {
        if (left >= old->open) return;
        if (!left) return end(c.trader, c.target, Why::Asked);
        out.push_back({old->id, 0, less, old->price, left, old->trader, What::Canceled, Why::Asked, old->side, false, old->stock});
      } else {
        if (left > old->open || w.sale > 2 || c.side != old->side || (w.sale && !old->side)) return;
        out.push_back({old->id, 0, less, old->price, left, old->trader, What::Modified, Why::None, old->side, false, old->stock});
        note[{c.trader, c.target}].second = w.sale;
      }
      const Order was = *old;
      old->open = left;
      if (!left) all.erase(old);
      if (less) level(was.stock, was.side, was.price);
      return;
    }
    if (number <= newest) return;
    if (c.act == Act::Swap) {
      if (old == all.end() || channel != c.target >> 32) return;
      if (blocked.contains(c.trader)) return newest = number, refuse(Why::Blocked);
      const bool fits = w.sale == 3 || (old->side ? c.side == 1 && w.sale < 3 : c.side == 0 && w.sale == 0);
      if (w.bad || !fits || w.kind > Act::PostOnly || wrong(w.kind, c.price, c.qty) != Why::None) return end(c.trader, c.target, Why::BadSwap);
      newest = number;
      Order o = *old;
      auto n = note[{c.trader, c.target}];
      if (w.sale != 3) n.second = w.sale;
      note[{c.trader, c.id}] = n;
      all.erase(old), level(o.stock, o.side, o.price);
      o.price = w.kind == Act::Market ? 0 : c.price, o.open = c.qty > o.filled ? c.qty - o.filled : 0, o.post = w.kind == Act::PostOnly;
      out.push_back({o.id, c.id, c.qty, o.price, o.open, o.trader, What::Replaced, Why::None, o.side, false, o.stock});
      o.id = c.id;
      if (o.open) go(o, w.kind);
      return;
    }
    if (c.act < Act::Enter) return;  // Gate, List, Account, OpenDay: nothing for the books.
    newest = number;
    if (c.act == Act::Refuse) return refuse(Why::NotTaken, w.code);
    if (c.act == Act::Block) return blocked.insert(c.trader), done(0);
    if (c.act == Act::Unblock) return blocked.erase(c.trader), done(0);
    if (c.act == Act::MassCancel) {
      done(0);
      return end_all([&](auto& o) {
        const auto [group, sale] = note[{o.trader, o.id}];
        return o.trader == c.trader && (!c.stock || o.stock == c.stock) && (!w.bad || group == w.group) && (!w.sale || w.sale >> (o.side + sale) & 1);
      }, Why::Asked);
    }
    if (day != 1) return refuse(Why::DayOver);
    if (blocked.contains(c.trader)) return refuse(Why::Blocked);
    if (c.stock < 1 || c.stock > kStocks - 1) return refuse(Why::UnknownStock);
    if (w.kind > Act::PostOnly || c.side > 1 || w.sale > 2 || (w.sale && !c.side)) return refuse(Why::BadCommand);
    if (const Why bad = wrong(w.kind, c.price, c.qty); bad != Why::None) return refuse(bad);
    if ((w.kind == Act::Limit || w.kind == Act::PostOnly) && all.size() == room) return refuse(Why::BookFull);
    const Order o{c.id, c.trader, c.stock, c.side, w.kind == Act::Market ? 0 : c.price, c.qty, 0, w.kind == Act::PostOnly};
    note[{c.trader, c.id}] = {w.group, w.sale};
    out.push_back({c.id, c.id, c.qty, o.price, c.qty, c.trader, What::Accepted, Why::None, c.side, false, c.stock});
    go(o, w.kind);
  }
};

std::string trimmed(std::string_view s) { return std::string(s.substr(0, s.find_last_not_of(' ') + 1)); }
// ---- NASDAQ-ORDERS.md once more, on the bytes of a message.
using Values = std::map<int, std::string>;
u64 big(std::string_view m, size_t at, size_t size) {
  u64 v = 0;
  for (char c : m.substr(at, size)) v = v << 8 | u8(c);
  return v;
}
// The options of a message that can be read. Channel 0 is none.
Values options_of(bool from_client, std::string_view m) {
  Values all;
  for (size_t at = slow::find(from_client, m[0])->fixed + 2; at < m.size(); at += 1 + u8(m[at])) all[u8(m[at + 1])] = m.substr(at + 2, u8(m[at]) - 1u);
  if (all.contains(28) && all[28][0] == 0) all.erase(28);
  return all;
}
// Of an order or a mass cancel.
std::string symbol(std::string_view m) { return m.size() < 17 ? "" : m[0] == 'O' ? trimmed(m.substr(10, 8)) : m[0] == 'C' ? trimmed(m.substr(9, 8)) : ""; }
bool in(std::string_view listed, char c) { return listed.find(c) != listed.npos; }
bool is_name(std::string_view s) { return std::all_of(s.begin(), s.end(), [](char c) { return c == ' ' || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }); }
bool is_firm(std::string_view s, std::string_view firm) { return s == "    " || s == firm; }  // Spaces: the account's own.
bool is_market(u64 price) { return price == 0x7FFFFFFF || price == 2'000'000'000; }
// The codes with which an order or a replace can be refused. None: it is taken.
std::set<int> refusals(std::string_view m, const Values& o, std::string_view firm, u16 stock) {
  const bool enter = m[0] == 'O';
  std::set<int> all;
  auto no = [&](bool bad, int code) { if (bad) all.insert(code); };
  const u64 qty = big(m, enter ? 6 : 9, 4), price = big(m, enter ? 18 : 13, 8);
  const char tif = m[enter ? 26 : 21], shown = m[enter ? 27 : 22], sweep = m[enter ? 29 : 23];
  no(qty < 1 || qty > 999'999, 0x13), no(!is_market(price) && (price < 1 || price > 1'073'741'823), 0x1D);
  no(enter && tif == 'E', 0x2E), no(!in(enter ? "03E" : "03", tif), 0x0F), no(!in("YA", shown), 0x03);
  no(sweep == 'Y', 0x08), no(!in("YN", sweep), 0x0F), no(!is_name(m.substr(enter ? 31 : 24, 14)), 0x0F);
  if (enter) no(!in("BSTE", m[5]), 0x09), no(!stock, 0x17), no(!in("APRO", m[28]), 0x0F), no(m[30] != 'N', m[30] == 'R' ? 0x1A : 0x14);
  for (auto& [tag, v] : o) {
    const char c = v[0];
    const bool zero = v.find_first_not_of('\0') == v.npos;
    switch (tag) {
      case 2: no(!is_firm(v, firm), 0x0C); break;
      case 3: no(!zero, 0x0D); break;
      case 4: no(!in("N ", c), c == 'R' ? 0x1A : 0x0F); break;
      case 5: case 13: no(!zero, 0x04); break;
      case 6: no(c != 'L', in("PMRQm", c) ? 0x11 : 0x05); break;
      case 7: case 11: no(!zero, 0x11); break;
      case 9: case 15: no(!zero, 0x0F); break;
      case 10: no(c != 'L', in("PMR", c) ? 0x11 : 0x05); break;
      case 12: no(!in("PN", c) || (c == 'P' && (tif == '3' || is_market(price))), 0x0F); break;
      case 16: no(!in("N ", c), 0x0F); break;
      case 17: no(c != ' ', in("OTQ", c) ? 0x1A : 0x14); break;
      case 25: no(!in("YN", c), 0x0F); break;
      case 27: no(!in("BSTE", c), 0x09); break;  // Only on a replace, which has no code to tell.
      case 29: no(!in("*W", c), 0x40); break;
      case 30: no(v != "**", 0x40); break;
      default: break;
    }
  }
  return all;
}
// Is this the command that the message asks for? `stock` is the number of the symbol in it, or 0.
void right_command(std::string_view m, u16 trader, std::string_view firm, u16 stock, const nasdaq::Translated& t) {
  const Command& c = t.c;
  const Wish w = wish(c);
  if (slow::check(true, m).first != ouch::Read::Ok) return MUST(t.ignored || (c.act == Act::Refuse && m[0] == 'O' && w.code == 0x0F) || (c.act == Act::Swap && m[0] == 'U' && w.bad));
  const Values o = options_of(true, m);
  auto option = [&](int tag) { return o.contains(tag) ? o.at(tag) : std::string(); };
  const u64 channel = big(option(28), 0, 1) << 32;
  const std::string side = option(27), found = option(25);
  auto kind = [&](u64 price, char tif) { return is_market(price) ? Act::Market : tif == '3' ? Act::Ioc : option(12) == "P" ? Act::PostOnly : Act::Limit; };
  auto sells = [&](char s) { MUST(c.side == (s != 'B') && w.sale == (s == 'T' ? 1 : s == 'E' ? 2 : 0)); };
  auto is = [&](Act act, u64 id, u64 target, u64 qty) { MUST(!t.ignored && c.act == act && c.trader == trader && c.id == id && c.target == target && c.qty == qty); };
  switch (m[0]) {
    case 'O': {
      const auto codes = refusals(m, o, firm, stock);
      is(codes.empty() ? Act::Enter : Act::Refuse, channel | big(m, 1, 4), 0, codes.empty() ? big(m, 6, 4) : 0);
      if (!codes.empty()) return MUST(codes.contains(w.code));
      const u64 price = big(m, 18, 8);
      MUST(c.stock == stock && c.price == (is_market(price) ? 0 : price) && w.kind == kind(price, m[26]) && w.group == big(option(24), 0, 2));
      return sells(m[5]);
    }
    case 'U': {
      const bool bad = !refusals(m, o, firm, stock).empty();
      is(Act::Swap, channel | big(m, 5, 4), channel | big(m, 1, 4), bad ? 0 : big(m, 9, 4));
      MUST(bool(w.bad) == bad);
      if (bad) return;
      const u64 price = big(m, 13, 8);
      MUST(c.price == (is_market(price) ? 0 : price) && w.kind == kind(price, m[21]));
      return side.empty() ? MUST(w.sale == 3) : sells(side[0]);
    }
    case 'X': return is(Act::Reduce, 0, channel | big(m, 1, 4), big(m, 5, 4));
    case 'M': {
      const std::string broker = option(26);  // Printable, and if there is anything it begins on the left.
      const bool text = broker.empty() || broker == "    " || (broker[0] != ' ' && std::all_of(broker.begin(), broker.end(), [](char x) { return x >= ' ' && x <= '~'; }));
      if (!in("BSTE", m[5]) || (!found.empty() && !in("YN", found[0])) || !text) return MUST(t.ignored);
      is(Act::Modify, 0, channel | big(m, 1, 4), big(m, 6, 4));
      return sells(m[5]);
    }
    case 'C': {
      const bool any = m.substr(9, 8) == "        ";
      if (!is_firm(m.substr(5, 4), firm) || (!any && !stock) || (!side.empty() && !in("BSTE", side[0]))) return MUST(t.ignored);
      is(Act::MassCancel, channel | big(m, 1, 4), 0, 0);
      return MUST(c.stock == (any ? 0 : stock) && bool(w.bad) == o.contains(24) && w.group == big(option(24), 0, 2) && w.sale == (side.empty() ? 0 : 1 << std::string("BSTE").find(side)));
    }
    case 'D': case 'E':
      if (!is_firm(m.substr(5, 4), firm)) return MUST(t.ignored);
      return is(m[0] == 'D' ? Act::Block : Act::Unblock, channel | big(m, 1, 4), 0, 0);
    default: return is(Act::Query, channel, 0, 0);
  }
}
const char* firm_of(u16 trader) { return trader == 1 ? "FIRM" : "FIR2"; }

struct Follower {
  PretendDisk& disk;
  nasdaq::Tape tape{disk, 4};
  nasdaq::Edge edge{tape.make(), kRoom};
  explicit Follower(PretendDisk& d) : disk(d) {}
};

struct Exchange : World {
  std::unique_ptr<VenueNode> venue = std::make_unique<VenueNode>(kRoom);
  RepairNode repair{16, kRoom};
  Slow slow;
  std::unique_ptr<Matcher> core = std::make_unique<Matcher>(kRoom);
  std::vector<Event> events;
  std::string log;
  PretendDisk disk, other;
  Follower first{disk};
  std::unique_ptr<Follower> second;  // From a state of the first.
  itch::Day day;
  u64 heard = 0;
  std::map<u16, u64> answers;
  u64 records = 0;
  i64 clock = 1'000'000'000'000;
  static constexpr i64 kMidnight = 1'577'682'000'000'000'000;  // Some day, so that the numbers are as large as real ones.
  i64 wall() const { return kMidnight + clock; }
  bool honest = true;  // Nothing came but what a nasdaq_gate writes.

  // The second account: what each order that lives was told to be.
  struct Look {
    char side, capacity, tif;
    std::string firm;  // Whose name the public sees with it.
    u16 group;
    u64 ref;
  };
  bool clients = false;  // Only then is it kept.
  std::map<Slow::Key, Look> looks;
  std::map<u64, std::string> shown;  // The name that the public saw with each order.
  std::map<u16, std::vector<Event>> due;  // What has no answer yet, by account.
  std::string request;  // The message that this record came from.
  u64 newest_ref = 0;

  Exchange() { slow.room = kRoom, venue->start(*this, ""); }
  i64 now() override { return clock; }
  void wake_at(i64) override {}
  void flush() override {}
  void send(NodeId, std::string_view) override {}
  void append(std::string_view record) override {
    log += record, records++;
    // As every reader of a log takes it apart. It throws if this is no record of ours.
    Rec r{};
    r.len = u32(record.size()), r.seq = records;
    const Command c = command_in(r, record.data());
    const std::string tails(record.substr(sizeof c));
    static const bool say = getenv("SAY");  // SAY=1 build/fuzz_outside FILE prints what got into the log.
    if (const Wish w = wish(c); say)
      fprintf(stderr, "%llu: act %d trader %d id %llx target %llx side %d price %u qty %u stock %d, kind %d sale %d group %d, %zu bytes of text\n", (unsigned long long)records, int(c.act), c.trader, (unsigned long long)c.id,
              (unsigned long long)c.target, c.side, c.price, c.qty, c.stock, from_outside(c) ? int(w.kind) : -1, w.sale, w.group, text_of(tails).size());
    due.clear(), request = text_of(tails);
    request.erase(0, sizeof(nasdaq::Stamp));
    if (!is_session_mark(c) && c.act != Act::Login) {
      events.clear(), core->apply(c, events), slow.take(c);
      if (events != slow.out) fprintf(stderr, "record %llu, act %d: %zu events and %zu\n", (unsigned long long)records, int(c.act), events.size(), slow.out.size());
      MUST(events == slow.out && core->resting() == slow.all.size());
      for (auto& e : slow.out)
        if (clients && e.what != What::LevelSet && slow.accounts.contains(e.trader)) due[e.trader].push_back(e);
    }
    repair.follow(c);
    first.edge.follow(c, tails);
    if (second) second->edge.follow(c, tails);
    listen();
  }
  // What the public and the accounts hear.
  void listen() {
    auto& e = first.edge;
    if (!e.begun()) return;
    for (; heard + 1 < e.prices().next(); heard++) {
      const std::string m(e.prices().at(heard + 1));
      const std::string wrong = day.take(m);
      if (!wrong.empty()) fprintf(stderr, "public message %llu: %s\n", (unsigned long long)heard + 1, wrong.c_str());
      MUST(wrong.empty());
      if (in("AF", m[0])) shown[big(m, 11, 8)] = m.substr(36);
      if (m[0] == 'U') shown[big(m, 19, 8)] = shown[big(m, 11, 8)];
    }
    if (honest)
      for (auto& [what, o] : day.odd()) {
        fprintf(stderr, "public message %llu: %s\n", (unsigned long long)o.first, what.c_str());
        MUST(what.empty());
      }
    for (auto& [trader, a] : e.accounts())
      for (u64& n = answers[trader]; n + 1 < a.stream->next(); n++) {
        const std::string m(a.stream->at(n + 1));
        ouch::Outbound x;
        MUST(slow::check(false, m).first == ouch::Read::Ok && ouch::read(m, x) == ouch::Read::Ok);
        if (honest) std::visit([&](auto& y) {
          const char *bad = ouch::unlisted(y), *odd = ouch::inconsistent(y);
          if (bad || odd) fprintf(stderr, "answer %c: %s\n", m[0], bad ? bad : odd);
          MUST(!bad && !odd);
        }, x);
        if (clients) told(trader, m);
      }
    if (clients) all_as_told();
    if (!e.opened() || e.over()) return;
    std::map<std::tuple<u16, bool, u32>, u64> seen, there;
    for (auto& [ref, o] : day.orders()) seen[{o.locate, o.sell, o.price}] += o.left;
    for (u16 stock : {kStock[0], kStock[4], kStock[5]})  // All that there are. Looking at every stock takes most of the time.
      core->each_level(stock, [&](u8 side, u32 price, u64 qty, u32) { there[{stock, side, price}] += qty; });
    if (seen != there)
      for (auto& all : {seen, there}) for (auto& [k, qty] : all) fprintf(stderr, "%s: stock %d side %d price %u: %llu\n", &all == &seen ? "?" : "one of the two", std::get<0>(k), int(std::get<1>(k)), std::get<2>(k), (unsigned long long)qty);
    MUST(seen == there && day.orders().size() == core->resting());
  }
  // One answer. Each thing that happened to an account has one, in the same order, and what is in
  // it follows from that, from the request, and from what was told of the order before.
  void told(u16 trader, std::string_view m) {
    if (m[0] == 'S') return;
    auto& left = due[trader];
    MUST(!left.empty());
    const Event e = left.front();
    left.erase(left.begin());
    const Values o = options_of(false, m);
    const bool readable = slow::check(true, request).first == ouch::Read::Ok;  // Else only its number and channel count.
    Values want = readable ? options_of(true, request) : Values{};
    const std::set<int>& may = slow::find(false, m[0])->tag;
    std::erase_if(want, [&](auto& x) { return !may.contains(x.first); });
    auto same = [&](size_t at, size_t size, size_t there) { return m.substr(at, size) == std::string_view(request).substr(there, size); };
    auto from = [&](char type) { MUST(!request.empty() && request[0] == type); };
    const u64 channel = big(o.contains(28) ? o.at(28) : "", 0, 1) << 32, id = channel | big(m, 9, 4);
    auto firm = [&](char display) { return display == 'A' ? firm_of(trader) : ""; };
    auto fresh = [&](u64 ref) { return MUST(ref > newest_ref), newest_ref = ref; };
    if (in("AUMXGKQ", m[0])) MUST(o == want);  // The others can be about any order, and have only its channel.
    switch (e.what) {
      case What::Accepted:
        MUST(m[0] == 'A' && id == e.order), from('O');
        MUST(same(9, 27, 1) && same(44, 3, 28) && m[47] == 'L' && same(48, 14, 31));
        looks[{trader, id}] = {m[13], m[44], m[34], firm(request[27]), u16(big(want.contains(24) ? want[24] : "", 0, 2)), fresh(big(m, 36, 8))};
        return;
      case What::Replaced: {
        MUST(m[0] == 'U' && id == e.order && (channel | big(m, 13, 4)) == e.request && looks.contains({trader, id})), from('U');
        const Values asked = options_of(true, request);
        Look l = looks[{trader, id}];
        looks.erase({trader, id});
        if (asked.contains(27)) l.side = asked.at(27)[0];
        l.tif = request[21], l.firm = firm(request[22]), l.ref = fresh(big(m, 40, 8));
        MUST(same(9, 8, 1) && m[17] == l.side && big(m, 18, 4) == e.open && same(30, 10, 13) && m[48] == l.capacity && same(49, 1, 23) && m[50] == 'N' && m[51] == (e.open ? 'L' : 'D') && same(52, 14, 24));
        looks[{trader, e.request}] = l;
        return;
      }
      case What::Rejected: {
        MUST(m[0] == 'J' && id == e.request && !request.empty() && in("OU", request[0]));
        const bool enter = request[0] == 'O';
        const std::string name = request.substr(enter ? 31 : 24, 14);
        const auto codes = !enter ? std::set<int>{} : !readable ? std::set<int>{0x0F} : refusals(request, options_of(true, request), firm_of(trader), first.edge.stock(symbol(request)));
        const int why = int(big(m, 13, 2));
        MUST(m.substr(15, 14) == (is_name(name) ? name : std::string(14, ' ')));
        return MUST(!codes.empty() ? codes.contains(why) : !enter ? why == 0x15 : why == (e.why == Why::DayOver ? 0x02 : e.why == Why::Blocked ? 0x0C : 0x0A));
      }
      case What::Done:
        MUST(!request.empty());
        if (request[0] == 'C') return MUST(m[0] == 'X' && id == e.request && same(13, 12, 5));
        if (request[0] == 'Q') return MUST(m[0] == 'Q' && big(m, 9, 4) == (e.qty == ~0u ? e.qty : e.qty + 1));
        return MUST(m[0] == (request[0] == 'D' ? 'G' : 'K') && id == e.request && same(13, 4, 5));
      default: break;
    }
    MUST(id == e.order && looks.contains({trader, id}));
    Look& l = looks[{trader, id}];
    if (e.what == What::Modified) return from('M'), l.side = request[5], MUST(m[0] == 'M' && m[13] == l.side && big(m, 14, 4) == e.open);
    MUST(big(m, 13, 4) == e.qty);
    if (e.what == What::Traded) return MUST(m[0] == 'E' && big(m, 17, 8) == e.price && m[25] == (e.maker ? 'A' : 'R'));
    if (e.why == Why::OwnOrder) return MUST(m[0] == 'D' && m[17] == 'Q');
    const char why = e.why == Why::Asked ? 'U' : e.why == Why::WouldTrade ? 'G' : e.why == Why::DayOver ? 'T' : e.why == Why::NoMoreToTrade && l.tif == '3' ? 'I' : 'Z';
    MUST(e.what == What::Canceled && m[0] == 'C' && m[17] == why);
  }
  // After each record: every order that lives is known to its owner and to the public as what it is.
  void all_as_told() {
    for (auto& [trader, left] : due) MUST(left.empty());
    std::erase_if(looks, [&](auto& l) { return slow.find(l.first.first, l.first.second) == slow.all.end(); });
    std::map<u64, const Look*> by_ref;
    for (auto& o : slow.all) {
      if (!slow.accounts.contains(o.trader)) continue;
      MUST(looks.contains({o.trader, o.id}));
      const Look& l = looks[{o.trader, o.id}];
      const auto [group, sale] = slow.note[{o.trader, o.id}];
      MUST(l.side == "BSTE"[o.side + sale] && l.group == group && l.tif == '0');
      const auto i = day.orders().find(l.ref);
      if (i == day.orders().end() || shown[l.ref] != l.firm) fprintf(stderr, "order %llx of trader %d, for everybody %llu: \"%s\" is shown, not \"%s\"\n", (unsigned long long)o.id, o.trader, (unsigned long long)l.ref, shown[l.ref].c_str(), l.firm.c_str());
      MUST(i != day.orders().end() && shown[l.ref] == l.firm);
      MUST(i->second.left == o.open && i->second.price == o.price && i->second.sell == (l.side != 'B') && i->second.locate == o.stock);
      by_ref[l.ref] = &l;
    }
    for (auto& [ref, o] : day.orders()) MUST(by_ref.contains(ref) || shown[ref].empty());  // Our own format has no names.
  }
  void second_as_first() {
    if (second) MUST(nasdaq::pack({1, 0, 1}, second->tape, second->edge) == nasdaq::pack({1, 0, 1}, first.tape, first.edge) && other.messages == disk.messages);
  }
  void save() {
    second_as_first();  // This one ends here.
    const std::string books = snapshot::state_of(*core);  // From here on our core is one that knows only what is saved, too.
    core = std::make_unique<Matcher>(kRoom), snapshot::put_into(*core, books);
    const std::string state = nasdaq::pack({1, 0, 1}, first.tape, first.edge);
    MUST(nasdaq::good_state(state));
    other = disk, second = std::make_unique<Follower>(other);
    nasdaq::put_into(second->tape, second->edge, {{1, 0, 1}, state});
    MUST(nasdaq::pack({1, 0, 1}, second->tape, second->edge) == state);
  }
  void restart() {
    auto old = std::exchange(venue, std::make_unique<VenueNode>(kRoom));
    each_command(log, [&](const Command& c) { venue->restore(c); });
    const std::string state = snapshot::state_of(*venue);
    MUST(snapshot::state_of(*old) == state);
    venue = std::make_unique<VenueNode>(kRoom), snapshot::put_into(*venue, state);
    venue->start(*this, "");
  }
};

// An OUCH message with the lengths right. Small numbers, so that orders are met again.
std::string message(Input& in, std::map<int, u32>& number, u16 trader) {
  static const std::string kTypes = "OOOOOOUUUXXMCDEQ";
  const u8 pick = in.number(), channel = pick / 16 % 4 ? 0 : 1 + pick / 64;
  const slow::Message& m = *slow::find(true, kTypes[pick % 16]);
  std::string out(m.fixed, 0);
  auto put = [&](size_t at, size_t size, u64 v) { for (size_t i = size; i--; v >>= 8) out[at + i] = char(v); };
  u32& last = number[trader * 256 + channel];
  const u8 back = in.number();
  const u32 mine = back < 230 ? ++last : last - back % 4, old = last - back % 8;
  static constexpr std::array<u64, 16> kAsk{1000, 1001, 1002, 1003, 1000, 1001, 1002, 1003, 0x7FFFFFFF, 2'000'000'000, kPrices, kPrices - 1, 0, ~u64(0), 1'999'999'900, 5};
  out[0] = m.type;
  auto name = [&](size_t at, size_t size, std::string_view s) { std::string x(s); x.resize(size, ' '), out.replace(at, size, x); };
  const u8 side = in.number(), price = in.number();
  const u32 qty = price < 200 ? price / 16u : price < 250 ? 999'999u - price % 2 : 1'000'000u;
  static constexpr std::array<const char*, 4> kNames{"AAA", "BBB", "CCC", "NO"};
  auto terms = [&](size_t p, size_t t) { put(p, 8, kAsk[price % 16]), out[t] = "00000333"[side / 32], out[t + 1] = "YA"[side / 16 % 2]; };
  switch (m.type) {
    case 'O': put(1, 4, mine), out[5] = "BSTE"[side % 4], put(6, 4, qty), name(10, 8, kNames[back % 32 < 28 ? back % 3 : 3]), terms(18, 26), out[28] = 'A', out[29] = 'N', out[30] = 'N', name(31, 14, "mine"); break;
    case 'U': put(1, 4, old), put(5, 4, mine), put(9, 4, qty), terms(13, 21), out[23] = 'N', name(24, 14, ""); break;
    case 'X': put(1, 4, old), put(5, 4, qty); break;
    case 'M': put(1, 4, old), out[5] = "BSTE"[side % 4], put(6, 4, qty); break;
    case 'C': put(1, 4, mine), name(5, 4, side % 8 ? "FIRM" : "OTHR"), name(9, 8, side & 64 ? "" : "AAA"); break;
    case 'D':
    case 'E': put(1, 4, mine), name(5, 4, side % 8 ? "FIRM" : ""); break;
    default: break;
  }
  std::string options;
  auto option = [&](u8 tag, std::string_view v) { options += char(v.size() + 1), options += char(tag), options += v; };
  if (channel) option(28, std::string(1, char(channel)));
  for (u8 left = in.number() % 4; left; left--) {
    const u8 tag = in.number() % 32, value = in.number();
    if (!slow::option_size(tag) || !m.tag.contains(tag) || tag == 28) continue;
    std::string v(slow::option_size(tag), 0);
    if (value < 128) v.back() = char(value % 4);  // Often the default, or a small number.
    else if (tag == 12) v = "P";
    else if (tag == 27) v = std::string(1, "BSTE"[value % 4]);
    else if (tag == 30) v = "**";
    else if (tag == 25) v = std::string(1, "YN"[value % 2]);
    else if (tag == 26 || tag == 2) v = value % 2 ? "FIRM" : "    ";
    else for (char& c : v) c = char(in.number());
    option(tag, v);
  }
  if (m.options == '+' || !options.empty()) out += char(options.size() >> 8), out += char(options.size()), out += options;
  if (const u8 where = in.number(); where >= 200) {  // One byte is another one.
    char& c = out[in.number() % out.size()];
    c = char(c ^ in.number());
  }
  return out;
}
// The same for an input with clients only: mostly good messages, about orders that live, with all
// the things that an order can keep or lose.
std::string good_message(Input& in, Slow& slow, u16 trader) {
  const u8 pick = in.number(), who = in.number(), how = in.number(), terms = in.number(), extra = in.number();
  const char type = pick < 240 ? "OOOOOOUUUUMMMCCX"[pick % 16] : "DEEQ"[pick % 4];
  std::vector<Simple::Order> mine;
  for (auto& o : slow.all)
    if (o.trader == trader) mine.push_back(o);
  const Simple::Order old = mine.empty() ? Simple::Order{1, trader, 1, 0, 0, 0, 0, false} : mine[who % mine.size()];
  const u8 channel = (type == 'U' || type == 'X' || type == 'M') ? u8(old.id >> 32) : who < 192 ? 0 : 1 + who % 2;
  const u32 next = slow.next(trader, channel);
  std::string out(1, type), options;
  auto put = [&](size_t size, u64 v) { while (size--) out += char(v >> 8 * size); };
  auto option = [&](int tag, std::string_view v) { options += char(v.size() + 1), options += char(tag), options += v; };
  auto located = [&](u8 v) { if (v > 3) option(25, std::string(1, v < 6 ? 'Y' : v == 6 ? 'N' : char(in.number()))); };
  // Buyers bid a little less than sellers ask, so many orders wait.
  auto price = [&](bool sells) { put(8, terms < 240 ? 1000 + terms % 4 + 2 * sells : terms < 248 ? 0x7FFFFFFF : u64(kPrices - 1) + terms % 2); };
  auto rest = [&] { out += how % 16 == 15 ? '3' : '0', out += "YA"[how / 16 % 2]; };
  const u32 qty = 1 + terms / 4 % 16, most = how / 64 ? old.open + old.filled : qty;
  const std::string name = "mine          ";
  switch (type) {
    case 'O': {
      const char side = "BBBSSTTE"[how / 32];
      put(4, next), out += side, put(4, qty), out += who / 16 % 4 ? "AAA     " : "BBB     ", price(side != 'B'), rest(), out += "APRO"[how % 4], out += "NN" + name;
      if (extra % 4) option(24, std::string(1, '\0') + char(extra % 4 % 3));  // 0 is one of the groups that can be named.
      located(extra / 4 % 8);
      if (extra / 32 % 4 == 1) option(12, "P");
      if (extra / 128) option(26, "BRKR");
      break;
    }
    case 'U':
      put(4, old.id), put(4, next), put(4, old.filled + qty), price(old.side), rest(), out += 'N', out += name;
      if (const u8 v = extra % 8; v < 5) option(27, std::string(1, v == 4 ? 'B' : old.side ? "STES"[v] : 'B'));
      located(extra / 8 % 8);
      break;
    case 'X': put(4, old.id), put(4, extra % 4 ? most : 0); break;
    case 'M':
      put(4, old.id), out += old.side ? "STTE"[how % 4] : 'B', put(4, most), located(extra % 8);
      if (extra / 128) option(26, extra % 2 ? "BRKR" : "AB  ");
      break;
    case 'C':
      put(4, next), out += "    ", out += extra / 64 ? "        " : "AAA     ";
      if (extra % 4) option(24, std::string(1, '\0') + char(extra % 4 % 3));
      if (const u8 v = extra / 4 % 8; v < 4) option(27, std::string(1, "BSTE"[v]));
      break;
    case 'D': case 'E': put(4, next), out += firm_of(trader); break;
    default: break;
  }
  if (channel) option(28, std::string(1, char(channel)));
  if (std::string("XMQ").find(type) == std::string::npos || !options.empty()) put(2, options.size()), out += options;
  if (const u8 where = in.number(); where >= 248) {  // One byte is another one.
    char& c = out[in.number() % out.size()];
    c = char(c ^ in.number());
  }
  return out;
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Input in(data, size);
  Exchange x;
  std::array<std::string, 2> late;
  std::map<int, u32> number;
  i64 gate = 0;
  u64 nth = 0;
  auto write = [&](int line, std::string_view m) {
    std::string& all = late[size_t(line)];
    all += m;
    try {
      while (true) {
        const std::vector<char> exact(all.begin(), all.end());  // So that one byte too far is noticed.
        const size_t n = command_size(exact.data(), exact.size());
        if (!n || n > exact.size()) break;
        all.erase(0, n);
        x.venue->receive(x, line ? kOwn : kGate, {exact.data(), n});
      }
    } catch (const std::invalid_argument&) {
      all.clear();  // The connection is closed.
    }
    x.venue->wake(x);
  };
  auto hello = [&] {
    Command c{};
    c.act = Act::Gate, c.id = u64(++gate), c.magic = kOutsideMagic;
    late[0].clear(), nth = 0, write(0, bytes(c));
  };
  auto command = [&](Command c, std::string_view text) { write(0, with_text(c, nasdaq::stamped({x.wall(), gate, ++nth}, text))); };
  // What a client says.
  auto say = [&](u16 trader, const std::string& text) {
    const auto t = nasdaq::to_command(text, trader, firm_of(trader), [&](const ouch::Symbol& s) { return x.first.edge.stock(s.view()); });
    right_command(text, trader, firm_of(trader), text.empty() ? 0 : x.first.edge.stock(symbol(text)), t);
    if (!t.ignored) command(t.c, text);
  };
  // In the end each order is replaced by one like it, and goes with those of its group and kind.
  // So whatever was lost about it on the way is noticed now.
  auto farewell = [&] {
    auto message = [&](char type, u16 trader, u64 channel, const std::string& fields, std::string options) {
      if (channel) options += std::string("\2\34") + char(channel);
      say(trader, type + fields + char(options.size() >> 8) + char(options.size()) + options);
    };
    auto four = [](u64 v) { return std::string{char(v >> 24), char(v >> 16), char(v >> 8), char(v)}; };
    for (u16 trader : {u16(1), u16(2)}) message('E', trader, 0, four(x.slow.next(trader, 0)) + firm_of(trader), "");
    for (const auto& o : std::list(x.slow.all))
      if (o.trader < 3) message('U', o.trader, o.id >> 32, four(o.id) + four(x.slow.next(o.trader, o.id >> 32)) + four(o.open + o.filled) + four(0) + four(o.price) + "0" + (x.looks[{o.trader, o.id}].firm.empty() ? "Y" : "A") + "Nlast          ", "");
    while (true) {
      const auto o = std::find_if(x.slow.all.begin(), x.slow.all.end(), [](auto& i) { return i.trader < 3; });
      if (o == x.slow.all.end()) break;
      const auto [trader, id] = Slow::Key(o->trader, o->id);
      const Exchange::Look l = x.looks[{trader, id}];
      u64 channel = 0;
      while (!x.slow.next(trader, channel)) channel++;
      message('C', trader, channel, four(x.slow.next(trader, channel)) + "            ", std::string("\3\30") + char(l.group >> 8) + char(l.group) + "\2\33" + l.side);
      MUST(x.slow.find(trader, id) == x.slow.all.end());
    }
  };
  hello();
  const u8 begin = in.number();
  if (begin >= 200 || begin % 8) {  // The day begins as it should. Else the steps have to do it.
    Command c{};
    c.magic = kOutsideMagic;
    auto put = [&](Act act, std::string_view text) { c.act = act, command(c, text); };
    put(Act::Day, bytes(nasdaq::DayText{Exchange::kMidnight, {'D', 'A', 'Y', '1', '1', '1', '1', '1', '1', '1'}, {}}));
    c.stock = 1, put(Act::List, "AAA"), c.stock = 2, put(Act::List, "BBB"), c.stock = kStocks - 1, put(Act::List, "CCC"), c.stock = 0;
    c.trader = 1, put(Act::Account, "ONE   FIRM"), c.trader = 2, put(Act::Account, "TWO   FIR2"), c.trader = 0;
    put(Act::OpenDay, "");
    x.clients = begin >= 200;
  }
  while (!in.left.empty()) {
    const u8 what = in.number();
    x.clock += what;
    if (x.clients && (what % 16 < 10 || what % 16 == 12)) {
      const u16 trader = u16(1 + what / 16 % 2);
      say(trader, good_message(in, x.slow, trader));
      continue;
    }
    switch (what % 16) {
      case 0: case 1: case 2: case 3: {  // A command with any values.
        x.honest = false;
        Command c{};
        Wish w{};
        const u8 act = in.number(), who = in.number(), price = in.number(), back = in.number(), more = in.number();
        c.act = Act(act < 240 ? 8 + act % 15 : act), c.trader = u16(1 + who % 4), c.side = who / 4 % 2, c.price = kPrice[price % 8], c.qty = price / 8, c.stock = kStock[back % 8], c.magic = kOutsideMagic;
        const u64 channel = who / 8 % 4 ? 0 : who / 32 % 4;
        u32& last = number[c.trader * 256 + int(channel)];
        c.id = channel << 32 | (back / 8 % 16 ? ++last : last), c.target = channel << 32 | (last - back / 8 % 8);
        w.kind = Act(more % 5), w.sale = u8(more / 5 % 4), w.bad = more / 20 % 8 == 7, w.group = more / 160;
        set_wish(c, w);
        if (const u8 odd = in.number(); odd >= 200) {
          char raw[sizeof c];
          memcpy(raw, &c, sizeof c), raw[odd % 46] = char(in.number()), memcpy(&c, raw, sizeof c);
        }
        std::string text(in.bytes(in.number() % 64));
        if (what / 16 % 2) text = message(in, number, c.trader);
        what / 32 % 4 ? command(c, text) : write(0, with_text(c, text));
        break;
      }
      case 4: case 5: case 6: case 7: case 8: case 9: {  // What a client says.
        const u16 trader = u16(1 + what / 16 % 2);
        say(trader, message(in, number, trader));
        break;
      }
      case 10: case 11: {  // Our own format.
        const u8 kind = in.number(), price = in.number();
        Command c{};
        c.trader = u16(3 + kind % 2), c.program = 1, c.magic = kCommandMagic, c.act = Act::Login;
        auto& all = x.venue->reports(c.trader);
        c.id = all.size(), c.target = u64(all.session_of(all.size()));
        write(1, bytes(c));
        c.act = Act(kind / 2 % 6), c.id = ++number[-c.trader], c.target = c.id - 1 - kind / 16, c.side = price % 2, c.price = kPrice[price / 2 % 6], c.qty = 1 + price / 16, c.stock = kStock[kind / 16 % 6];
        write(1, bytes(c));
        if (x.venue->book().is_outside(c.trader)) number[-c.trader]--;
        break;
      }
      case 12: x.honest = false, write(what / 16 % 2, in.bytes(in.number())); break;
      case 13: what / 16 % 4 ? x.save() : (x.restart(), hello()); break;
      case 14: hello(); break;
      case 15: {
        Command c{};
        c.magic = kOutsideMagic, c.act = what / 16 == 15 ? Act::EndDay : what / 16 == 14 ? Act::OpenDay : Act::Day, command(c, "");
        break;
      }
    }
  }
  if (x.clients) farewell();
  x.second_as_first();
  x.restart();
  u64 changes = 0;
  RepairNode again(16, kRoom);
  each_command(x.log, [&](const Command& c) { again.follow(c), changes++; });
  MUST(changes && again.changes() == x.venue->changes() && x.repair.changes() == again.changes());
  return 0;
}
#pragma clang attribute pop
