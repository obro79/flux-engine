// What the exchange says and hears. Every message has a fixed size and is sent
// as it sits in memory, so it must be little-endian and have no hidden gaps.
//
// One exchange program carries many stocks. A trader numbers all commands in one row,
// whatever stocks they are for, and so are his reports. The price changes of all stocks
// are numbered in one row too.
//
// Orders (TCP): the trader sends Command, the exchange answers with Report.
//   A connection starts with Login. `id` is the last report number the trader
//   has, and `target` that report's session. Commands are then
//   numbered 1, 2, 3 for each trader, across connections and restarts.
//   One program at a time may trade for a trader. A new program that logs in
//   replaces the one before, and a replaced one is refused from then on.
//   Only the newest reports are kept. Whoever needs one that is gone is refused with
//   UnknownReport, which says how to go on without it: log in as if you had report
//   `qty` from session `previous`. It may then own orders that it can not name. The
//   welcome says how many are open, and each has the number of one of its commands.
//   A cancel for the wrong stock is told the right one (OtherStock).
//   Neither has a checksum. The ports are on 127.0.0.1, so no cable and no switch lies
//   between, and the system does not even work out TCP's own checksum there. We trust the
//   computer's memory. Over a real network, each would need a checksum of its own.
// Prices (UDP, the same bytes on line A and line B): Packet, then `count` Md.
// Repair (TCP): a bare Packet asks. The answer is a Packet with its Md.
//   A snapshot has every price with orders in all stocks, which can be 128 MB. So it is
//   asked for in parts, each from where the last one ended. The exchange trades on
//   meanwhile, and each part is true for another moment. A change says what
//   is waiting at a price now, and not by how much that differs. So whoever takes all parts,
//   and then every change since the FIRST one, has the true books as soon as he is past the
//   number of the last. But if the log loses its end (see below) before that number, a part
//   may hold what never was, and he has to begin again.
//
// Version 1 had no stocks. Its magic numbers were other ones, so whoever still
// speaks it is refused, and can not take a new message for one of his own.
//
// Every start of the exchange is a new session, and names the one before it.
// Numbers normally carry on across sessions. But if the whole machine died, the
// log may have lost its end, and the new session hands out some numbers again.
// The names are how anyone can tell. A later session has a higher name, always.
#pragma once
#include <bit>
#include <string_view>
#include <type_traits>

#include "match.hpp"

