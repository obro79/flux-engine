// A small made-up day in a log, and a gateway that follows it without its sockets. For the tests of what a gateway saves.
#pragma once
#include "gate_disk.hpp"
#include "outside_flow.hpp"
using namespace flux;
using nasdaq::Beginning, nasdaq::Edge, nasdaq::Finder, nasdaq::Question, nasdaq::Tape;

namespace {
constexpr u32 kFew = 300;  // Orders at once.
constexpr u64 kEach = 8;   // Messages in a block.

Edge::Make in_memory() {
  return [](const std::string& s, u16) { return std::make_unique<soup::Stream>(s); };
}
// A day in a log: record n is log[n - 1]. Four accounts who send OUCH, others in our own format, and sessions that change.
struct Record {
  Command c;
  std::string tails;
};
struct Day {
  std::vector<Record> log;
  Edge edge{in_memory(), kFew};
  Random rnd;
  u64 sent = 0;
  u32 ref[5]{};
  void put(Command c, std::string_view text) {
    c.t = i64(log.size() + 1) * 1000;
    const std::string whole = from_outside(c) ? with_text(c, text) : std::string(bytes(c));
    memcpy(&c, whole.data(), sizeof c);
    log.push_back({c, whole.substr(sizeof c)});
    edge.follow(c, log.back().tails);
  }
  void outside(Act act, u16 trader, u16 stock, std::string_view text) {
    Command c{};
    c.act = act, c.trader = trader, c.stock = stock, c.magic = kOutsideMagic;
    put(c, nasdaq::stamped({i64(log.size()) * 1'000'000 + 40'000'000'000'000, 1, ++sent}, text));
  }
  void ask(u16 trader, const ouch::Inbound& m) {
    std::string text;
    ouch::write(text, m);
    const auto t = nasdaq::to_command(text, trader, ouch::Firm(std::string_view("FRM" + std::to_string(trader))), [&](const ouch::Symbol& s) { return edge.stock(s.view()); });
    if (!t.ignored) put(t.c, nasdaq::stamped({i64(log.size()) * 1'000'000 + 40'000'000'000'000, 1, ++sent}, text));
  }
  Day(u64 luck, size_t records) : rnd{luck * 2654435769 + 1} {
    put(session_mark(1), "");
    outside(Act::Day, 0, 0, bytes(nasdaq::DayText{0, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'}, {}}));
    outside(Act::List, 0, 1, "AAPL"), outside(Act::List, 0, kStocks - 1, "LAST");
    for (u16 t = 1; t <= 4; t++) outside(Act::Account, t, 0, soup::pad_right("USER" + std::to_string(t), 6) + "FRM" + std::to_string(t));
    outside(Act::OpenDay, 0, 0, "");
    static constexpr ouch::Side kSide[]{ouch::Side::Buy, ouch::Side::Buy, ouch::Side::Sell, ouch::Side::SellShort};
    static constexpr const char* kName[]{"AAPL", "LAST", "#7"};
    while (log.size() < records) {
      const u16 trader = u16(1 + rnd.below(4));
      const u64 roll = rnd.below(1000), price = 1'000'000 + 100 * rnd.below(12);
      u32& last = ref[trader];
      const u32 old = last - u32(rnd.below(std::min<u32>(last + 1, 20)));
      if (roll < 3) put(session_mark(1), "");
      else if (log.size() == records / 10 * 9) outside(Act::EndDay, 0, 0, "");
      else if (roll < 100) {
        Command c{};
        c.act = Act::Limit, c.trader = 9, c.stock = u16(rnd.below(2) ? 1 : 7), c.id = log.size(), c.side = u8(rnd.below(2)), c.price = 10'000 + u32(rnd.below(12)), c.qty = 1 + u32(rnd.below(50)), c.magic = kCommandMagic;
        put(c, "");
      } else if (roll < 600) {
        ouch::Options group;
        if (rnd.below(2)) group.set<ouch::Tag::GroupId>(u16(1 + rnd.below(2)));
        ask(trader, ouch::EnterOrder{++last, kSide[rnd.below(4)], 1 + u32(rnd.below(50)), kName[rnd.below(3)], price, rnd.below(4) ? ouch::TimeInForce::Day : ouch::TimeInForce::Ioc,
                                     rnd.below(5) ? ouch::Display::Visible : ouch::Display::Attributable, ouch::Capacity::Agency, ouch::YesNo::No, ouch::CrossType::Continuous, "", group});
      } else if (roll < 620) {  // Some of his orders, so that it matters which group and which kind of sale each has.
        ouch::Options which;
        if (rnd.below(2)) which.set<ouch::Tag::GroupId>(u16(rnd.below(3)));
        else which.set<ouch::Tag::Side>(kSide[rnd.below(4)]);
        ask(trader, ouch::MassCancelRequest{++last, "", "", which});
      }
      else if (roll < 750) ask(trader, ouch::ReplaceOrder{old, ++last, 1 + u32(rnd.below(80)), price, ouch::TimeInForce::Day, ouch::Display::Visible, ouch::YesNo::No, "", {}});
      else ask(trader, ouch::CancelOrder{old, u32(rnd.below(30)), {}});
    }
  }
};

// One gateway without its sockets: the disk, and what it has in memory.
struct Gateway {
  nasdaq::Disk& disk;
  Tape tape;
  Edge edge;
  u64 read;
  Gateway(nasdaq::Disk& d, const Beginning& b) : disk(d), tape(d, kEach), edge(tape.make(), kFew), read(b.at.seq) { nasdaq::put_into(tape, edge, b); }
  void follow(const Day& day, u64 to) {
    for (; read < to; read++) edge.follow(day.log[read].c, day.log[read].tails);
  }
  Place place() const { return {1, 0, read, 77}; }
  std::string state() { return nasdaq::pack(place(), tape, edge); }
  void save() { disk.keep(read, state()); }
};
}  // namespace
