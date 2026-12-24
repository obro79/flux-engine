// Shared basics: clocks, checksums, fixed-point numbers and the market table.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <string>
#include <string_view>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

namespace flux {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i64 = int64_t;

inline i64 now_ns() {  // Comparable between processes on one machine.
  timespec t;
#if defined(__APPLE__)
  clock_gettime(CLOCK_MONOTONIC_RAW, &t);  // The plain one only counts whole microseconds here.
#else
  clock_gettime(CLOCK_MONOTONIC, &t);
#endif
  return i64(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}

// The common CRC-32 (zlib, Kraken). Hardware on ARM, eight tables elsewhere.
inline constexpr auto kCrc = [] {
  std::array<std::array<u32, 256>, 8> t{};
  for (u32 n = 0; n < 256; n++) {
    u32 c = n;
    for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    t[0][n] = c;
  }
  for (u32 n = 0; n < 256; n++)
    for (int k = 1; k < 8; k++) t[k][n] = (t[k - 1][n] >> 8) ^ t[0][t[k - 1][n] & 255];
  return t;
}();
#if defined(__ARM_FEATURE_CRC32)
// What a CRC becomes after kLane more zero bytes. A CRC is linear, so the answer
// for any value is the XOR of the answers for its bits, looked up a byte at a time.
inline constexpr size_t kLane = 128;
inline constexpr auto kSkipLane = [] {
  std::array<std::array<u32, 256>, 4> t{};
  for (u32 bit = 0; bit < 32; bit++) {
    u32 c = 1u << bit;
    for (size_t i = 0; i < kLane; i++) c = (c >> 8) ^ kCrc[0][c & 255];
    for (u32 n = 0; n < 256; n++)
      if (n >> (bit % 8) & 1) t[bit / 8][n] ^= c;
  }
  return t;
}();
inline u32 skip_lane(u32 c) {
  return kSkipLane[0][c & 255] ^ kSkipLane[1][c >> 8 & 255] ^ kSkipLane[2][c >> 16 & 255] ^ kSkipLane[3][c >> 24];
}
#endif
inline u32 crc32(const void* data, size_t n, u32 crc = 0) {
  auto p = static_cast<const u8*>(data);
  u32 c = ~crc;
#if defined(__ARM_FEATURE_CRC32)
  // Each CRC instruction waits for the one before, but the core can run three
  // chains at once. So read three lanes side by side, then join them.
  for (; n >= 3 * kLane; n -= 3 * kLane, p += 3 * kLane) {
    u32 c1 = 0, c2 = 0;
    for (size_t i = 0; i < kLane; i += 8) {
      u64 v[3];
      memcpy(&v[0], p + i, 8);
      memcpy(&v[1], p + kLane + i, 8);
      memcpy(&v[2], p + 2 * kLane + i, 8);
      c = __crc32d(c, v[0]);
      c1 = __crc32d(c1, v[1]);
      c2 = __crc32d(c2, v[2]);
    }
    c = skip_lane(skip_lane(c) ^ c1) ^ c2;
  }
#endif
  for (; n >= 8; n -= 8, p += 8) {
    u64 v;
    memcpy(&v, p, 8);
#if defined(__ARM_FEATURE_CRC32)
    c = __crc32d(c, v);
#else
    v ^= c;
    c = 0;
    for (int k = 0; k < 8; k++) c ^= kCrc[7 - k][(v >> (8 * k)) & 255];
#endif
  }
  for (; n; n--, p++) c = (c >> 8) ^ kCrc[0][(c ^ *p) & 255];
  return ~c;
}

// Every price and size is a whole number of hundred-millionths. No floats.
inline constexpr int kDecimals = 8;
inline constexpr i64 kOne = 100'000'000;

inline constexpr int kVenues = 4, kAssets = 12, kStreams = kVenues * kAssets;
enum Venue : u8 { Coinbase, Kraken, Bitstamp, Bitfinex };
inline constexpr std::array<const char*, kVenues> kVenueName{"coinbase", "kraken", "bitstamp", "bitfinex"};
inline constexpr std::array<const char*, kAssets> kAssetName{"BTC",  "ETH",  "SOL", "XRP", "DOGE", "ADA",
                                                             "LINK", "AVAX", "LTC", "SUI", "XLM",  "DOT"};
// The order size priced for each asset on every change.
inline constexpr std::array<i64, kAssets> kOrder{1,   10,  100, 5000, 20000, 5000,
                                                 200, 200, 50,  2000, 20000, 1000};
}  // namespace flux
