// The commands that nasdaq_gate puts into the log (Wish in match.hpp), and the small parts
// around them.
//
//   build/outside               checks by hand, and snapshots in the middle of random commands
//   build/outside trace N SEED  commands and events, for tests/reference_outside.py
#include "nasdaq/file_stream.hpp"
#include "nasdaq/gate.hpp"
#include "snapshot_world.hpp"
#include "venue_io.hpp"
using namespace flux;

namespace {
constexpr u32 kFew = 120;  // Orders at once. Full now and then.

// Four traders from outside and three of our own, in three stocks, near one price. All kinds of
// commands, some of them nonsense, over one day. The middle of `most` commands is the busy part.
struct Flow {
  Random rnd;
  u64 most, n = 0;
  std::array<u64, 8> id{};
  std::array<std::array<u32, 8>, 8> number{};  // By trader and channel.
  static u32 price(u64 roll) { return 1000 + u32(roll); }
  Command next() {
    Command c{};
    Wish w{};
    c.magic = kCommandMagic, c.t = i64(++n);
    const u64 roll = rnd.below(1000);
    c.trader = u16(1 + rnd.below(7)), c.side = u8(rnd.below(2)), c.price = price(rnd.below(8)) + (c.side ? 3 : 0), c.qty = 1 + u32(rnd.below(60));
    c.stock = u16(1 + rnd.below(3));
    auto finish = [&](Act act) { return c.act = act, c.magic = kOutsideMagic, set_wish(c, w), c; };
    if (n < 40) {  // Some orders before anybody is an account, also of those who want to be one.
      if (rnd.below(8) == 0) return c.trader = u16(1 + rnd.below(4)), finish(Act::Account);
    } else if (n == 40) {
      return finish(Act::Day);
    } else if (n == most - most / 10) {
      return finish(Act::EndDay);
    } else if (roll < 5) {
      return c.trader = u16(rnd.below(20) ? 1 + rnd.below(4) : rnd.below(300)), finish(rnd.below(3) ? Act::Account : Act::Day);
    }
    if (c.trader > 4 || n < 40 || rnd.below(50) == 0) {  // Our own format. Also from somebody who is an account.
      c.id = ++id[c.trader] | u64(1) << 41;               // Apart from the numbers of the others, so that both can be told apart here.
      c.act = roll < 500 ? Act::Limit : roll < 550 ? Act::PostOnly : roll < 600 ? Act::Ioc : roll < 900 ? Act::Cancel : Act::Replace;
      c.target = (id[c.trader] - rnd.below(std::min<u64>(id[c.trader], 20))) | u64(1) << 41;
      return c;
    }
    const u64 channel = rnd.below(4) ? 0 : 1 + rnd.below(3);
    u32& last = number[c.trader][channel];
    const u32 mine = roll % 37 ? last + 1 + u32(rnd.below(30) ? 0 : rnd.below(5)) : last - u32(rnd.below(std::min<u32>(last + 1, 3)));
    c.id = channel << 32 | mine;
    const u32 recent = last - u32(rnd.below(std::min<u32>(last + 1, 15)));
    w.kind = Act(rnd.below(10) ? rnd.below(4) : 0), w.sale = u8(c.side ? rnd.below(3) : 0), w.group = u16(rnd.below(3));
    if (rnd.below(60) == 0) switch (rnd.below(8)) {
        case 0: c.price = u32(rnd.below(2)) * kPrices; break;
        case 1: c.qty = u32(rnd.below(2)) * (kMaxQty + 1); break;
        case 2: c.stock = u16(rnd.below(2) * 65'535); break;
        case 3: c.side = u8(rnd.below(256)); break;
        case 4: w.kind = Act(rnd.below(256)); break;
        case 5: w.sale = u8(rnd.below(256)); break;
        case 6: c.id |= rnd.below(1 << 20) << 40; break;
        case 7: c.trader = u16(rnd.below(2) ? 0 : rnd.below(65'536)); break;
      }
    if (roll < 480) return last = std::max(last, mine), finish(Act::Enter);
    c.target = channel << 32 | recent;
    if (roll < 700) {
      if (rnd.below(3)) w.sale = 3;
      w.bad = rnd.below(20) == 0;
      return last = std::max(last, mine), finish(Act::Swap);
    }
    if (roll < 850) return c.id = 0, c.qty = rnd.below(2) ? 0 : c.qty, finish(Act::Reduce);
    if (roll < 940) return c.id = 0, finish(Act::Modify);
    last = std::max(last, mine);
    if (roll < 955) return c.stock = u16(rnd.below(4)), w.sale = u8(rnd.below(16)), w.bad = rnd.below(2), finish(Act::MassCancel);
    if (roll < 965) return finish(Act::Block);
    if (roll < 980) return finish(Act::Unblock);
    if (roll < 990) return finish(Act::Query);
    return w.code = u16(rnd.below(64)), finish(Act::Refuse);
  }
};

void trace(u64 commands, u64 start) {
  Matcher m(kFew);
  Flow flow{{start * 2654435769 + 1}, commands};
  std::vector<Event> out;
  for (u64 i = 0; i < commands; i++) {
    const Command c = flow.next();
    out.clear();
    m.apply(c, out);
    const u32 n = u32(out.size());
    fwrite(&c, sizeof c, 1, stdout), fwrite(&n, sizeof n, 1, stdout), fwrite(out.data(), sizeof(Event), n, stdout);
  }
}

// A core that comes out of a snapshot goes on like the one that it was taken of.
void snapshots() {
  for (seed = 1; seed <= 30; seed++) {
    Flow flow{{seed * 2654435769 + 1}, 3000};
    Matcher a(kFew);
    std::vector<Event> x, y;
    const u64 at = flow.rnd.below(3000);
    for (u64 i = 0; i < at; i++) a.apply(flow.next(), x);
    snapshot::Writer w, again;
    a.carry(w);
    Matcher b(kFew);
    snapshot::Reader r{w.out};
    b.carry(r);
    CHECK(r.in.empty());
    b.carry(again);
    CHECK(w.out == again.out);
    x.clear();
    for (u64 i = at; i < 3000; i++) {
      const Command c = flow.next();
      a.apply(c, x), b.apply(c, y);
      CHECK(x == y);
      x.clear(), y.clear();
    }
  }
  printf("ok   a snapshot in the middle changes nothing\n");
}

nasdaq::Edge::Make in_memory() {
  return [](const std::string& s, u16) { return std::make_unique<soup::Stream>(s); };
}
// The parts that need more orders than a test of the real programs can send.
// When a gateway opens its doors. One exchange without a second machine: here nobody else could
// have more, so a client must never see a stream that was not read to its end.
void doors() {
  Outside w;
  i64 now = 1;
  auto in_memory = [](const std::string& s, u16) -> std::unique_ptr<soup::Messages> { return std::make_unique<soup::Stream>(s); };
  size_t at = 0;
  auto read = [&](nasdaq::Gate& g, size_t to) {
    for (Command c; at < to; at += whole_size(c)) memcpy(&c, w.log.data() + at, sizeof c), g.follow(c, std::string_view(w.log).substr(at + sizeof c, whole_size(c) - sizeof c));
  };
  auto talk = [&](nasdaq::Gate& g, VenueNode& v) {
    std::string& all = g.to_exchange();
    for (Command c; !all.empty(); all.erase(0, whole_size(c))) memcpy(&c, all.data(), sizeof c), v.receive(w, 20, all.substr(0, whole_size(c)));
    std::string back;
    for (auto& [to, m] : w.out)
      if (to == 20) back += m;
    w.out.clear(), g.exchange_said(now, back);
  };
  std::vector<std::string> sent;
  auto tick = [&](nasdaq::Gate& g) { g.tick(now, 1, [](i64) { return i64(0); }, [&](std::string_view m) { sent.emplace_back(m); }); };
  const auto setup = nasdaq::Setup::read("stock 1 AAPL\naccount A a 1 FIRM\n");

  auto v = std::make_unique<VenueNode>(100);
  v->start(w, "");
  {
    nasdaq::Gate g(in_memory, 100, {});
    g.configure(setup);
    g.exchange_opened(1, 1), talk(g, *v);
    CHECK(g.connected() && !g.open());
    read(g, w.log.size()), g.at_end(1);
    CHECK(!g.open());  // The day has no name yet.
    tick(g), talk(g, *v), read(g, w.log.size());
    CHECK(g.open());
  }
  const std::string before = w.log;
  v = std::make_unique<VenueNode>(100);
  v->start(w, before);
  nasdaq::Gate g(in_memory, 100, {});
  g.configure(setup);
  g.exchange_opened(1, 2), talk(g, *v);
  at = 0, read(g, before.size()), g.at_end(1);
  CHECK(!g.open());  // Everything but the mark of the session that let us in. There is more to come.
  read(g, w.log.size());
  CHECK(!g.open());  // The mark, but perhaps not the end.
  g.at_end(1);
  CHECK(g.open());
  // Whoever led before may have died before it sent the last prices. So they come once more.
  sent.clear(), tick(g);
  mold::Header h;
  CHECK(!sent.empty() && mold::read_header(sent[0], h) && h.first == 1 && h.count == g.edge().prices().next() - 1);
  // An account has one connection, the newest. What comes on the old one does not count any more.
  auto login = [&](u32 id) {
    soup::Client c("A", "a");
    c.connected(1), g.client_opened(id, 1), g.client_said(id, 1, 1, c.output());
  };
  login(1);
  CHECK(g.client(1)->logged_in());
  login(2);
  CHECK(!g.client(1)->logged_in() && g.client(1)->should_close() && g.client(2)->logged_in());
  // When there is no room, whoever is here longest without a login goes, and nobody else.
  CHECK(g.to_make_room() == 1);  // Not even heard of its end yet.
  g.client_closed(1);
  CHECK(g.to_make_room() == 0);
  g.client_opened(3, 1), g.client_opened(4, 1);
  CHECK(g.to_make_room() == 3);
  g.client_closed(3), g.client_closed(4);
  // Nobody reads what we say about a hundred thousand messages without sense. So we stop saying it.
  auto says = [&](std::string_view m, int times) {
    std::string all;
    for (int i = 0; i < times; i++) soup::put_packet(all, soup::Type::UnsequencedData, m);
    g.client_said(2, now, 1, all);
  };
  talk(g, *v), read(g, w.log.size());  // It has said what time it is.
  CHECK(!g.waits());
  says("~", 100'000);
  CHECK(g.ignored == 100'000 && g.client(2)->output().size() < 70'000 && !g.waits());
  g.client(2)->sent(now, g.client(2)->output().size());
  g.exchange_lost();
  CHECK(!g.open() && g.client(2)->should_close());
  g.client_closed(2), g.exchange_opened(now, 3), talk(g, *v), read(g, w.log.size()), g.at_end(now), login(2);
  CHECK(g.client(2)->logged_in());
  // The session ends, and there is something on its way. It still gets its answer, and what comes
  // now is not taken any more.
  auto all_answers = [&] { talk(g, *v), read(g, w.log.size()), g.at_end(now); };
  g.configure(nasdaq::Setup::read("stock 1 AAPL\naccount A a 1 FIRM\nend-of-day\n"));
  for (int i = 0; i < 198; i++, w.clock = now += 50'000'000) tick(g), all_answers();
  CHECK(g.edge().over() && !g.edge().prices().over() && g.open());
  const u64 next = g.edge().find(1)->stream->next();
  says("Q", 1), w.clock = now += 200'000'000, tick(g);
  CHECK(g.waits() && !g.edge().prices().over());
  says("Q", 1), all_answers();
  CHECK(!g.waits() && g.edge().find(1)->stream->next() == next + 1);
  tick(g);
  CHECK(g.edge().prices().over() && g.client(2)->why() == soup::Closed::SessionOver);
  // He can not log in again, so he keeps his place until he has all of it.
  CHECK(!g.client(2)->output().empty() && g.to_make_room() == 0);
  // The other machine can still get something into the log after this one has ended the session.
  Command late{};
  late.act = Act::Query, late.trader = 1, late.t = now, late.magic = kOutsideMagic;
  g.follow(late, "");
  CHECK(g.edge().find(1)->stream->next() == next + 1);
  printf("ok   nobody is let in before the log was read to its end, and nothing is said after the session\n");
}
// One exchange with its log, one gateway, and all the time in the world.
struct Room {
  Outside w;
  VenueNode venue{1000};
  std::unique_ptr<nasdaq::Gate> gate;
  size_t at = 0;
  Room(const char* setup, nasdaq::Gate::Times t) : gate(std::make_unique<nasdaq::Gate>(in_memory(), 1000, t)) {
    venue.start(w, ""), gate->configure(nasdaq::Setup::read(setup)), gate->exchange_opened(w.clock, 1);
    for (int i = 0; i < 6; i++) read(), turn();
    CHECK(gate->open());
  }
  void read() {
    for (Command c; at < w.log.size(); at += whole_size(c)) memcpy(&c, w.log.data() + at, sizeof c), gate->follow(c, std::string_view(w.log).substr(at + sizeof c, whole_size(c) - sizeof c));
    gate->at_end(w.clock);
  }
  void turn(i64 pass = 1'000'000) {
    w.clock += pass;
    gate->tick(w.clock, w.clock, [](i64) { return i64(0); }, [](std::string_view) {});
    std::string& all = gate->to_exchange();
    for (Command c; !all.empty(); all.erase(0, whole_size(c))) memcpy(&c, all.data(), sizeof c), venue.receive(w, 20, all.substr(0, whole_size(c)));
    std::string back;
    for (auto& [to, m] : w.out)
      if (to == 20) back += m;
    w.out.clear(), gate->exchange_said(w.clock, back);
  }
  void login(u32 id) {
    soup::Client c("A", "a");
    c.connected(w.clock), gate->client_opened(id, w.clock), say(id, c.output());
    CHECK(gate->client(id)->logged_in());
  }
  void say(u32 id, std::string_view m) { gate->client_said(id, w.clock, w.clock, m); }
};
// The two machines end the session at different moments, and what somebody sends in the last one is
// still written down. So the log goes on after the end, and whoever follows it has to live with that.
void after_the_end() {
  nasdaq::Gate::Times t;
  t.linger = 100'000'000;
  Room r("stock 1 AAPL\naccount A a 1 FIRM\n", t);
  std::string text, packet;
  ouch::write(text, ouch::EnterOrder{1, ouch::Side::Buy, 5, "AAPL", 1000, ouch::TimeInForce::Day, ouch::Display::Visible, ouch::Capacity::Principal, ouch::YesNo::No, ouch::CrossType::Continuous, "", {}});
  soup::put_packet(packet, soup::Type::UnsequencedData, text);
  r.login(1), r.gate->configure(nasdaq::Setup::read("stock 1 AAPL\naccount A a 1 FIRM\nend-of-day\n"));
  while (!r.gate->edge().over()) r.turn(), r.read();
  for (int i = 0; i < 90; i++) r.turn(), r.read();
  // In the last moment. Its answer is still a part of the session.
  auto& mine = *r.gate->edge().find(1)->stream;
  const u64 before = mine.next();
  r.say(1, packet), r.turn(20'000'000);
  CHECK(!mine.over());
  r.say(1, packet);  // Too late.
  CHECK(r.gate->to_exchange().empty());
  r.read(), r.turn(), r.read();
  CHECK(mine.over() && mine.next() == before + 1 && r.gate->client(1)->why() == soup::Closed::SessionOver);
  // One from the other machine, whose session goes on a little longer.
  Command c{};
  c.act = Act::Query, c.trader = 1, c.magic = kOutsideMagic, c.t = r.w.clock;
  r.gate->follow(c, {}), r.turn();
  CHECK(mine.next() == before + 1);
  printf("ok   what comes at the end of the session has its answer, and what comes after it does no harm\n");
}
// Somebody who sends nonsense and reads nothing costs us no more memory than anybody who reads slowly.
void never_reads() {
  Room r("stock 1 AAPL\naccount A a 1 FIRM\n", {});
  r.login(1);
  std::string nonsense;
  while (nonsense.size() < 60'000) soup::put_packet(nonsense, soup::Type::UnsequencedData, "");
  for (int i = 0; i < 20; i++) r.say(1, nonsense), r.turn(), r.read();
  CHECK(r.gate->ignored == 20 * nonsense.size() / 3 && r.gate->client(1)->output().size() < 70'000);
  printf("ok   who sends nonsense and never reads does not fill our memory\n");
}
// The other machine takes over, and it was started ten days before this one. Until its gateway has said what
// time it is, all that is known is how long after the takeover something happened.
void other_clock() {
  constexpr i64 kHour = 3600'000'000'000;
  nasdaq::Edge edge(in_memory(), 100);
  auto put = [&](Act act, i64 t, i64 wall, std::string_view text) {
    Command c{};
    c.act = act, c.stock = act == Act::List, c.magic = kOutsideMagic, c.t = t;
    const std::string whole = with_text(c, nasdaq::stamped({wall, 1, 1}, text));
    memcpy(&c, whole.data(), sizeof c), edge.follow(c, std::string_view(whole).substr(sizeof c));
  };
  auto order = [&](i64 t, u64 id) {  // In our own format, so it says nothing of the time of day.
    Command c{};
    c.t = t, c.trader = 9, c.id = id, c.act = Act::Limit, c.price = c.qty = c.stock = 1, c.magic = kCommandMagic;
    edge.follow(c);
    itch::AddOrder m;
    memcpy(&m, edge.prices().at(edge.prices().next() - 1).data(), sizeof m);
    return i64(u64(m.head.time));
  };
  put(Act::Day, 5 * kHour, 10 * kHour, bytes(nasdaq::DayText{0, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'}, {}}));
  put(Act::List, 5 * kHour, 10 * kHour, "AAPL"), put(Act::OpenDay, 5 * kHour, 10 * kHour, "");
  CHECK(order(6 * kHour, 1) == 11 * kHour);
  edge.follow(session_mark(250 * kHour));
  CHECK(order(250 * kHour + 7, 2) == 11 * kHour + 7);
  put(Act::Day, 251 * kHour, 12 * kHour, "");  // That is what a gateway says first.
  CHECK(order(252 * kHour, 3) == 13 * kHour && edge.session() == "ABCDEFGHIJ");
  Room r("stock 1 AAPL\naccount A a 1 FIRM\n", {});
  const i64 was = r.gate->edge().newest().wall;
  r.w.clock += kHour, r.gate->exchange_opened(r.w.clock, 2);
  for (int i = 0; i < 3; i++) r.turn(), r.read();
  CHECK(r.gate->open() && r.gate->edge().newest().wall > was + kHour);
  printf("ok   a machine with another clock takes over, and the time of day goes on\n");
}
void limits() {
  std::vector<Event> e;
  nasdaq::Edge edge(in_memory(), 3000);
  auto put = [&](Act act, u16 trader, u16 stock, std::string_view text) {
    Command c{};
    c.act = act, c.trader = trader, c.stock = stock, c.magic = kOutsideMagic, c.t = 1;
    const std::string whole = with_text(c, nasdaq::stamped({1'000'000'000'000, 1, 1}, text));
    memcpy(&c, whole.data(), sizeof c);
    CHECK(whole.size() == whole_size(c) && good_tails(c, std::string_view(whole).substr(sizeof c)));
    edge.follow(c, std::string_view(whole).substr(sizeof c));
  };
  auto send = [&](u16 trader, const ouch::Inbound& m) {
    std::string text;
    ouch::write(text, m);
    const auto t = nasdaq::to_command(text, trader, "FIRM", [&](const ouch::Symbol& s) { return edge.stock(s.view()); });
    CHECK(!t.ignored);
    const std::string whole = with_text(t.c, nasdaq::stamped({1'000'000'000'000, 1, 1}, text));
    Command c;
    memcpy(&c, whole.data(), sizeof c);
    edge.follow(c, std::string_view(whole).substr(sizeof c));
  };
  auto last = [&](u16 trader) {
    ouch::Outbound m;
    auto& s = *edge.find(trader)->stream;
    CHECK(ouch::read(s.at(s.next() - 1), m) == ouch::Read::Ok);
    return m;
  };
  put(Act::Day, 0, 0, bytes(nasdaq::DayText{0, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'}, {}}));
  put(Act::List, 0, 5, "AAPL"), put(Act::Account, 1, 0, "ONE   FIRM"), put(Act::Account, 2, 0, "TWO   FIR2"), put(Act::OpenDay, 0, 0, "");
  CHECK(edge.opened() && edge.session() == "ABCDEFGHIJ" && edge.accounts().size() == 2 && edge.find(2)->user == "TWO");
  ouch::EnterOrder o{1, ouch::Side::Sell, 1, "AAPL", 1000, ouch::TimeInForce::Day, ouch::Display::Visible, ouch::Capacity::Principal, ouch::YesNo::No, ouch::CrossType::Continuous, "", {}};
  for (u32 i = 1; i <= 3000; i++) o.user_ref_num = i, send(1, o);
  // The book is full.
  o.user_ref_num = 3001, send(1, o);
  CHECK(std::get<ouch::Rejected>(last(1)).reason == ouch::RejectReason::ProcessingError);
  // One order meets at most so many others.
  o.user_ref_num = 1, o.side = ouch::Side::Buy, o.quantity = 2000, o.time_in_force = ouch::TimeInForce::Ioc, send(2, o);
  const auto rest = std::get<ouch::Canceled>(last(2));
  CHECK(rest.reason == ouch::CancelReason::System && rest.quantity == 2000 - kMaxTrades && edge.book().resting() == 3000 - kMaxTrades);
  // Texts that make no sense, from whatever wrote the log, only leave the answer out.
  const u64 before = edge.find(1)->stream->next();
  for (std::string_view bad : {"", "x", "Oxxxxxxx", "Q"}) put(Act::Enter, 1, 5, bad), put(Act::Day, 0, 0, bad), put(Act::List, 0, 7, "TOOLONGNAME"), put(Act::Account, 3, 0, bad);
  CHECK(edge.find(1)->stream->next() == before && edge.stock("TOOLONGNAME") == 0 && !edge.find(3) && edge.session() == "ABCDEFGHIJ");
  printf("ok   a full book, an order that meets a thousand others, and texts without sense\n");
}

// Everybody who reads ITCH knows whose turn it is at each price. Traders of both formats, all in the
// same books, any kind of command. Again and again the lines are those of the core, in the same order.
void turns() {
  for (seed = 1; seed <= 25; seed++) {
    Flow flow{{seed * 2654435769 + 1}, 12'000};
    nasdaq::Edge edge(in_memory(), 5000);
    struct Shown {
      std::string stock;
      char side;
      u32 price, open;
    };
    std::map<u64, Shown> orders;  // By number.
    std::map<std::tuple<std::string, char, u32>, std::vector<u64>> lines;
    auto add = [&](u64 ref, const Shown& s) { CHECK(orders.try_emplace(ref, s).second); lines[{s.stock, s.side, s.price}].push_back(ref); };
    auto less = [&](u64 ref, u32 n, bool first) {
      Shown& s = orders.at(ref);
      auto& line = lines[{s.stock, s.side, s.price}];
      CHECK(n && n <= s.open && (!first || line[0] == ref));  // Who trades is the first in line.
      if (s.open -= n) return;
      std::erase(line, ref), orders.erase(ref);
    };
    u64 read = 1;
    auto all = [&](auto& x) { memcpy(&x, edge.prices().at(read).data(), sizeof x); };
    for (u64 i = 0; i < flow.most; i++) {
      const Command c = flow.next();
      const std::string day = nasdaq::stamped({1, 1, i}, bytes(nasdaq::DayText{0, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'}, {}}));
      edge.follow(c, c.act == Act::Day ? with_text(c, day).substr(sizeof c) : "");
      if (i == 50) {
        Command open{};
        open.act = Act::OpenDay, open.magic = kOutsideMagic, edge.follow(open);
      }
      for (; edge.begun() && read < edge.prices().next(); read++) switch (edge.prices().at(read)[0]) {
          case 'A':
          case 'F': { itch::AddOrder x; all(x), add(x.order, {std::string(x.stock.text()), x.side, u32(x.price), u32(x.shares)}); break; }
          case 'E': { itch::Executed x; all(x), less(x.order, u32(x.shares), true); break; }
          case 'X': { itch::Cancelled x; all(x), less(x.order, u32(x.shares), false); break; }
          case 'D': { itch::Deleted x; all(x), less(x.order, orders.at(x.order).open, false); break; }
          case 'U': {
            itch::Replaced x;
            all(x);
            Shown s = orders.at(x.order);
            less(x.order, s.open, false), s.open = u32(x.shares), s.price = u32(x.price), add(x.new_order, s);
            break;
          }
          default: break;
        }
      if (!edge.opened() || edge.over() || i % 16) continue;
      decltype(lines) there;
      for (u16 stock = 1; stock <= 3; stock++)
        edge.book().each_order(stock, [&](u8 side, u32 price, u16, u64, u32 open, u32) { there[{edge.name_of(stock), "BS"[side], price}].push_back(open); });
      for (auto& [where, line] : lines) {
        std::vector<u64> shares;
        for (u64 ref : line) shares.push_back(orders.at(ref).open);
        if (!line.empty()) CHECK(there[where] == shares);
        there.erase(where);
      }
      CHECK(there.empty());
    }
    CHECK(edge.over() && read > 2000);
  }
  printf("ok   whose turn it is, as ITCH tells it, is what the core does\n");
}
// The time of the day comes from the clock of the exchange. The next one may run on the other
// machine, and that one was started days earlier or later.
void clocks() {
  for (i64 other : {i64(20), i64(10) * 86'400}) {
    nasdaq::Edge edge(in_memory(), 100);
    constexpr i64 kSecond = 1'000'000'000;
    auto put = [&](Act act, i64 t, i64 wall, std::string_view text) {
      Command c{};
      c.act = act, c.t = t, c.stock = act == Act::List ? 5 : 0, c.magic = kOutsideMagic;
      const std::string whole = with_text(c, nasdaq::stamped({wall, 1, 1}, text));
      memcpy(&c, whole.data(), sizeof c);
      edge.follow(c, std::string_view(whole).substr(sizeof c));
    };
    u64 n = 0;
    auto time_of_order = [&](i64 t) {
      Command c{};
      c.act = Act::Limit, c.trader = 5, c.id = ++n, c.t = t, c.price = 1000, c.qty = 1, c.stock = 5, c.magic = kCommandMagic;
      edge.follow(c);
      nasdaq::Big<6> time;
      memcpy(&time, edge.prices().at(edge.prices().next() - 1).data() + 5, sizeof time);
      return u64(time) / kSecond;
    };
    put(Act::Day, 10 * kSecond, 1000 * kSecond, bytes(nasdaq::DayText{0, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'}, {}}));
    put(Act::List, 10 * kSecond, 1000 * kSecond, "AAPL"), put(Act::OpenDay, 11 * kSecond, 1001 * kSecond, "");
    CHECK(time_of_order(14 * kSecond) == 1004);
    edge.follow(session_mark(other * kSecond));
    CHECK(time_of_order((other + 2) * kSecond) == 1006);
    put(Act::Query, (other + 3) * kSecond, 1010 * kSecond, "Q");  // Whoever is outside knows better.
    CHECK(time_of_order((other + 4) * kSecond) == 1011);
  }
  printf("ok   the time of the day survives another machine's clock\n");
}

void text() {
  Random rnd{7};
  for (size_t n : {size_t(0), size_t(1), size_t(43), size_t(44), size_t(45), size_t(90), size_t(91), size_t(5000), size_t(11'728)}) {
    std::string s(n, 0);
    for (char& c : s) c = char(rnd.below(256));
    Command c{};
    c.act = Act::Enter, c.magic = kOutsideMagic;
    const std::string whole = with_text(c, s);
    memcpy(&c, whole.data(), sizeof c);
    const std::string_view tails = std::string_view(whole).substr(sizeof c);
    CHECK(whole.size() % sizeof(Command) == 0 && whole.size() == whole_size(c) && good_tails(c, tails) && text_of(tails) == s);
    CHECK(command_size(whole.data(), whole.size()) == whole.size() && command_size(whole.data(), sizeof c) == whole.size());
    CHECK(!good_tails(c, tails.substr(sizeof(Tail))) && !good_tails(c, std::string(tails).append(sizeof(Tail), 0)));
    std::string hurt(tails);
    hurt.back() ^= 1;
    CHECK(!good_tails(c, hurt));
    // Whoever reads a log 48 bytes at a time sees one command and nothing that looks like another.
    int commands = 0;
    each_command(whole, [&](const Command& x) { commands++; CHECK(x.act == Act::Enter); });
    CHECK(commands == 1);
  }
  bool thrown = false;
  try {
    with_text(Command{}, std::string(11'729, 0));
  } catch (const std::length_error&) {
    thrown = true;
  }
  CHECK(thrown);
  printf("ok   a text of any length behind its command\n");
}

void files() {
  const std::string path = std::filesystem::temp_directory_path().string() + "/flux-outside-" + std::to_string(getpid()) + "/s.stream";
  {
    nasdaq::FileStream f("ABC", path);
    soup::Stream m("ABC");
    Random rnd{3};
    for (int i = 0; i < 20'000; i++) {
      std::string s(rnd.below(rnd.below(100) ? 60 : 3000), char(i));
      f.add(s), m.add(s);
      const u64 n = 1 + rnd.below(m.next() - 1);
      CHECK(f.next() == m.next() && f.at(n) == m.at(n) && f.at(m.next() - 1) == s);
    }
    for (u64 n = 1; n < m.next(); n++) CHECK(f.at(n) == m.at(n));
    for (u64 bad : {u64(0), m.next()}) {
      bool thrown = false;
      try {
        f.at(bad);
      } catch (const std::out_of_range&) {
        thrown = true;
      }
      CHECK(thrown);
    }
  }
  std::filesystem::remove_all(std::filesystem::path(path).parent_path());
  printf("ok   a stream in a file has what one in memory has\n");
}

void setup() {
  const auto s = nasdaq::Setup::read("# all\n\nstock 1 AAPL\r\n  stock 16383\tBRK.A # the last\naccount User1 pass 255 FIRM\naccount u2 x 1 F2\nend-of-day");
  CHECK(s.stocks.size() == 2 && s.stocks.at(16383) == "BRK.A" && s.users.at(255).login.password == "pass" && s.users.at(1).firm == "F2" && s.end);
  CHECK(!nasdaq::Setup::read("stock 1 A").end && nasdaq::Setup::read("").users.empty());
  for (const char* bad : {"stock 0 A", "stock 16384 A", "stock x A", "stock 1 a", "stock 1 NINELETTR", "stock 1", "stock 1 A B", "stock 1 A\nstock 1 B", "stock 1 A\nstock 2 A", "account A p 256 F", "account A p 0 F",
                          "account A p 1 firm", "account A p 1 FIRMS", "account ABCDEFG p 1 F", "account A 12345678901 1 F", "account A p 1 F\naccount B p 1 G", "account A p 1 F\naccount a p 2 G", "account A p 1 F\naccount B p 2 F",
                          "account A 1 F", "end-of-day now", "hello"}) {
    bool thrown = false;
    try {
      nasdaq::Setup::read(bad);
    } catch (const std::runtime_error&) {
      thrown = true;
    }
    if (!thrown) printf("taken: %s\n", bad);
    CHECK(thrown);
  }
  printf("ok   a setup is read, and one with a mistake is not\n");
}

// The exchange has one gateway. Who comes later wins, and nobody else gets anything into the log.
void one_gate() {
  Outside w;
  VenueNode v(100);
  v.start(w, "");
  auto hello = [](u64 name) {
    Command c{};
    c.act = Act::Gate, c.id = name, c.magic = kOutsideMagic;
    return c;
  };
  auto said = [&](NodeId who) {  // What it was told last.
    Report r{};
    for (auto& [to, m] : w.out)
      if (to == who) memcpy(&r, m.data(), sizeof r);
    w.out.clear();
    return r.what;
  };
  Command day{};
  day.act = Act::Day, day.magic = kOutsideMagic;
  const std::string whole = with_text(day, "any");
  auto lines = [&] { return w.log.size(); };
  const size_t empty = lines();
  v.receive(w, 20, whole);
  CHECK(said(20) == What::Refused && lines() == empty);
  v.receive(w, 20, bytes(hello(5)));
  CHECK(said(20) == What::Welcome && lines() == empty);
  v.receive(w, 20, whole);
  CHECK(lines() == empty + whole.size());
  v.receive(w, 21, bytes(hello(4)));
  CHECK(said(21) == What::Refused);
  v.receive(w, 21, whole);
  CHECK(said(21) == What::Refused && lines() == empty + whole.size());
  v.receive(w, 22, bytes(hello(6)));
  CHECK(said(22) == What::Welcome);
  v.receive(w, 20, whole);
  CHECK(said(20) == What::Refused && lines() == empty + whole.size());
  v.receive(w, 22, whole.substr(0, 48));
  CHECK(said(22) == What::Refused);  // Without all that belongs to it.
  // A trader who is an account can not come in by the other door, and nobody can be made one from there.
  Command account{};
  account.act = Act::Account, account.trader = 9, account.magic = kOutsideMagic;
  Command login{};
  login.act = Act::Login, login.trader = 9, login.program = 1, login.magic = kCommandMagic;
  v.receive(w, 30, bytes(account));
  CHECK(said(30) == What::Refused && !v.book().is_outside(9));
  v.receive(w, 22, with_text(account, ""));
  CHECK(v.book().is_outside(9));
  w.out.clear();
  v.receive(w, 30, bytes(login));
  CHECK(said(30) == What::Refused);
  // Every number that means something from outside means nothing from a trader of our own. He is
  // told so, keeps his connection, and does not become a gateway.
  login.trader = 3, v.receive(w, 30, bytes(login)), v.wake(w), w.out.clear();
  for (u64 n = 1; n <= u64(Act::Query) - u64(Act::Gate) + 1; n++) {
    Command c{};
    c.act = Act(u64(Act::Gate) + n - 1), c.trader = 3, c.id = n, c.program = 1, c.price = c.qty = c.stock = 1, c.magic = kCommandMagic;
    CHECK(!from_outside(c) && whole_size(c) == sizeof c);
    v.receive(w, 30, bytes(c)), v.wake(w);
    Report r{};
    for (auto& [to, m] : w.out)
      if (to == 30) memcpy(&r, m.data(), sizeof r);
    w.out.clear();
    CHECK(r.what == What::Rejected && r.why == Why::BadCommand && r.request == n);
  }
  v.receive(w, 22, with_text(day, "still the gateway"));
  CHECK(w.out.empty());
  // One command that the log does not take: nothing behind it may be taken either.
  struct Full : VenueNode {
    using VenueNode::VenueNode;
    bool full = false;
    bool put_forward(World& to, const Command& c, std::string_view all) override { return !full && VenueNode::put_forward(to, c, all); }
  } f(100);
  Outside x;
  f.start(x, ""), f.receive(x, 20, bytes(hello(5)));
  x.out.clear(), f.full = true, f.receive(x, 20, whole);
  Report r{};
  CHECK(x.out.size() == 1 && x.out[0].second.size() == sizeof r);
  memcpy(&r, x.out[0].second.data(), sizeof r);
  const size_t full = x.log.size();
  f.full = false, f.receive(x, 20, whole);
  CHECK(r.what == What::Refused && x.log.size() == full);
  f.receive(x, 20, bytes(hello(6))), f.receive(x, 20, whole);  // A new connection begins again.
  CHECK(x.log.size() == full + whole.size());
  printf("ok   one gateway at a time, an account has one door, and nothing is taken after a loss\n");
}
}  // namespace

int main(int argc, char** argv) {
  if (argc > 3 && std::string(argv[1]) == "trace") return trace(strtoull(argv[2], nullptr, 10), strtoull(argv[3], nullptr, 10)), 0;
  text(), files(), setup(), one_gate(), doors(), snapshots(), limits(), turns(), after_the_end(), never_reads(), other_clock(), clocks();
  return 0;
}
