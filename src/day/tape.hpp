// A tape: a trading day as one fixed list of orders, written before anything runs.
//
// The player sends it, the exchange never sees it, and the judge compares with it.
// It names an order by its line, never by a time or a session, because those
// differ in every run. All numbers are little-endian, and there are no hidden gaps.
//
//   TapeHead, then `lines` TapeLine, then `trades` TapeTrade.
#pragma once
#include <cstdint>
#include <type_traits>

namespace flux::day {
inline constexpr std::uint64_t kTapeMagic = 0x3145504154584c46;  // "FLXTAPE1"

enum class From : std::uint32_t { MadeUp = 0, Nasdaq = 1 };  // Nasdaq: stays on this computer, pictures too.

struct TapeHead {
  std::uint64_t magic;
  std::uint64_t lines, trades;
  std::uint64_t standing;     // The first lines put in the orders that wait at the start. They have no due time.
  std::int64_t first, last;   // Market time of the first and last timed line, in nanoseconds since midnight in New York.
  From from;
  std::uint32_t ticks;        // Ticks for one dollar: 100, or 10000.
  std::uint32_t crc;          // CRC-32 of everything after the head.
  std::uint32_t zero;
};
static_assert(sizeof(TapeHead) == 64);

struct TapeLine {
  std::int64_t due;      // Market time, in nanoseconds since midnight. 0 for a standing order.
  std::uint32_t target;  // Cancel and Replace: the line that made the order meant, from 1. 0 for none.
  std::uint32_t price, qty;
  std::uint32_t want;    // Where this line's expected trades begin, from 0.
  std::uint16_t wants;   // How many there are.
  std::uint16_t stock;   // From 1.
  std::uint16_t trader;  // From 1.
  std::uint8_t act;      // As in Act: 0 limit, 1 market, 2 trade now or cancel, 3 only wait, 4 cancel, 5 replace.
  std::uint8_t side;     // 0 buys, 1 sells.
};
static_assert(sizeof(TapeLine) == 32);

struct TapeTrade {
  std::uint32_t line;    // The line that gave the waiting order its present name: the one that made it or, after replaces, the last of those.
  std::uint32_t qty;
};
static_assert(sizeof(TapeTrade) == 8);
static_assert(std::has_unique_object_representations_v<TapeHead> && std::has_unique_object_representations_v<TapeLine> &&
              std::has_unique_object_representations_v<TapeTrade>);
}  // namespace flux::day
