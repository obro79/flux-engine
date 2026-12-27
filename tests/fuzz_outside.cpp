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
//   - if all came from OUCH messages, each answer is one that the document allows
#define main match_main  // For its simple book. Its tests are not run here.
#include "match.cpp"
#undef main
#include <memory>
#include <set>

#include "fuzz_help.hpp"
#include "fuzz_ouch.hpp"
#include "gate_disk.hpp"
#include "nasdaq/itch_day.hpp"
#include "nasdaq/rules.hpp"
#include "nasdaq/saved.hpp"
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
  Matcher core{kRoom};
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

  Exchange() { slow.room = kRoom, venue->start(*this, ""); }
  i64 now() override { return clock; }
  void wake_at(i64) override {}
  void flush() override {}
  void send(NodeId, std::string_view) override {}
  void append(std::string_view record) override {
    log += record, records++;
    // As every reader of a log takes it apart. It throws if this is no record of ours.
    const Rec r{.len = u32(record.size()), .seq = records};
    const Command c = command_in(r, record.data());
    const std::string tails(record.substr(sizeof c));
    static const bool say = getenv("SAY");  // SAY=1 build/fuzz_outside FILE prints what got into the log.
    if (const Wish w = wish(c); say)
      fprintf(stderr, "%llu: act %d trader %d id %llx target %llx side %d price %u qty %u stock %d, kind %d sale %d group %d, %zu bytes of text\n", (unsigned long long)records, int(c.act), c.trader, (unsigned long long)c.id,
              (unsigned long long)c.target, c.side, c.price, c.qty, c.stock, from_outside(c) ? int(w.kind) : -1, w.sale, w.group, text_of(tails).size());
    if (!is_session_mark(c) && c.act != Act::Login) {
      events.clear(), core.apply(c, events), slow.take(c);
      if (events != slow.out) fprintf(stderr, "record %llu, act %d: %zu events and %zu\n", (unsigned long long)records, int(c.act), events.size(), slow.out.size());
      MUST(events == slow.out && core.resting() == slow.all.size());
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
      }
    if (!e.opened() || e.over()) return;
    // A text that is a good message, but not the one that the command was made from, can turn a
    // sale into a purchase for the public. ALL=1 looks at that too.
    static const bool all_of_it = getenv("ALL");
    std::map<std::tuple<u16, bool, u32>, u64> shown, there;
    const bool sides = honest || all_of_it;
    for (auto& [ref, o] : day.orders()) shown[{o.locate, sides && o.sell, o.price}] += o.left;
    for (u16 stock : {kStock[0], kStock[4], kStock[5]})  // All that there are. Looking at every stock takes most of the time.
      core.each_level(stock, [&](u8 side, u32 price, u64 qty, u32) { there[{stock, sides && side, price}] += qty; });
    if (shown != there)
      for (auto& all : {shown, there}) for (auto& [k, qty] : all) fprintf(stderr, "%s: stock %d side %d price %u: %llu\n", &all == &shown ? "?" : "one of the two", std::get<0>(k), int(std::get<1>(k)), std::get<2>(k), (unsigned long long)qty);
    MUST(shown == there && day.orders().size() == core.resting());
  }
  void save() {
    const std::string state = nasdaq::pack({1, 0, 1}, first.tape, first.edge);
    MUST(nasdaq::good_state(state));
    other = disk, second = std::make_unique<Follower>(other);
    nasdaq::put_into(second->tape, second->edge, {{1, 0, 1}, state});
    MUST(nasdaq::pack({1, 0, 1}, second->tape, second->edge) == state);
  }
  void restart() {
    auto old = std::exchange(venue, std::make_unique<VenueNode>(kRoom));
    each_command(log, [&](const Command& c) { venue->restore(c); });
    MUST(snapshot::state_of(*old) == snapshot::state_of(*venue));
    venue->start(*this, "");
  }
};

