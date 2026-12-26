// The kinds of field in Nasdaq's price messages. Each is nothing but its bytes, so a
// struct made of them has no gaps and is the message, byte for byte, on any machine.
#pragma once
#include <algorithm>
#include <type_traits>

#include "../common.hpp"

namespace flux::nasdaq {
// A whole number of N bytes, the highest byte first. Never negative.
template <int N>
struct Big {
  u8 b[N];
  Big() = default;
  Big(u64 v) {
    if (N < 8 && v >> (8 * N % 64)) throw std::out_of_range(std::to_string(v) + " does not fit in " + std::to_string(N) + " bytes");
    for (int i = N; i--; v >>= 8) b[i] = u8(v);
  }
  operator u64() const {
    u64 v = 0;
    for (u8 x : b) v = v << 8 | x;
    return v;
  }
};

inline bool printable(std::string_view s) {
  return std::all_of(s.begin(), s.end(), [](char x) { return x >= ' ' && x <= '~'; });
}

// Text of N bytes, filled up with spaces on the right.
template <int N>
struct Alpha {
  char c[N];
  Alpha() = default;
  Alpha(std::string_view s) {
    if (s.size() > N) throw std::out_of_range("\"" + std::string(s) + "\" does not fit in " + std::to_string(N) + " bytes");
    std::fill(std::copy(s.begin(), s.end(), c), c + N, ' ');
  }
  Alpha(const char* s) : Alpha(std::string_view(s)) {}
  std::string_view text() const {
    std::string_view s(c, N);
    return s.substr(0, s.find_last_not_of(' ') + 1);
  }
  // Printable ASCII from the left, then only spaces. A space inside is not forbidden anywhere.
  bool tidy() const { return printable({c, N}) && (c[0] != ' ' || text().empty()); }
  // For a person to read. Bytes from outside must not reach a terminal as they are.
  std::string shown() const {
    std::string s(text());
    for (char& x : s) x = x >= ' ' && x <= '~' ? x : '?';
    return s;
  }
  bool operator==(const Alpha&) const = default;
};

// Prices are whole numbers with the point left out: 1.5 is 15000 with 4 decimals.
struct Price4 : Big<4> {
  using Big::Big;
};
struct Price8 : Big<8> {
  using Big::Big;
};
inline std::string decimal(u64 v, size_t places) {
  std::string s = std::to_string(v);
  if (s.size() <= places) s.insert(0, places + 1 - s.size(), '0');
  return s.insert(s.size() - places, 1, '.');
}
inline std::string text(Price4 p) { return decimal(p, 4); }
inline std::string text(Price8 p) { return decimal(p, 8); }

template <class T>
std::string_view raw(const T& x) {
  static_assert(std::is_trivially_copyable_v<T> && alignof(T) == 1);  // So: no gaps.
  return {reinterpret_cast<const char*>(&x), sizeof x};
}
}  // namespace flux::nasdaq
