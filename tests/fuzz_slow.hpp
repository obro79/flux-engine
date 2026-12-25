// The slow way to read the four exchanges' messages, for fuzz_parse.cpp to compare
// with book.hpp. It reads the whole text as JSON first, keeps levels in a sorted
// map and numbers as text for as long as it can. It shares no code with book.hpp.
//
// It only has an opinion on a message with exactly the fields an exchange sends, in
// the same order, with quotes where the exchange puts them. About anything else it
// says Unclear, and then nothing is compared.
#pragma once
#include <algorithm>
#include <climits>
#include <ctime>
#include <map>
#include <string>
#include <vector>

#include "book.hpp"

namespace slow {
using namespace flux;
struct Unclear {};
struct Wrong {};  // The book must be thrown away.
inline void clear(bool ok) {
  if (!ok) throw Unclear{};
}
inline void right(bool ok) {
  if (!ok) throw Wrong{};
}

struct Json {
  char kind = 0;  // One of " { [ or 0 for a number or a bare word.
  std::string text, keys;  // Keys of an object, with commas between them.
  std::vector<Json> at;
};
inline Json read(std::string_view& s, int depth = 0) {
  auto take = [&] {
    clear(!s.empty() && depth < 9);
    char c = s[0];
    s.remove_prefix(1);
    return c;
  };
  Json j;
  j.kind = take();
  if (j.kind == '"') {
    for (char c; (c = take()) != '"'; j.text += c) clear(c >= ' ' && c != '\\');
  } else if (j.kind == '{' || j.kind == '[') {
    const char end = j.kind == '{' ? '}' : ']';
    if (!s.empty() && s[0] == end) return take(), j;
    char c = ',';
    for (; c == ','; c = take()) {
      if (j.kind == '{') {
        Json key = read(s, depth + 1);
        clear(key.kind == '"' && take() == ':');
        j.keys += (j.keys.empty() ? "" : ",") + key.text;
      }
      j.at.push_back(read(s, depth + 1));
    }
    clear(c == end);
  } else {
    auto plain = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == 'E' || c == '.' || c == '+' || c == '-'; };
    clear(plain(j.kind));
    j.text = j.kind, j.kind = '0';
    while (!s.empty() && plain(s[0])) j.text += take();
  }
  return j;
}

inline const std::string& quoted(const Json& j) { return clear(j.kind == '"'), j.text; }
inline const std::string& bare(const Json& j) { return clear(j.kind == '0'), j.text; }
inline const std::vector<Json>& list(const Json& j) { return clear(j.kind == '['), j.at; }

inline bool digits(const std::string& s) { return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos; }
inline i64 whole(const std::string& s) { return clear(digits(s) && s.size() <= 18), std::stoll(s); }
// A decimal in hundred-millionths: write it without point and exponent, then read that.
inline i64 units(std::string t) {
  const bool minus = t.starts_with("-");
  if (minus) t.erase(0, 1);
  i64 power = 0;
  if (size_t e = t.find_first_of("eE"); e != std::string::npos) {
    std::string p = t.substr(e + 1);
    const bool down = p.starts_with("-");
    if (down || p.starts_with("+")) p.erase(0, 1);
    power = whole(p), t.resize(e);
    clear(power <= 18);
    if (down) power = -power;
  }
  std::string part;
  if (size_t point = t.find('.'); point != std::string::npos) part = t.substr(point + 1), t.resize(point), clear(digits(part));
  clear(digits(t));
  if (part.size() > 8) right(part.find_first_not_of('0', 8) == std::string::npos), part.resize(8);
  t += part;
  i64 zeros = 8 - i64(part.size()) + power;
  clear(i64(t.size()) + std::max<i64>(zeros, 0) <= 18);
  if (zeros > 0) t.append(size_t(zeros), '0');
  for (; zeros < 0 && !t.empty(); zeros++) right(t.back() == '0'), t.pop_back();
  return (minus ? -1 : 1) * (t.empty() ? 0 : std::stoll(t));
}
inline i64 nanoseconds(const std::string& t) {
  std::string shape = t;
  for (char& c : shape) c = c >= '0' && c <= '9' ? '0' : c;
  clear(t.size() >= 20 && t.size() <= 30 && t.size() != 21 && shape == ("0000-00-00T00:00:00" + (t.size() > 20 ? "." + std::string(t.size() - 21, '0') : "") + "Z"));
  tm at{};
  sscanf(t.c_str(), "%d-%d-%dT%d:%d:%d", &at.tm_year, &at.tm_mon, &at.tm_mday, &at.tm_hour, &at.tm_min, &at.tm_sec);
  right(at.tm_year >= 1970 && at.tm_year <= 2200 && at.tm_mon >= 1 && at.tm_mon <= 12);
  at.tm_year -= 1900, at.tm_mon--;
  return i64(timegm(&at)) * kOne * 10 + (t.size() > 20 ? std::stoll((t.substr(20, t.size() - 21) + "00000000").substr(0, 9)) : 0);
}

