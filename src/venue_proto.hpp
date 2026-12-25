// What the exchange says and hears. Every message has a fixed size and is sent
// as it sits in memory, so it must be little-endian and have no hidden gaps.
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
//   Neither has a checksum of ours. TCP has one, and sends again what arrived altered. It
//   has only 16 bits, which is enough here because the ports are on 127.0.0.1: no cable
//   and no switch lies between. Over a real network, each would need a checksum of its own.
// Prices (UDP, the same bytes on line A and line B): Packet, then `count` Md.
// Repair (TCP): a bare Packet asks. The answer is a Packet with its Md.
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
inline constexpr u16 kReportMagic = 0x5052;
inline constexpr u32 kCommandMagic = 0x31444d43, kPacketMagic = 0x31544b50;

struct Report {
  u64 number;   // This trader's reports are numbered from 1. 0 for Welcome and Refused, which are not kept.
  i64 t;        // When the exchange took the command that caused this.
  u64 order;    // The trader's id for the order. Welcome and Refused: the last command id taken.
  u64 request;  // The command this answers, or 0. Welcome: the last report number there is.
  i64 program;  // The program that sent that command, or 0.
  u64 qty;      // Welcome and Refused: how many of the oldest reports are no longer kept.
  i64 session;  // The session this was first said in. With `number` it names one report and no other.
  i64 previous;  // The session of the report numbered one less, or 0. A chain that a stale report can not join.
                 // Welcome and Refused: of report number `qty`.
  u32 price;
  u32 open;  // What is left of the order. Welcome and Refused: how many orders the trader has in the book.
  u16 trader;
  What what;
  Why why;
  u8 side, maker;
  u16 magic;
};
static_assert(sizeof(Report) == 80);

enum class Pack : u8 { Data, Heartbeat, Snapshot, AskRange, AskSnapshot };
struct Packet {
  u32 magic;
  u32 count;    // How many Md follow. AskRange: how many are wanted, or 0 to ask only for a Heartbeat.
  u64 first;    // Number of the first one. Heartbeat: the next number to come. Snapshot: the last number it includes.
  i64 session;  // Set at each start of the exchange. A later one is higher.
  i64 previous; // The session before it in the log, or 0.
  u64 since;    // The first number given out in this session.
  i64 sent;     // The sender's clock when this was sent. On lines A and B with a pair: when it last surely led.
  i64 asked;    // An answer repeats the `sent` of its question.
  Pack kind;
  u8 zero[3];
  u32 crc;  // Of the header (with this field zero) and everything after it.
};
static_assert(sizeof(Packet) == 64);

enum class MdKind : u8 { Level, Trade };
struct Md {  // One numbered change.
  MdKind kind;
  u8 side;    // Trade: the side that arrived last.
  u8 last;    // 1 on the final change of one command. Before it, the book is half way between two states and must not be used.
  u8 zero;
  u32 price;
  u64 qty;     // Level: all that is waiting there now, 0 for none. Not a difference, so it cannot drift.
  u32 orders;
  u32 zero2;
  i64 t;
};
static_assert(sizeof(Md) == 32);
static_assert(std::has_unique_object_representations_v<Command> && std::has_unique_object_representations_v<Report> &&
              std::has_unique_object_representations_v<Packet> && std::has_unique_object_representations_v<Md>);

inline constexpr u32 kMdPerPacket = 42;             // 1,408 bytes: fits one Ethernet frame.
inline constexpr u32 kMaxAsk = 4096;                // The most one repair answer holds.
inline constexpr u32 kMaxPacketMd = 2 * kPrices;    // A snapshot of a book with every price in use.

// Who a message is from or to. Order connections get numbers from 16 up. With a
// pair, kExchange and the number after it are its two machines, and then comes
// the witness.
inline constexpr u32 kLineA = 1, kLineB = 2, kRepair = 3, kExchange = 4;

template <class T>
std::string_view bytes(const T& x) {
  return {reinterpret_cast<const char*>(&x), sizeof x};
}
inline u32 packet_crc(Packet h, std::string_view body) {
  h.crc = 0;
  return crc32(body.data(), body.size(), crc32(&h, sizeof h));
}
struct Session {
  i64 name = 0, previous = 0;
  u64 since = 0;
  void begin(i64 t, u64 next) { previous = name, name = t, since = next; }
};
inline void write_packet(std::string& out, Pack kind, const Session& s, i64 now, u64 first, const Md* md, u32 count, i64 asked = 0) {
  std::string_view body{reinterpret_cast<const char*>(md), md ? count * sizeof(Md) : 0};
  Packet h{kPacketMagic, count, first, s.name, s.previous, s.since, now, asked, kind, {}, 0};
  h.crc = packet_crc(h, body);
  out.assign(bytes(h));
  out.append(body);
}
// False for anything that is not a whole, undamaged packet.
inline bool read_packet(std::string_view m, Packet& h, std::string_view& body) {
  if (m.size() < sizeof h) return false;
  memcpy(&h, m.data(), sizeof h);
  body = m.substr(sizeof h);
  bool asks = h.kind == Pack::AskRange || h.kind == Pack::AskSnapshot;
  return h.magic == kPacketMagic && h.kind <= Pack::AskSnapshot && body.size() == (asks ? 0 : size_t(h.count) * sizeof(Md)) && packet_crc(h, body) == h.crc;
}
inline Md md_at(std::string_view body, u32 i) {
  Md m;
  memcpy(&m, body.data() + i * sizeof m, sizeof m);
  return m;
}
}  // namespace flux
