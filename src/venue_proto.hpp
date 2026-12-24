// What the exchange says and hears. Every message has a fixed size and is sent
// as it sits in memory, so it must be little-endian and have no hidden gaps.
//
// Orders (TCP): the trader sends Command, the exchange answers with Report.
//   A connection starts with Login. `id` is the last report number the trader
//   has, and `target` the session it belongs to, or 0. Commands are then
//   numbered 1, 2, 3 for each trader, across connections and restarts.
// Prices (UDP, the same bytes on line A and line B): Packet, then `count` Md.
// Repair (TCP): a bare Packet asks. The answer is a Packet with its Md.
#pragma once
#include <bit>
#include <string_view>
#include <type_traits>

#include "match.hpp"

namespace flux {
static_assert(std::endian::native == std::endian::little);
inline constexpr u32 kCommandMagic = 0x31444d43, kReportMagic = 0x31545052, kPacketMagic = 0x31544b50;

struct Report {
  u64 number;   // This trader's reports are numbered from 1. 0 for Welcome and Refused, which are not kept.
  i64 t;        // When the exchange took the command that caused this.
  u64 order;    // The trader's id for the order. Welcome and Refused: the last command id taken.
  u64 request;  // The command this answers, or 0. Welcome: the last report number there is.
  u64 qty;
  u32 price, open;
  u16 trader;
  What what;
  Why why;
  u8 side, maker;
  u16 zero;
  u32 magic;
  u32 more;  // Unused.
};
static_assert(sizeof(Report) == 64);

enum class Pack : u8 { Data, Heartbeat, Snapshot, AskRange, AskSnapshot };
struct Packet {
  u32 magic;
  u32 count;    // How many Md follow. AskRange: how many are wanted.
  u64 first;    // Number of the first one. Heartbeat: the next number to come. Snapshot: the last number it includes.
  i64 session;  // When this exchange's log began. Numbers mean nothing without it.
  Pack kind;
  u8 zero[3];
  u32 crc;  // Of the header (with this field zero) and everything after it.
};
static_assert(sizeof(Packet) == 32);

enum class MdKind : u8 { Level, Trade };
struct Md {  // One numbered change.
  MdKind kind;
  u8 side;    // Trade: the side that arrived last.
  u8 last;    // 1 on the final change of one command. Before it, the book is half way between two states.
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

inline constexpr u32 kMdPerPacket = 42;             // 1,376 bytes: fits one Ethernet frame.
inline constexpr u32 kMaxAsk = 4096;                // The most one repair answer holds.
inline constexpr u32 kMaxPacketMd = 2 * kPrices;    // A snapshot of a book with every price in use.

// Who a message is from or to. Order connections get numbers from 16 up.
inline constexpr u32 kLineA = 1, kLineB = 2, kRepair = 3, kExchange = 4;

template <class T>
std::string_view bytes(const T& x) {
  return {reinterpret_cast<const char*>(&x), sizeof x};
}
inline u32 packet_crc(Packet h, std::string_view body) {
  h.crc = 0;
  return crc32(body.data(), body.size(), crc32(&h, sizeof h));
}
inline void write_packet(std::string& out, Pack kind, i64 session, u64 first, const Md* md, u32 count) {
  std::string_view body{reinterpret_cast<const char*>(md), md ? count * sizeof(Md) : 0};
  Packet h{kPacketMagic, count, first, session, kind, {}, 0};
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