struct Market {
  struct Size {
    i64 size;
    std::string digits;  // Of price and size, as Kraken's checksum wants them.
  };
  std::map<i64, Size> side[2];
  bool valid = false, twice = false;
  u64 next = 0;
  i64 stamp = 0, channel = -1;
  std::string places;  // Kraken: how the numbers of this market are written.
  std::string checksum;  // Kraken: what it should be, if the last message said 0.

  void begin(bool snapshot) {
    right(snapshot || valid);
    if (snapshot) side[0].clear(), side[1].clear(), valid = twice = false;
  }
  void put(bool snapshot, size_t s, i64 price, i64 size, const std::string& text = "") {
    right(price > 0 && size >= 0);
    if (snapshot && size) twice |= side[s].contains(price);
    if (size) side[s][price] = {size, text};
    else if (!snapshot) side[s].erase(price);
  }
  void finish(bool snapshot, size_t depth) {
    right(!snapshot || !twice);
    while (side[0].size() > depth) side[0].erase(side[0].begin());
    while (side[1].size() > depth) side[1].erase(std::prev(side[1].end()));
    right(!side[0].empty() && !side[1].empty() && side[0].rbegin()->first < side[1].begin()->first);
    valid = true;
  }
  void advance(const Json& number) {
    const u64 n = u64(whole(bare(number)));
    right(!next || next == n + 1);
    next = n + 2;
  }

