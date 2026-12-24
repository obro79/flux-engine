// The live state: every book from both recorders, and the best way to trade.
//
// Everything here is a pure function of how far each log has been read. That is
// what makes a replay able to check any answer the live engine ever gave.
#pragma once
#include <memory>

#include "book.hpp"

namespace flux {
struct Quote {
  u64 pos[2];               // How much of log A and log B this answer used.
  i64 bid, ask;             // Best single prices across venues. Zero if none.
  i64 buy_cost, sell_cost;  // Whole cost of the asset's standard order, in hundred-millionths of a dollar.
  i64 buy_filled, sell_filled;
  u8 bid_venue, ask_venue, asset, venues;
  u8 from[kVenues];  // 0 log A, 1 log B, 2 unavailable
  bool operator==(const Quote&) const = default;
};
static_assert(sizeof(Quote) == 72);

struct Side {
  std::array<Book, kStreams> book;
  u64 seq = 0, bad = 0, updates = 0;
  i64 last = 0;  // Arrival time of the newest record, ticks included.
  bool ended = false;
};

// Kraken's checksum only proves ten levels. The rest of its book could hide a
// lost update, so it is not used to price anything.
inline constexpr std::array<size_t, kVenues> kProven{25, 10, 25, 25};
inline constexpr i64 kStale = 1'000'000'000;
// One market can hang while the rest tick. Over 14 recorded minutes no healthy
// one was silent for more than 15 s, which is Bitfinex's own heartbeat.
inline constexpr i64 kSilent = 30'000'000'000;

class State {
 public:
  std::array<Side, 2> side;

  // Returns the asset that changed, or -1. `bad` reports a book that just broke.
  int apply(int s, const Rec& r, const char* payload, bool* bad = nullptr) {
    Side& x = side[size_t(s)];
    x.seq = r.seq;
    x.last = r.t;
    if (r.kind == Open || r.kind == Close) {
      if (r.stream == kAll) {
        for (auto& b : x.book) reset(b);
        return kAssets;  // All of them.
      }
      if (r.stream >= kStreams) return -1;
      reset(x.book[r.stream]);
      return r.stream % kAssets;
    }
    if (r.kind == End) x.ended = true;
    if ((r.kind != Frame && r.kind != Snapshot) || r.stream >= kStreams) return -1;
    Book& b = x.book[r.stream];
    b.heard = r.t;
    Result result = flux::apply(b, r, payload);
    if (result == Result::Ignored) return -1;
    if (result == Result::Bad) {
      x.bad++;
      if (bad) *bad = true;
    } else {
      x.updates++;
    }
    return r.stream % kAssets;
  }

  // Both recorders carry the same feed. Use whichever copy is further along by
  // the exchange's own clock, so a slow copy can never pull prices backwards.
  int pick(int stream) const {
    const Book &a = side[0].book[size_t(stream)], &b = side[1].book[size_t(stream)];
    const i64 now = std::max(side[0].last, side[1].last);
    bool ga = a.valid && now - side[0].last <= kStale && now - a.heard <= kSilent;
    bool gb = b.valid && now - side[1].last <= kStale && now - b.heard <= kSilent;
    // Bitfinex sends no time, so its stamps tie. Leave a copy that went quiet.
    if (ga && gb) return a.stamp != b.stamp ? b.stamp > a.stamp : b.heard - a.heard > kStale;
    return ga ? 0 : gb ? 1 : 2;
  }

  Quote quote(int asset) const {
    Quote q{};
    q.pos[0] = side[0].seq;
    q.pos[1] = side[1].seq;
    q.asset = u8(asset);
    q.bid_venue = q.ask_venue = 255;
    std::array<const Book*, kVenues> book{};
    for (int v = 0; v < kVenues; v++) {
      int from = pick(v * kAssets + asset);
      q.from[v] = u8(from);
      if (from == 2) continue;
      book[size_t(v)] = &side[size_t(from)].book[size_t(v * kAssets + asset)];
      q.venues++;
      i64 bid = book[size_t(v)]->best(0).price, ask = book[size_t(v)]->best(1).price;
      if (bid > q.bid) q.bid = bid, q.bid_venue = u8(v);
      if (!q.ask || ask < q.ask) q.ask = ask, q.ask_venue = u8(v);
    }
    i64 want = kOrder[size_t(asset)] * kOne;
    route(book, 1, want, q.buy_cost, q.buy_filled);
    route(book, 0, want, q.sell_cost, q.sell_filled);
    return q;
  }

