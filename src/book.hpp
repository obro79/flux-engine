// One market's order book, plus the four exchanges' message formats.
#pragma once
#include <algorithm>
#include <climits>
#include <vector>

#include "log.hpp"

namespace flux {
struct Level {
  i64 price, size;
  bool operator==(const Level&) const = default;
};

struct Book {
  // Best price last, so the busy end of the vector is the cheap end to change.
  std::vector<Level> side[2];  // 0 bids, 1 asks
  bool valid = false;
  u64 next = 0;       // Next expected exchange number, plus one. Zero means unknown.
  i64 stamp = 0;      // The exchange's own time for this state, in ns. Zero if it sends none.
  i64 heard = 0;      // When the recorder last got anything for this market, heartbeats included.
  i64 channel = -1;   // Bitfinex names a channel by number.
  u64 src = 0;        // Fake exchange only: the last message applied.
  int pdec = 0, qdec = 0;

  const Level& best(int s) const { return side[s].back(); }
  static bool better(int s, i64 a, i64 b) { return s ? a < b : a > b; }

  void set(int s, i64 price, i64 size) {
    auto& v = side[s];
    // Most changes are near the best price. Look there before searching.
    size_t i = v.size();
    for (int tries = 0; i && tries < 8 && better(s, v[i - 1].price, price); tries++) i--;
    if (i && better(s, v[i - 1].price, price))
      i = size_t(std::partition_point(v.begin(), v.begin() + long(i), [&](const Level& l) { return better(s, price, l.price); }) -
                 v.begin());
    bool found = i < v.size() && v[i].price == price;
    if (!found && i && v[i - 1].price == price) found = true, i--;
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
      std::sort(side[s].begin(), side[s].end(), [&](auto& a, auto& b) { return better(s, b.price, a.price); });
      for (size_t i = 1; i < side[s].size(); i++)
        if (side[s][i].price == side[s][i - 1].price) return false;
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
inline u32 kraken_checksum(const Book& b) {
  char text[2 * 10 * 2 * 20];
  char* out = text;
  auto put = [&](i64 v) {
    char d[20];
    int n = 20;
    // Two digits per division. This is the engine's second busiest loop.
    for (; v >= 100; v /= 100) memcpy(d + (n -= 2), kPairs.data() + v % 100 * 2, 2);
    if (v >= 10)
      memcpy(d + (n -= 2), kPairs.data() + v * 2, 2);
    else
      d[--n] = char('0' + v);
    memcpy(out, d + n, size_t(20 - n));
    out += 20 - n;
  };
  const i64 pd = kPow[size_t(kDecimals - b.pdec)], qd = kPow[size_t(kDecimals - b.qdec)];
  for (int s : {1, 0}) {
    auto& v = b.side[s];
    for (size_t k = 0; k < 10 && k < v.size(); k++) {
      const Level& l = v[v.size() - 1 - k];
      put(l.price / pd);
      put(l.size / qd);
    }
  }
  return crc32(text, size_t(out - text));
}

// Reads the few JSON shapes these feeds use. Never looks past the end. Any
// surprise throws Malformed and the book is thrown away, never patched.
struct Malformed {};
class Cursor {
 public:
  Cursor(const char* p, size_t n) : p_(p), end_(p + n) {}
  bool at(std::string_view s) const { return size_t(end_ - p_) >= s.size() && !memcmp(p_, s.data(), s.size()); }
  bool eat(std::string_view s) {
    if (!at(s)) return false;
    p_ += s.size();
    return true;
  }
  void need(std::string_view s) {
    if (!eat(s)) throw Malformed{};
  }
  bool seek(std::string_view s) {
    if (eat(s)) return true;
    auto i = std::string_view(p_, size_t(end_ - p_)).find(s);
    if (i == std::string_view::npos) return false;
    p_ += i + s.size();
    return true;
  }
  void find(std::string_view s) {
    if (!seek(s)) throw Malformed{};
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
  // A decimal as hundred-millionths. Extra non-zero digits are an error, since
  // rounding here would be a silent wrong answer.
  i64 decimal(int* places = nullptr) {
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
    if (c.seek("\"success\":false")) throw Malformed{};
    return Result::Ignored;
  }
  auto type = c.until('"');
  bool snapshot = type == "snapshot";
  if (!snapshot && type != "update") throw Malformed{};
  if (!snapshot && !b.valid) return Result::Ignored;  // Waiting for a fresh snapshot.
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
      c.find("\"price_level\":\"");
      i64 p = c.decimal();
      c.need("\",\"new_quantity\":\"");
      put(b, snapshot, s, p, c.decimal());
      c.need("\"}");
    }
    c.need("}");
    finish(b, snapshot);
  } while (c.eat(","));
  b.stamp = stamp;
  return Result::Updated;
}

inline Result bitstamp(Book& b, Cursor c) {
  if (!c.eat("{\"data\":{\"timestamp\":\"")) {
    if (c.seek("bts:error") || c.seek("bts:request_reconnect") || c.seek("bts:unsubscription")) throw Malformed{};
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
    while (!c.eat("]")) {
      c.eat(",");
      c.need("[\"");
      i64 p = c.decimal();
      c.need("\",\"");
      put(b, true, s, p, c.decimal());
      c.need("\"]");
    }
  }
  finish(b, true, 25);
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
      if (c.eat(asset) && (c.at(":") || c.at("USD"))) b.channel = id;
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

// Applies one recorded message. After Bad the book stays invalid until a new
// snapshot: a missed update can never be repaired by a later one.
inline Result apply(Book& b, const Rec& r, const char* payload) {
  Cursor c(payload, r.len);
  std::string_view asset = kAssetName[r.stream % kAssets];
  try {
    Result out = Result::Ignored;
    switch (r.fmt) {
      case Coinbase: out = detail::coinbase(b, c, asset); break;
      case Kraken: out = detail::kraken(b, c, asset); break;
      case Bitstamp: out = detail::bitstamp(b, c); break;
      case Bitfinex: out = detail::bitfinex(b, c, asset); break;
      default: throw Malformed{};
    }
    if (out == Result::Updated) b.src = r.src;
    return out;
  } catch (const Malformed&) {
    b.valid = false;
    return Result::Bad;
  }
}
}  // namespace flux