  Result kraken(const Json& m, const std::string& asset) {
    clear(m.keys == "channel,type,data" && quoted(m.at[0]) == "book" && list(m.at[2]).size() == 1);
    const bool snapshot = quoted(m.at[1]) == "snapshot";
    right(snapshot || m.at[1].text == "update");
    if (!snapshot && !valid) return Result::Ignored;
    const Json& d = m.at[2].at[0];
    clear(d.keys == "symbol,bids,asks,checksum,timestamp" && quoted(d.at[0]).find('/') != std::string::npos);
    right(d.at[0].text.substr(0, d.at[0].text.find('/')) == asset);
    begin(snapshot);
    for (size_t s = 0; s < 2; s++)
      for (const Json& row : list(d.at[1 + s])) {
        clear(row.keys == "price,qty");
        std::string text, shape;
        for (const Json& x : row.at) {
          clear(bare(x).find_first_not_of("0123456789.") == std::string::npos);
          const size_t point = std::min(x.text.find('.'), x.text.size() - 1), decimals = x.text.size() - 1 - point;
          clear(decimals <= 8);
          shape += std::to_string(decimals) + ' ';
          std::string plain;
          for (char c : x.text)
            if (c != '.' && !(plain.empty() && c == '0')) plain += c;
          text += plain;
        }
        if (snapshot && side[0].empty() && side[1].empty()) places = shape;
        const i64 price = units(row.at[0].text), size = units(row.at[1].text);
        right(shape == places);
        put(snapshot, s, price, size, text);
      }
    const i64 sum = whole(bare(d.at[3])), time = nanoseconds(quoted(d.at[4]));
    finish(snapshot, 25);
    std::string text;
    size_t n = 0;
    for (auto& [price, x] : side[1])
      if (n++ < 10) text += x.digits;
    n = 0;
    for (auto i = side[0].rbegin(); i != side[0].rend() && n < 10; ++i, n++) text += i->second.digits;
    const u32 want = crc32(text.data(), text.size());
    if (!sum) checksum = std::to_string(want);
    right(!sum || sum == want);
    stamp = time;
    return Result::Updated;
  }
  Result coinbase(const Json& m, const std::string& asset) {
    clear(m.keys == "channel,timestamp,sequence_num,events" && m.at[3].kind == '[');
    const i64 time = nanoseconds(quoted(m.at[1]));
    advance(m.at[2]);
    if (quoted(m.at[0]) != "l2_data") return Result::Ignored;
    right(!m.at[3].at.empty());
    for (const Json& e : m.at[3].at) {
      clear(e.keys == "type,product_id,updates" && quoted(e.at[1]).find('-') != std::string::npos);
      const bool snapshot = quoted(e.at[0]) == "snapshot";
      right((snapshot || e.at[0].text == "update") && e.at[1].text.substr(0, e.at[1].text.find('-')) == asset);
      begin(snapshot);
      for (const Json& row : list(e.at[2])) {
        clear(row.keys == "side,event_time,price_level,new_quantity");
        quoted(row.at[1]);
        right(quoted(row.at[0]) == "bid" || row.at[0].text == "offer");
        put(snapshot, row.at[0].text == "offer", units(quoted(row.at[2])), units(quoted(row.at[3])));
      }
      finish(snapshot, SIZE_MAX);
    }
    stamp = time;
    return Result::Updated;
  }
  Result bitstamp(const Json& m) {
    clear(m.keys == "data,channel,event" && m.at[0].keys == "timestamp,microtimestamp,bids,asks");
    quoted(m.at[0].at[0]);
    const i64 micros = whole(quoted(m.at[0].at[1]));
    right(micros <= INT64_MAX / 1000);
    if (micros * 1000 <= stamp) return Result::Ignored;
    begin(true);
    for (size_t s = 0; s < 2; s++)
      for (const Json& row : list(m.at[0].at[2 + s])) {
        clear(list(row).size() == 2);
        put(true, s, units(quoted(row.at[0])), units(quoted(row.at[1])));
      }
    finish(true, 25);
    stamp = micros * 1000;
    return Result::Updated;
  }
  Result bitfinex(const Json& m) {
    clear(m.kind == '[' && m.at.size() == 3);
    if (whole(bare(m.at[0])) != channel) return Result::Ignored;
    const Json& d = m.at[1];
    if (d.kind == '"' && d.text == "hb") return advance(m.at[2]), Result::Ignored;
    clear(d.kind == '[' && !d.at.empty());
    const bool snapshot = d.at[0].kind == '[';
    begin(snapshot);
    for (const Json& row : snapshot ? d.at : std::vector<Json>{d}) {
      clear(list(row).size() == 3);
      const i64 price = units(bare(row.at[0])), count = whole(bare(row.at[1])), amount = units(bare(row.at[2]));
      right(amount != 0);
      put(snapshot, amount < 0, price, count ? std::abs(amount) : 0);
    }
    advance(m.at[2]);
    finish(snapshot, SIZE_MAX);
    return Result::Updated;
  }
  // The messages with which an exchange says that it sends no more, or that what it sent is not to be trusted.
  static bool stopped(u8 venue, const Json& m) {
    if (venue == Coinbase) return m.keys == "type,message" && quoted(m.at[0]) == "error";
    if (venue == Kraken) return m.keys == "error,method,success" && bare(m.at[2]) == "false";
    const std::string said = m.keys.starts_with("event,") ? quoted(m.at[0]) : "";
    if (venue == Bitstamp) return m.keys == "event,channel,data" && (said == "bts:error" || said == "bts:request_reconnect" || said == "bts:unsubscription_succeeded");
    if (m.keys == "event,version,platform") return said == "info" && m.at[2].keys == "status" && bare(m.at[2].at[0]) == "0";
    if (m.keys == "event,code,msg" && said == "info") return bare(m.at[1]) == "20051" || m.at[1].text == "20060" || m.at[1].text == "20061";
    return (m.keys == "event,msg,code" && said == "error") || (m.keys == "event,status,chanId" && said == "unsubscribed");
  }
  Result apply(u8 venue, const Json& m, const std::string& asset) {
    checksum.clear();
    try {
      right(!stopped(venue, m));
      return venue == Coinbase ? coinbase(m, asset) : venue == Kraken ? kraken(m, asset) : venue == Bitstamp ? bitstamp(m) : bitfinex(m);
    } catch (const Wrong&) {
      return valid = false, next = 0, Result::Bad;  // It counts again from the next message.
    }
  }
};
}  // namespace slow