// Wish::bad is a bool, and a byte that is neither 0 nor 1 there is undefined behavior in the core.
// ALL=1 leaves it as it is, and finds that at once. Else nothing behind it would be found.
void mend(Command& c) {
  if (!getenv("ALL")) reinterpret_cast<char*>(&c)[offsetof(Command, program) + offsetof(Wish, bad)] &= 1;
}
// An order that wants its firm shown, of a trader whose Account had a text without sense. The core
// takes both, and Edge dies of the order. ALL=1 lets it through.
bool nameless(Exchange& x, const Command& c, std::string_view tails) {
  const std::string text = text_of(tails);
  constexpr size_t kDisplayO = sizeof(nasdaq::Stamp) + 27, kDisplayU = sizeof(nasdaq::Stamp) + 22;
  return !getenv("ALL") && from_outside(c) && (c.act == Act::Enter || c.act == Act::Swap) && !x.first.edge.find(c.trader) && text.size() > kDisplayO && (text[kDisplayO] == 'A' || text[kDisplayU] == 'A');
}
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
        Command c;
        memcpy(&c, exact.data(), sizeof c), mend(c);
        std::vector<char> message(exact.begin(), exact.begin() + long(n));
        if (from_outside(c)) memcpy(message.data(), &c, sizeof c);
        // A time of day from before 1900 or after 2100 is more than Edge can count with. ALL=1 leaves it.
        if (from_outside(c) && !getenv("ALL") && text_of({message.data() + sizeof c, n - sizeof c}).size() >= sizeof(nasdaq::Stamp)) message[sizeof c + 2 + 7] = 0x15;
        all.erase(0, n);
        if (!nameless(x, c, {message.data() + sizeof c, n - sizeof c})) x.venue->receive(x, line ? kOwn : kGate, {message.data(), n});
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
  hello();
  if (in.number() % 8) {  // The day begins as it should. Else the steps have to do it.
    Command c{};
    c.magic = kOutsideMagic;
    auto put = [&](Act act, std::string_view text) { c.act = act, command(c, text); };
    put(Act::Day, bytes(nasdaq::DayText{Exchange::kMidnight, {'D', 'A', 'Y', '1', '1', '1', '1', '1', '1', '1'}, {}}));
    c.stock = 1, put(Act::List, "AAA"), c.stock = 2, put(Act::List, "BBB"), c.stock = kStocks - 1, put(Act::List, "CCC"), c.stock = 0;
    c.trader = 1, put(Act::Account, "ONE   FIRM"), c.trader = 2, put(Act::Account, "TWO   FIR2"), c.trader = 0;
    put(Act::OpenDay, "");
  }
  while (!in.left.empty()) {
    const u8 what = in.number();
    x.clock += what;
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
          mend(c);
        }
        std::string text(in.bytes(in.number() % 64));
        if (what / 16 % 2) text = message(in, number, c.trader);
        what / 32 % 4 ? command(c, text) : write(0, with_text(c, text));
        break;
      }
      case 4: case 5: case 6: case 7: case 8: case 9: {  // What a client says.
        const u16 trader = u16(1 + what / 16 % 2);
        const std::string text = message(in, number, trader);
        const auto t = nasdaq::to_command(text, trader, trader == 1 ? "FIRM" : "FIR2", [&](const ouch::Symbol& s) { return x.first.edge.stock(s.view()); });
        if (!t.ignored) command(t.c, text);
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
  if (x.second) MUST(nasdaq::pack({1, 0, 1}, x.second->tape, x.second->edge) == nasdaq::pack({1, 0, 1}, x.first.tape, x.first.edge) && x.other.messages == x.disk.messages);
  x.restart();
  u64 changes = 0;
  RepairNode again(16, kRoom);
  each_command(x.log, [&](const Command& c) { again.follow(c), changes++; });
  MUST(changes && again.changes() == x.venue->changes() && x.repair.changes() == again.changes());
  return 0;
}
