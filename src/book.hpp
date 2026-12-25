// One market's order book, plus the four exchanges' message formats.
#pragma once
#include <algorithm>
#include <bit>
#include <climits>
#include <vector>

#include "log.hpp"

namespace flux {
struct Level {
  i64 price, size;
  bool operator==(const Level&) const = default;
};

// The digits Kraken's checksum wants for one level. A message changes
// fewer than one of the twenty levels it covers, on average, so keep the rest.
struct Digits {
  Level level{};
  u32 len = 0;
  char text[40]{};  // Two numbers of at most 19 digits.
};

// One side of Bitstamp's last message: its text, and what each row in it meant.
struct Rows {
  std::string text;
  std::vector<u32> length;  // Of each row's text, with the comma after it.
  std::vector<Level> level;
};

struct Book {
  // Best price last, so the busy end of the vector is the cheap end to change.
  std::vector<Level> side[2];  // 0 bids, 1 asks
  bool valid = false;
  u64 next = 0;       // Next expected exchange number, plus one. Zero means unknown.
  i64 stamp = 0;      // The exchange's own time for this state, in ns. Zero if it sends none.
  i64 heard = 0;      // When the recorder last got anything for this market, heartbeats included.
  i64 channel = -1;   // Bitfinex names a channel by number.
  u64 src = 0;        // The sender's own number for the last message. While it is 0, the engine asks for no new snapshot.
  int pdec = 0, qdec = 0;

  // Work saved from earlier messages. None of it is state: each entry holds the
  // exact input it came from and is only used for that same input, so an old or
  // empty one can cost time but never change an answer. Not in checkpoints.
  std::vector<Digits> digits;
  int digits_pdec = -1, digits_qdec = -1;
  Rows seen[2], spare;

  const Level& best(int s) const { return side[s].back(); }
  static bool better(int s, i64 a, i64 b) { return s ? a < b : a > b; }