  // Take the best remaining price from any venue until the order is full.
  static void route(const std::array<const Book*, kVenues>& book, int s, i64 want, i64& cost, i64& filled,
                    const std::array<size_t, kVenues>& depth = kProven) {
    std::array<size_t, kVenues> at{};
    __int128 total = 0;
    filled = 0;
    while (filled < want) {
      int pick = -1;
      i64 price = 0;
      for (size_t v = 0; v < kVenues; v++) {
        if (!book[v]) continue;
        auto& levels = book[v]->side[s];
        if (at[v] >= levels.size() || at[v] >= depth[v]) continue;
        i64 p = levels[levels.size() - 1 - at[v]].price;
        if (pick < 0 || Book::better(s, p, price)) pick = int(v), price = p;
      }
      if (pick < 0) break;
      auto& levels = book[size_t(pick)]->side[s];
      i64 take = std::min(want - filled, levels[levels.size() - 1 - at[size_t(pick)]++].size);
      total += __int128(price) * take;
      filled += take;
    }
    cost = i64(total / kOne);
  }

 private:
  static void reset(Book& b) {
    b.valid = false;
    b.next = 0;
    b.stamp = 0;
    b.channel = -1;
    b.side[0].clear();
    b.side[1].clear();
  }
};

// A checkpoint is a saved State plus both read positions, so a restart reads
// only what came after. Written beside the old one, then renamed over it.
namespace checkpoint {
inline constexpr u64 kMagic = 0x33304b4358554c46;  // FLUXCK03
struct Where {
  u64 index = 1, offset = 0;
};
inline void save(const std::string& path, const State& s, const std::array<Where, 2>& where) {
  std::vector<char> out;
  auto put = [&](const auto& v) { out.insert(out.end(), reinterpret_cast<const char*>(&v), reinterpret_cast<const char*>(&v + 1)); };
  put(kMagic);
  for (size_t i = 0; i < 2; i++) {
    const Side& x = s.side[i];
    put(where[i]);
    put(x.seq), put(x.bad), put(x.updates), put(x.last), put(u64(x.ended));
    for (const Book& b : x.book) {
      put(u64(b.valid)), put(b.next), put(b.stamp), put(b.heard), put(b.channel), put(b.src), put(b.pdec), put(b.qdec);
      for (auto& v : b.side) {
        put(u64(v.size()));
        auto p = reinterpret_cast<const char*>(v.data());
        out.insert(out.end(), p, p + v.size() * sizeof(Level));
      }
    }
  }
  put(u64(crc32(out.data(), out.size())));
  std::string tmp = path + ".tmp";
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) fail("write checkpoint");
  for (size_t at = 0; at < out.size();) {
    ssize_t n = write(fd, out.data() + at, out.size() - at);
    if (n <= 0) fail("write checkpoint");
    at += size_t(n);
  }
  if (fsync(fd) || close(fd) || rename(tmp.c_str(), path.c_str())) fail("save checkpoint");
}
// False if there is none or it is damaged. The caller then reads everything.
inline bool load(const std::string& path, State& s, std::array<Where, 2>& where) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  std::vector<char> in;
  char chunk[1 << 16];
  for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0;) in.insert(in.end(), chunk, chunk + n);
  fclose(f);
  u64 sum;
  if (in.size() < 16) return false;
  memcpy(&sum, in.data() + in.size() - 8, 8);
  if (crc32(in.data(), in.size() - 8) != sum) return false;
  const char* p = in.data();
  auto get = [&](auto& v) { memcpy(&v, p, sizeof v), p += sizeof v; };
  u64 n;
  get(n);
  if (n != kMagic) return false;
  for (size_t i = 0; i < 2; i++) {
    Side& x = s.side[i];
    get(where[i]);
    get(x.seq), get(x.bad), get(x.updates), get(x.last), get(n), x.ended = n;
    for (Book& b : x.book) {
      get(n), b.valid = n;
      get(b.next), get(b.stamp), get(b.heard), get(b.channel), get(b.src), get(b.pdec), get(b.qdec);
      for (auto& v : b.side) {
        get(n);
        v.resize(n);
        memcpy(static_cast<void*>(v.data()), p, n * sizeof(Level));
        p += n * sizeof(Level);
      }
    }
  }
  return true;
}
}  // namespace checkpoint
}  // namespace flux