namespace flux {
static_assert(std::endian::native == std::endian::little);
inline constexpr u16 kReportMagic = 0x3252;
inline constexpr u32 kPacketMagic = 0x32544b50;

struct Report {
  u64 number;   // This trader's reports are numbered from 1. 0 for Welcome and Refused, which are not kept.
  i64 t;        // When the exchange took the command that caused this.
  u64 order;    // The trader's id for the order. Welcome and Refused: the last command id taken.
  u64 request;  // The command this answers, or 0. Welcome: the last report number there is.
  i64 program;  // The program that sent that command, or 0. The Welcome of a nasdaq_gate: when the exchange last surely led.
  u64 qty;      // Welcome and Refused: how many of the oldest reports are no longer kept.
  i64 session;  // The session this was first said in. With `number` it names one report and no other.
  i64 previous;  // The session of the report numbered one less, or 0. A chain that a stale report can not join.
                 // Welcome and Refused: of report number `qty`.
  u32 price;
  u32 open;  // What is left of the order. Welcome and Refused: how many orders the trader has in the book.
  u16 trader, stock;  // Welcome and Refused: no stock.
  What what;
  Why why;
  u8 side, maker;
  u16 magic;
  u8 zero[6];
};
static_assert(sizeof(Report) == 88);

enum class Pack : u8 { Data, Heartbeat, Snapshot, AskRange, AskSnapshot };
struct Packet {
  u32 magic;
  u16 count;    // How many Md follow. AskRange: how many are wanted, or 0 to ask only for a Heartbeat.
  Pack kind;
  u8 zero;
  u64 first;    // Number of the first one. Heartbeat: the next number to come. Snapshot: the last number this part includes.
  i64 session;  // Set at each start of the exchange. A later one is higher.
  i64 previous; // The session before it in the log, or 0.
  u64 since;    // The first number given out in this session.
  i64 sent;     // The sender's clock when this was sent. On lines A and B with a pair: when it last surely led.
                // If more changes follow in the next packet: when the first of those was made.
  i64 asked;    // An answer repeats the `sent` of its question.
  u64 spot;     // Snapshot and AskSnapshot: where this part begins (Matcher::spot). 0 is the first.
  u32 crc;      // Of the Md after this header.
  u32 head;     // CRC of the header before this field. An answer comes over TCP, so a wrong count
                // has to be caught before its bytes are waited for: they would never come.
};
static_assert(sizeof(Packet) == 72);

enum class MdKind : u8 { Level, Trade };
struct Md {  // One numbered change.
  MdKind kind;
  u8 side;    // Trade: the side that arrived last.
  u8 last;    // 1 on the final change of one command. Before it, the book is half way between two states and must not be used.
              // Snapshot: 1 on the last price there is. An empty part says the same: there are no more.
  u8 zero;
  u32 price;
  u64 qty;     // Level: all that is waiting there now, 0 for none. Not a difference, so it cannot drift.
  u32 orders;
  u16 stock, zero2;
  i64 t;
};
static_assert(sizeof(Md) == 32);
static_assert(std::has_unique_object_representations_v<Command> && std::has_unique_object_representations_v<Report> &&
              std::has_unique_object_representations_v<Packet> && std::has_unique_object_representations_v<Md>);

inline constexpr u32 kMdPerPacket = 42;  // 1,416 bytes: fits one Ethernet frame.
inline constexpr u32 kMaxAsk = 4096;     // The most one repair answer holds, and one part of a snapshot. So no question takes long to answer.
                                         // There can be as many prices as orders, and a snapshot then has kMaxOrders / kMaxAsk = 1024 parts.

// Who a message is from or to. Order connections get numbers from 16 up. With a
// pair, kExchange and the number after it are its two machines, and then comes
// the witness.
inline constexpr u32 kLineA = 1, kLineB = 2, kRepair = 3, kExchange = 4;

template <class T>
std::string_view bytes(const T& x) {
  return {reinterpret_cast<const char*>(&x), sizeof x};
}
inline void seal(Packet& h, std::string_view body) {
  h.crc = crc32(body.data(), body.size());
  h.head = crc32(&h, offsetof(Packet, head));
}
struct Session {
  i64 name = 0, previous = 0;
  u64 since = 0;
  void begin(i64 t, u64 next) { previous = name, name = t, since = next; }
};
inline void write_packet(std::string& out, Pack kind, const Session& s, i64 now, u64 first, const Md* md, u32 count, i64 asked = 0, u64 spot = 0) {
  std::string_view body{reinterpret_cast<const char*>(md), md ? count * sizeof(Md) : 0};
  Packet h{kPacketMagic, u16(count), kind, 0, first, s.name, s.previous, s.since, now, asked, spot, 0, 0};
  seal(h, body);
  out.assign(bytes(h));
  out.append(body);
}
inline bool good_head(const Packet& h) { return h.magic == kPacketMagic && h.kind <= Pack::AskSnapshot && crc32(&h, offsetof(Packet, head)) == h.head; }
// Of a packet whose head is good.
inline size_t whole_size(const Packet& h) { return sizeof h + (h.kind == Pack::AskRange || h.kind == Pack::AskSnapshot ? 0 : h.count * sizeof(Md)); }
// False for anything that is not a whole, undamaged packet.
inline bool read_packet(std::string_view m, Packet& h, std::string_view& body) {
  if (m.size() < sizeof h) return false;
  memcpy(&h, m.data(), sizeof h);
  body = m.substr(sizeof h);
  return good_head(h) && m.size() == whole_size(h) && crc32(body.data(), body.size()) == h.crc;
}
// Where the answer at the front of a stream ends, or 0 if that is not known yet.
inline size_t packet_size(const char* p, size_t have) {
  Packet h;
  if (have < sizeof h) return 0;
  memcpy(&h, p, sizeof h);
  if (!good_head(h) || h.count > kMaxAsk) throw std::invalid_argument("not a packet");
  return whole_size(h);
}
// Whoever wrote these was built before there were stocks.
inline bool from_version_1(const Command& c) { return c.magic == 0x3144 && c.stock == 0x4d43; }
// A command out of a log. An old one would mean something else here, so nobody may go on with it.
inline const Command& known(const Command& c) {
  if (from_version_1(c)) throw std::runtime_error("this log is from before there were stocks. Only the version that wrote it can read it");
  if (!is_command(c)) throw std::runtime_error("this log does not hold exchange commands");
  return c;
}
inline bool is_session_mark(const Command& c) { return c.trader == 0 && !from_outside(c); }
inline bool is_order(const Command& c) { return c.trader != 0 && c.act != Act::Login && !from_outside(c); }
// A command from outside and its text, as they travel and as the log keeps them: the
// command, then Tails with a length in two bytes, the text, and zeros.
inline std::string with_text(Command c, std::string_view text) {
  Wish w = wish(c);
  std::string all{char(text.size()), char(text.size() >> 8)};
  all += text;
  w.more = u8((all.size() + sizeof(Tail::text) - 1) / sizeof(Tail::text));
  if (text.size() > 0xffff || (all.size() + sizeof(Tail::text) - 1) / sizeof(Tail::text) != w.more) throw std::length_error("too long a text for one command");
  set_wish(c, w);
  std::string out(bytes(c));
  for (size_t at = 0; at < all.size(); at += sizeof(Tail::text)) {
    Tail t{{}, kTailMagic};
    memcpy(t.text, all.data() + at, std::min(all.size() - at, sizeof t.text));
    out += bytes(t);
  }
  return out;
}
// How long the command at the front is, with all that belongs to it.
inline size_t whole_size(const Command& c) { return sizeof c + (from_outside(c) ? wish(c).more * sizeof(Tail) : 0); }
// Whether these are the Tails that this command says it has.
inline bool good_tails(const Command& c, std::string_view tails) {
  if (sizeof c + tails.size() != whole_size(c)) return false;
  for (Tail t; !tails.empty(); tails.remove_prefix(sizeof t))
    if (memcpy(&t, tails.data(), sizeof t); t.magic != kTailMagic) return false;
  return true;
}
// The text of a command, out of its good Tails. Empty if it has none, or not all.
inline std::string text_of(std::string_view tails) {
  std::string all;
  for (; tails.size() >= sizeof(Tail); tails.remove_prefix(sizeof(Tail))) all.append(tails.data(), sizeof(Tail::text));
  if (all.size() < 2) return "";
  const size_t n = size_t(u8(all[0])) | size_t(u8(all[1])) << 8;
  return n <= all.size() - 2 ? all.substr(2, n) : "";
}
inline Md md_at(std::string_view body, u32 i) {
  Md m;
  memcpy(&m, body.data() + i * sizeof m, sizeof m);
  return m;
}
}  // namespace flux