  void set(int s, i64 price, i64 size) {
    auto& v = side[s];
    // Finds the first level not worse than this price. Most changes are near the
    // best price, so if the last 64 levels hold it, look only there. Each step
    // halves the range. On ARM clang makes that arithmetic. On Intel it makes a
    // jump that the processor has to guess, and half such guesses are wrong.
    const i64 sign = s ? -1 : 1, key = price * sign;
    size_t i = 0, n = v.size();
    if (n > 64 && v[n - 64].price * sign < key) i = n - 64, n = 64;
    while (n) {
      size_t half = n / 2;
      bool right = v[i + half].price * sign < key;
      i = right ? i + half + 1 : i;
      n = right ? n - half - 1 : half;
    }
    bool found = i < v.size() && v[i].price == price;
    if (!size) {
      if (found) v.erase(v.begin() + long(i));
    } else if (found) {
      v[i].size = size;
    } else {
      v.insert(v.begin() + long(i), {price, size});
    }
  }
  void keep(size_t depth) {
    for (auto& v : side)
      if (v.size() > depth) v.erase(v.begin(), v.end() - long(depth));
  }
  // Snapshots arrive in any order.
  bool sort() {
    for (int s = 0; s < 2; s++) {
      auto worse = [&](auto& a, auto& b) { return better(s, b.price, a.price); };
      auto& v = side[s];
      // In practice they are best first, so turning them round is enough.
      if (std::adjacent_find(v.begin(), v.end(), [&](auto& a, auto& b) { return !worse(b, a); }) == v.end()) {
        std::reverse(v.begin(), v.end());
        continue;
      }
      std::sort(v.begin(), v.end(), worse);
      for (size_t i = 1; i < v.size(); i++)
        if (v[i].price == v[i - 1].price) return false;
    }
    return true;
  }
  bool sane() const { return !side[0].empty() && !side[1].empty() && best(0).price < best(1).price; }
};

inline constexpr std::array<i64, 9> kPow{1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000};

inline constexpr auto kPairs = [] {
  std::array<char, 200> t{};
  for (size_t i = 0; i < 100; i++) t[i * 2] = char('0' + i / 10), t[i * 2 + 1] = char('0' + i % 10);
  return t;
}();

// Kraken's rule: ten best asks then ten best bids, price then size, digits
// only, no leading zeros, joined and put through CRC-32.
inline void write_digits(Digits& to, const Level& l, i64 pd, i64 qd) {
  to.level = l;
  to.len = 0;
  for (i64 v : {l.price / pd, l.size / qd}) {
    char d[20];
    int n = 20;
    for (; v >= 100; v /= 100) memcpy(d + (n -= 2), kPairs.data() + v % 100 * 2, 2);
    if (v >= 10)
      memcpy(d + (n -= 2), kPairs.data() + v * 2, 2);
    else
      d[--n] = char('0' + v);
    memcpy(to.text + to.len, d + n, size_t(20 - n));
    to.len += u32(20 - n);
  }
}
inline u32 kraken_checksum(Book& b) {
  if (b.digits_pdec != b.pdec || b.digits_qdec != b.qdec) {
    b.digits.assign(256, {});
    b.digits_pdec = b.pdec, b.digits_qdec = b.qdec;
  }
  const i64 pd = kPow[size_t(kDecimals - b.pdec)], qd = kPow[size_t(kDecimals - b.qdec)];
  char text[20 * sizeof Digits::text];
  char* out = text;
  for (int s : {1, 0}) {
    auto& v = b.side[s];
    for (size_t k = 0; k < 10 && k < v.size(); k++) {
      const Level& l = v[v.size() - 1 - k];
      // Prices within 256 ticks of each other never share a place.
      Digits& d = b.digits[u64(l.price / pd) % 256];
      if (d.level != l) write_digits(d, l, pd, qd);
      memcpy(out, d.text, sizeof d.text);  // Always the whole field: a fixed size copies fastest.
      out += d.len;
    }
  }
  return crc32(text, size_t(out - text));
}

// Counts the digits at p, up to eight, and reads them as one number, without a
// loop. Needs eight readable bytes.
inline int eight_digits(const char* p, u64& value) {
  u64 x;
  memcpy(&x, p, 8);          // First character in the lowest byte.
  x ^= 0x3030303030303030;   // '0'..'9' become 0..9. Everything else becomes 10 or more.
  u64 other = ((x + 0x7676767676767676) | x) & 0x8080808080808080;  // Marks bytes of 10 or more. The lowest mark is exact.
  int n = other ? std::countr_zero(other) / 8 : 8;
  if (!n) return 0;
  x <<= 64 - 8 * n;  // Drops what follows the number and puts zeros in front of it.
  x = (x * 10 + (x >> 8)) & 0x00FF00FF00FF00FF;     // Four pairs,
  x = (x * 100 + (x >> 16)) & 0x0000FFFF0000FFFF;   // two fours,
  value = (x * 10000 + (x >> 32)) & 0xFFFFFFFF;     // one eight.
  return n;
}

// Reads the few JSON shapes these feeds use. Never looks past the end. Any
// surprise throws Malformed and the book is thrown away, never patched.
struct Malformed {};
class Cursor {
 public:
  Cursor(const char* p, size_t n) : p_(p), end_(p + n) {}
  // These take the quoted text itself, so its length is known when compiling and
  // a comparison is one or two loads instead of a library call.
  template <size_t N>
  bool at(const char (&s)[N], size_t skip = 0) const {
    return size_t(end_ - p_) >= N - 1 + skip && !memcmp(p_ + skip, s, N - 1);
  }
  template <size_t N>
  bool eat(const char (&s)[N]) {
    if (!at(s)) return false;
    p_ += N - 1;
    return true;
  }
  template <size_t N>
  void need(const char (&s)[N]) {
    if (!eat(s)) throw Malformed{};
  }
  template <size_t N>
  bool seek(const char (&s)[N]) {
    if (eat(s)) return true;
    if (at(s, 1)) return p_ += N, true;  // Usually it is next, after a comma.
    auto i = std::string_view(p_, size_t(end_ - p_)).find(s);
    if (i == std::string_view::npos) return false;
    p_ += i + N - 1;
    return true;
  }
  template <size_t N>
  void find(const char (&s)[N]) {
    if (!seek(s)) throw Malformed{};
  }
  bool eat_name(std::string_view s) {
    if (!std::string_view(p_, size_t(end_ - p_)).starts_with(s)) return false;
    p_ += s.size();
    return true;
  }
  std::string_view until(char c) {
    auto q = static_cast<const char*>(memchr(p_, c, size_t(end_ - p_)));
    if (!q) throw Malformed{};
    std::string_view s(p_, size_t(q - p_));
    p_ = q + 1;
    return s;
  }
  u64 integer() {
    u64 v = 0;
    int n = 0;
    for (; p_ < end_ && *p_ >= '0' && *p_ <= '9'; p_++, n++) {
      if (n == 19) throw Malformed{};
      v = v * 10 + u64(*p_ - '0');
    }
    if (!n) throw Malformed{};
    return v;
  }
  // A decimal as hundred-millionths. Handles the ordinary ones here: one to seven
  // digits, then perhaps a point and one to eight more. Anything else, including
  // everything wrong, goes to the careful reader below.
  i64 decimal(int* places = nullptr) {
    if (end_ - p_ >= 18) {  // Sign, 7 digits, point, 8 digits, and the character after.
      const char* p = p_ + (*p_ == '-');
      u64 whole, part = 0;
      int n = eight_digits(p, whole), dec = 0;
      p += n;
      if (*p == '.') dec = eight_digits(p + 1, part), p += 1 + dec;
      if (n && n < 8 && (dec || p[-1] != '.') && (*p < '0' || *p > '9') && *p != 'e' && *p != 'E') {
        i64 v = i64(whole) * kOne + i64(part) * kPow[size_t(kDecimals - dec)];
        if (places) *places = dec;
        v = *p_ == '-' ? -v : v;
        p_ = p;
        return v;
      }
    }
    return careful_decimal(places);
  }
  // Extra non-zero digits are an error, since rounding here would be a silent
  // wrong answer.
  i64 careful_decimal(int* places = nullptr) {
    bool negative = eat("-");
    i64 v = 0;
    int dec = -1, digits = 0;
    for (; p_ < end_; p_++) {
      if (*p_ == '.' && dec < 0) {
        dec = 0;
      } else if (*p_ >= '0' && *p_ <= '9') {
        digits++;
        if (dec == kDecimals) {
          if (*p_ != '0') throw Malformed{};
          continue;
        }
        if (v > (LLONG_MAX - 9) / 10) throw Malformed{};
        v = v * 10 + (*p_ - '0');
        if (dec >= 0) dec++;
      } else {
        break;
      }
    }
    if (!digits || dec == 0) throw Malformed{};
    if (dec < 0) dec = 0;
    if (places) *places = dec;
    int shift = kDecimals - dec;
    if (eat("e") || eat("E")) {
      bool down = eat("-");
      if (!down) eat("+");
      u64 e = integer();
      if (e > 18) throw Malformed{};
      shift += down ? -int(e) : int(e);
    }
    for (; shift > 0; shift--) {
      if (v > LLONG_MAX / 10) throw Malformed{};
      v *= 10;
    }
    for (; shift < 0; shift++) {
      if (v % 10) throw Malformed{};
      v /= 10;
    }
    return negative ? -v : v;
  }
  // 2026-12-23T21:46:04.246031Z to ns since 1970.
  i64 time() {
    auto two = [&](int n) {
      i64 v = 0;
      while (n--) {
        if (p_ == end_ || *p_ < '0' || *p_ > '9') throw Malformed{};
        v = v * 10 + (*p_++ - '0');
      }
      return v;
    };
    i64 y = two(4);
    need("-");
    i64 m = two(2);
    need("-");
    i64 d = two(2);
    need("T");
    i64 h = two(2);
    need(":");
    i64 mi = two(2);
    need(":");
    i64 s = two(2), ns = 0, scale = 100'000'000;
    if (eat("."))
      for (; p_ < end_ && *p_ >= '0' && *p_ <= '9'; p_++, scale /= 10) ns += (*p_ - '0') * scale;
    need("Z");
    if (y < 1970 || y > 2200 || m < 1 || m > 12) throw Malformed{};
    y -= m <= 2;  // Days from civil date, Gregorian calendar.
    i64 era = y / 400, yoe = y - era * 400;
    i64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    i64 days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    return (((days * 24 + h) * 60 + mi) * 60 + s) * 1'000'000'000 + ns;
  }

  // For reusing rows of an earlier message.
  const char* here() const { return p_; }
  void skip(size_t n) { p_ += n; }
  size_t same_as(std::string_view s) const {  // How many of the next characters match s.
    size_t n = std::min(s.size(), size_t(end_ - p_)), i = 0;
    for (; i + 8 <= n; i += 8) {
      u64 a, b;
      memcpy(&a, p_ + i, 8);
      memcpy(&b, s.data() + i, 8);
      if (a != b) return i + size_t(std::countr_zero(a ^ b)) / 8;
    }
    while (i < n && p_[i] == s[i]) i++;
    return i;
  }

 private:
  const char *p_, *end_;
};

enum class Result { Ignored, Updated, Bad };

namespace detail {
inline void begin(Book& b, bool snapshot) {
  if (snapshot) {
    b.side[0].clear();
    b.side[1].clear();
    b.valid = false;
  } else if (!b.valid) {
    throw Malformed{};
  }
}
inline void put(Book& b, bool snapshot, int s, i64 price, i64 size) {
  if (price <= 0 || size < 0) throw Malformed{};
  if (!snapshot)
    b.set(s, price, size);
  else if (size)
    b.side[s].push_back({price, size});
}
inline void finish(Book& b, bool snapshot, size_t depth = SIZE_MAX) {
  if (snapshot && !b.sort()) throw Malformed{};
  b.keep(depth);
  if (!b.sane()) throw Malformed{};
  b.valid = true;
}
inline void advance(Book& b, u64 n) {
  if (b.next && b.next != n + 1) throw Malformed{};
  b.next = n + 2;
}

inline Result kraken(Book& b, Cursor c, std::string_view asset) {
  if (!c.eat("{\"channel\":\"book\",\"type\":\"")) {
    if (c.at("{\"channel\":\"book\"") || c.seek("\"success\":false")) throw Malformed{};
    return Result::Ignored;
  }
  auto type = c.until('"');
  bool snapshot = type == "snapshot";
  if (!snapshot && type != "update") throw Malformed{};
  if (!snapshot && !b.valid) return Result::Ignored;  // Waiting for a fresh snapshot.
  c.eat(",\"data\":[{");
  c.find("\"symbol\":\"");
  if (c.until('/') != asset) throw Malformed{};
  begin(b, snapshot);
  int pdec = 0, qdec = 0;
  for (int s = 0; s < 2; s++) {
    c.find(s ? "\"asks\":[" : "\"bids\":[");
    while (!c.eat("]")) {
      c.eat(",");
      c.need("{\"price\":");
      i64 p = c.decimal(&pdec);
      c.need(",\"qty\":");
      i64 q = c.decimal(&qdec);
      c.need("}");
      // Kraken prints a fixed number of places per market. The checksum needs it.
      if (snapshot && b.side[0].empty() && b.side[1].empty()) b.pdec = pdec, b.qdec = qdec;
      if (pdec != b.pdec || qdec != b.qdec) throw Malformed{};
      put(b, snapshot, s, p, q);
    }
  }
  c.find("\"checksum\":");
  u64 sum = c.integer();
  c.find("\"timestamp\":\"");
  i64 stamp = c.time();
  finish(b, snapshot, 25);
  if (kraken_checksum(b) != sum) throw Malformed{};
  b.stamp = stamp;
  return Result::Updated;
}

inline Result coinbase(Book& b, Cursor c, std::string_view asset) {
  if (c.at("{\"type\":\"error\"")) throw Malformed{};
  c.need("{\"channel\":\"");
  auto channel = c.until('"');
  c.find("\"timestamp\":\"");
  i64 stamp = c.time();
  c.find("\"sequence_num\":");
  advance(b, c.integer());
  if (channel != "l2_data") return Result::Ignored;
  c.need(",\"events\":[");
  do {
    c.need("{\"type\":\"");
    auto type = c.until('"');
    bool snapshot = type == "snapshot";
    if (!snapshot && type != "update") throw Malformed{};
    c.need(",\"product_id\":\"");
    if (c.until('-') != asset) throw Malformed{};
    begin(b, snapshot);
    c.find("\"updates\":[");
    while (!c.eat("]")) {
      c.eat(",");
      c.need("{\"side\":\"");
      auto word = c.until('"');
      int s = word == "bid" ? 0 : word == "offer" ? 1 : throw Malformed{};
      c.need(",\"event_time\":\"");
      c.until('"');  // Not used. Stepping over it is quicker than searching past it.
      c.need(",\"price_level\":\"");
      i64 p = c.decimal();
      c.need("\",\"new_quantity\":\"");
      put(b, snapshot, s, p, c.decimal());
      c.need("\"}");
    }
    c.need("}");
    finish(b, snapshot);
  } while (c.eat(","));
  c.need("]");  // Or an event was cut off, and no number would show it.
  b.stamp = stamp;
  return Result::Updated;
}

// Bitstamp resends its whole book each time, and 97 rows in 100 are the same as
// last time, character for character. Such a row was already read and accepted,
// so it means what it meant then. Only the others are read again.
inline constexpr size_t kBitstampDepth = 25;
inline void bitstamp_side(Book& b, Cursor& c, int s) {
  const Rows& old = b.seen[s];
  Rows& now = b.spare;
  now.length.clear();
  now.level.clear();
  const char* start = c.here();
  size_t i = 0, at = 0;  // The old row we expect next, and where its text is.
  auto step = [&] { at += old.length[i++]; };
  while (!c.eat("]")) {
    size_t first = i, from = at, same = at + c.same_as(std::string_view(old.text).substr(at));
    // The character after the row must match too. An old last row has no comma,
    // so it is not the same as a row in the middle.
    while (i < old.length.size() && at + old.length[i] < same) step();
    now.length.insert(now.length.end(), old.length.begin() + long(first), old.length.begin() + long(i));
    now.level.insert(now.level.end(), old.level.begin() + long(first), old.level.begin() + long(i));
    c.skip(at - from);
    if (i > first) continue;
    const char* row = c.here();
    c.need("[\"");
    i64 p = c.decimal();
    c.need("\",\"");
    i64 q = c.decimal();
    c.need("\"]");
    if (c.eat(",") && !c.at("[")) throw Malformed{};  // A list that stops at a comma has lost something.
    if (p <= 0 || q < 0) throw Malformed{};
    now.length.push_back(u32(c.here() - row));
    now.level.push_back({p, q});
    // Step past old rows this one replaces, or that are gone.
    while (i < old.length.size() && !Book::better(s, p, old.level[i].price)) step();
  }
  now.text.assign(start, c.here());
  // If the rows really are best first, the ones past the depth we keep cannot
  // matter. Otherwise hand over all of them to be sorted and checked.
  bool ordered = true;
  for (size_t k = 0; k < now.level.size(); k++)
    ordered &= now.level[k].size > 0 && (!k || Book::better(s, now.level[k - 1].price, now.level[k].price));
  size_t take = ordered ? std::min(now.level.size(), kBitstampDepth) : now.level.size();
  for (size_t k = 0; k < take; k++) put(b, true, s, now.level[k].price, now.level[k].size);
  std::swap(b.seen[s], b.spare);
}

inline Result bitstamp(Book& b, Cursor c) {
  if (!c.eat("{\"data\":{\"timestamp\":\"")) {
    // Only news about the link has such a name. Anything else should have been a book.
    if (!c.seek("\"event\":\"bts:") || c.at("error") || c.at("request_reconnect") || c.at("unsubscription")) throw Malformed{};
    return Result::Ignored;
  }
  c.find("\"microtimestamp\":\"");
  u64 micros = c.integer();
  if (micros > LLONG_MAX / 1000) throw Malformed{};
  i64 stamp = i64(micros) * 1000;
  if (stamp <= b.stamp) return Result::Ignored;
  begin(b, true);  // Every message replaces the whole book.
  for (int s = 0; s < 2; s++) {
    c.find(s ? "\"asks\":[" : "\"bids\":[");
    bitstamp_side(b, c, s);
  }
  finish(b, true, kBitstampDepth);
  b.stamp = stamp;
  return Result::Updated;
}

inline Result bitfinex(Book& b, Cursor c, std::string_view asset) {
  if (c.at("{")) {
    if (c.at("{\"event\":\"error\"") || c.at("{\"event\":\"unsubscribed\"")) throw Malformed{};
    Cursor info = c;
    if (info.seek("\"platform\":{\"status\":0")) throw Malformed{};
    if (info.seek("\"code\":20051") || info.seek("\"code\":20060") || info.seek("\"code\":20061")) throw Malformed{};
    if (c.eat("{\"event\":\"subscribed\",\"channel\":\"book\",\"chanId\":")) {
      i64 id = i64(c.integer());
      c.find("\"symbol\":\"t");
      if (c.eat_name(asset) && (c.at(":") || c.at("USD"))) b.channel = id;
    }
    return Result::Ignored;
  }
  c.need("[");
  if (i64(c.integer()) != b.channel) return Result::Ignored;
  c.need(",");
  if (c.eat("\"hb\",")) {
    advance(b, c.integer());
    return Result::Ignored;
  }
  c.need("[");
  bool snapshot = c.at("[");
  begin(b, snapshot);
  auto row = [&] {
    i64 p = c.decimal();
    c.need(",");
    u64 count = c.integer();
    c.need(",");
    i64 amount = c.decimal();
    c.need("]");
    if (!amount) throw Malformed{};
    put(b, snapshot, amount < 0, p, count ? std::abs(amount) : 0);
  };
  if (snapshot) {
    do {
      c.need("[");
      row();
    } while (c.eat(","));
    c.need("]");
  } else {
    row();
  }
  c.need(",");
  advance(b, c.integer());
  finish(b, snapshot);
  return Result::Updated;
}
}  // namespace detail

inline constexpr auto kAsset = [] {  // The names with their lengths, so no message has to count letters.
  std::array<std::string_view, kAssets> t;
  for (size_t i = 0; i < t.size(); i++) t[i] = kAssetName[i];
  return t;
}();

// Applies one recorded message. After Bad the book stays invalid until a new
// snapshot: a missed update can never be repaired by a later one.
inline Result apply(Book& b, const Rec& r, const char* payload) {
  Cursor c(payload, r.len);
  std::string_view asset = kAsset[r.stream % kAssets];
  b.src = r.src;
  try {
    Result out = Result::Ignored;
    switch (r.fmt) {
      case Coinbase: out = detail::coinbase(b, c, asset); break;
      case Kraken: out = detail::kraken(b, c, asset); break;
      case Bitstamp: out = detail::bitstamp(b, c); break;
      case Bitfinex: out = detail::bitfinex(b, c, asset); break;
      default: throw Malformed{};
    }
    return out;
  } catch (const Malformed&) {
    b.valid = false;
    b.next = 0;  // Count again from the next message, or the snapshot that mends this is refused too.
    return Result::Bad;
  }
}
}  // namespace flux
