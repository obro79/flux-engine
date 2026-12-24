// A fake exchange that misbehaves on request. It speaks Kraken's format on all
// 48 markets, checksums included, from a seed, so a run can be repeated.
//
// Commands on standard input: "cut A", "drop A 5", "damage B" or
// "damage B 6" (which byte), "last 30" (lose the final messages everywhere).
#include <deque>
#include <random>
#include <sstream>

#include "book.hpp"
#include "wire.hpp"
using namespace flux;

namespace {
struct Market {
  Book book;  // Forty levels a side. Clients are shown the best 25.
  i64 tick;
  u64 src = 0;
};
struct Client {
  int fd;
  char name;
  std::vector<char> out;
  size_t sent = 0;
  int drop = 0;
  i64 damage = -1;  // Which byte of the next message to break.
};

struct Random {  // Small, fast and the same everywhere.
  u64 s;
  u64 next() {
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return s;
  }
  u64 below(u64 n) { return (next() >> 11) % n; }
};

class Exchange {
  std::array<Market, kStreams> market_;
  std::string text_;
  size_t pad_;
  Random rnd_;
  i64 clock_ = 1'800'000'000'000'000'000;  // The exchange's own time.
  static constexpr size_t kLevels = 40, kShown = 25;

  void number(i64 v, int places) {
    char b[32];
    i64 one = kPow[size_t(places)], unit = kPow[size_t(kDecimals - places)];
    v /= unit;
    text_.append(b, size_t(snprintf(b, sizeof b, places ? "%lld.%0*lld" : "%lld", (long long)(v / one), places, (long long)(v % one))));
  }
  void levels(const std::vector<Level>& v, int pdec) {
    for (size_t i = 0; i < v.size(); i++) {
      text_ += i ? ",{\"price\":" : "{\"price\":";
      number(v[i].price, pdec);
      text_ += ",\"qty\":";
      number(v[i].size, 8);
      text_ += '}';
    }
  }
  void write(int i, const char* type, const std::vector<Level>& bids, const std::vector<Level>& asks) {
    Market& m = market_[size_t(i)];
    text_ = "{\"channel\":\"book\",\"type\":\"";
    text_ += type;
    text_ += "\",\"data\":[{\"symbol\":\"";
    text_ += kAssetName[size_t(i % kAssets)];
    text_ += "/USD\",\"bids\":[";
    levels(bids, m.book.pdec);
    text_ += "],\"asks\":[";
    levels(asks, m.book.pdec);
    time_t s = time_t(m.book.stamp / 1'000'000'000);
    tm d;
    gmtime_r(&s, &d);
    char b[96];
    snprintf(b, sizeof b, "],\"checksum\":%u,\"timestamp\":\"%04d-%02d-%02dT%02d:%02d:%02d.%09lldZ\"}]}", kraken_checksum(m.book),
             d.tm_year + 1900, d.tm_mon + 1, d.tm_mday, d.tm_hour, d.tm_min, d.tm_sec, (long long)(m.book.stamp % 1'000'000'000));
    text_ += b;
    text_.resize(std::max(text_.size(), pad_), ' ');
  }
  std::vector<Level> shown(const Book& b, int s) const {
    auto& v = b.side[s];
    return {v.rbegin(), v.rbegin() + long(std::min(kShown, v.size()))};
  }
  i64 size() { return i64(1 + rnd_.below(2'000'000'000)); }

 public:
  Exchange(u64 seed, size_t pad) : pad_(pad), rnd_{seed * 2654435769 + 1} {
    constexpr std::array<double, kAssets> price{46850, 1514, 58.7, .769, .049, .126, 5.1, 9.2, 41, .77, .1138, 1.9};
    for (int i = 0; i < kStreams; i++) {
      Market& m = market_[size_t(i)];
      m.book.pdec = price[size_t(i % kAssets)] > 1000 ? 2 : price[size_t(i % kAssets)] > 1 ? 4 : 6;
      m.book.qdec = 8;
      m.tick = kPow[size_t(kDecimals - m.book.pdec)] * (i % kAssets < 2 ? 10 : 1);
      i64 mid = i64(price[size_t(i % kAssets)] * 1e8) / m.tick * m.tick;
      for (int k = 1; k <= int(kLevels); k++) m.book.set(0, mid - k * m.tick, size()), m.book.set(1, mid + k * m.tick, size());
      m.book.stamp = clock_;
    }
  }
  u64 src(int i) const { return market_[size_t(i)].src; }
  const Book& book(int i) const { return market_[size_t(i)].book; }
  const std::string& snapshot(int i) {
    write(i, "snapshot", shown(book(i), 0), shown(book(i), 1));
    return text_;
  }
  // Changes one market and describes only what a client can see of it.
  const std::string& update(int& i) {
    i = int(rnd_.below(4) ? rnd_.below(8) * 6 % kStreams : rnd_.below(kStreams));  // A few markets do most of the talking.
    Market& m = market_[size_t(i)];
    Book& b = m.book;
    int s = int(rnd_.below(2));
    auto before = shown(b, s);
    u64 kind = rnd_.below(10);
    size_t near = size_t(rnd_.below(rnd_.below(3) ? 4 : 24));
    i64 price = b.side[s][b.side[s].size() - 1 - near].price;
    if (kind < 6) {
      b.set(s, price, size());
    } else if (kind < 8) {
      b.set(s, price, 0);
    } else {
      // Step toward the other side if there is room between the best prices.
      i64 step = b.best(s).price + (s ? -m.tick : m.tick);
      b.set(s, s ? (step > b.best(0).price ? step : price) : (step < b.best(1).price ? step : price), size());
    }
    while (b.side[s].size() < kLevels) b.set(s, b.side[s].front().price + (s ? m.tick : -m.tick), size());
    b.keep(kLevels);
    m.src++;
    b.stamp = clock_ += 1000;
    auto after = shown(b, s);
    std::vector<Level> diff;
    for (auto& l : before)
      if (std::none_of(after.begin(), after.end(), [&](auto& x) { return x.price == l.price; }) &&
          !Book::better(s, after.back().price, l.price))
        diff.push_back({l.price, 0});
    for (auto& l : after)
      if (std::find(before.begin(), before.end(), l) == before.end()) diff.push_back(l);
    write(i, "update", s ? std::vector<Level>{} : diff, s ? diff : std::vector<Level>{});
    return text_;
  }
};

void send_to(Client& c, Kind kind, int stream, u64 src, i64 sent, const std::string& text) {
  Wire w{u32(text.size()), u16(stream), kind, Kraken, sent, src, crc32(text.data(), text.size()), 0};
  w.head = head_crc(w);
  auto p = reinterpret_cast<const char*>(&w);
  c.out.insert(c.out.end(), p, p + sizeof w);
  c.out.insert(c.out.end(), text.begin(), text.end());
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv,
            {{"port", ""}, {"seed", "1"}, {"rate", "20000"}, {"count", "0"}, {"wait-clients", "2"}, {"truth", ""}, {"pad", "0"},
             {"spin", "no"}, {"cpu", "-1"}});
  stop_on_signals();
  Exchange exchange(u64(args.num("seed")), size_t(args.num("pad")));  // Real messages can be several KB.
  const bool spin = args.str("spin") == "yes";
  if (spin) own_core(int(args.num("cpu")));
  double rate = double(args.num("rate"));
  const u64 count = u64(args.num("count"));
  int door = open_link(args.str("port"), true);
  if (door < 0) fail("listen");
  fcntl(door, F_SETFL, O_NONBLOCK);
  fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);

  std::deque<Client> clients;
  auto all = [&](Client& c, int stream) {
    for (int i = stream < 0 ? 0 : stream; i < (stream < 0 ? kStreams : stream + 1); i++)
      send_to(c, Snapshot, i, exchange.src(i), 0, exchange.snapshot(i));
  };
  u64 made = 0, dropped = 0, kicked = 0;
  u64 lose = 0;
  bool running = false, ended = false;
  double due = 0;  // When the next message should leave, whether or not we manage it.
  i64 beat = 0, looked = 0;
  std::string typed;
  while (!stopping) {
    i64 now = now_ns();
    // Everything but sending is looked at once a millisecond. Asking the system
    // each time round would make this program late, and blame the engine for it.
    const bool look = now - looked > 1'000'000;
    if (look) looked = now;
    if (int fd = look ? accept(door, nullptr, nullptr) : -1; fd >= 0) {
      char name = '?';
      fcntl(fd, F_SETFL, 0);
      if (recv(fd, &name, 1, MSG_WAITALL) == 1) {
        tune(fd);
        clients.push_back({fd, name, {}, 0, 0, -1});
        all(clients.back(), -1);
        if (ended) send_to(clients.back(), End, kAll, made, 0, "");
      } else {
        close(fd);
      }
    }
    if (!running && i64(clients.size()) >= args.num("wait-clients")) running = true, due = double(now_ns());
    char in[256];
    if (ssize_t n = look ? read(0, in, sizeof in) : 0; n > 0) typed.append(in, size_t(n));
    for (size_t end; (end = typed.find('\n')) != std::string::npos; typed.erase(0, end + 1)) {
      std::istringstream line(typed.substr(0, end));
      std::string verb, who;
      line >> verb >> who;
      if (verb == "last") lose = std::stoull(who);
      if (verb == "rate") rate = std::stod(who), due = double(now);
      for (auto& c : clients) {
        if (who != std::string(1, c.name)) continue;
        if (verb == "cut") shutdown(c.fd, SHUT_RDWR);
        if (verb == "drop") line >> c.drop;
        if (verb == "damage") c.damage = 1 << 20, line >> c.damage;
      }
    }
    for (int n = 0; n < 256 && running && !ended && due <= double(now); n++) {
      int i;
      const std::string& text = exchange.update(i);
      for (auto& c : clients) {
        if (c.drop > 0 || (count && made + lose >= count)) {
          c.drop -= c.drop > 0;
          dropped++;
          continue;
        }
        send_to(c, Frame, i, exchange.src(i), i64(due), text);
        if (c.damage >= 0) {
          size_t size = sizeof(Wire) + text.size(), byte = std::min(size_t(std::exchange(c.damage, -1)), size - 1);
          c.out[c.out.size() - size + byte] ^= 1;
        }
      }
      due += 1e9 / rate;
      if (++made == count) {
        for (auto& c : clients) send_to(c, End, kAll, made, 0, "");  // Says how many there were.
        ended = true;
        if (!args.str("truth").empty()) {
          FILE* f = fopen(args.str("truth").c_str(), "w");
          if (!f) fail("write truth");
          for (int k = 0; k < kStreams; k++) {
            fprintf(f, "%d %llu", k, (unsigned long long)exchange.src(k));
            for (int s = 0; s < 2; s++)
              for (size_t l = 0; l < 25; l++) {
                auto& v = exchange.book(k).side[s][exchange.book(k).side[s].size() - 1 - l];
                fprintf(f, " %lld %lld", (long long)v.price, (long long)v.size);
              }
            fprintf(f, "\n");
          }
          fclose(f);
        }
        printf("{\"made\":%llu,\"dropped\":%llu,\"kicked\":%llu,\"late_ms\":%.1f}\n", (unsigned long long)made,
               (unsigned long long)dropped, (unsigned long long)kicked, (double(now_ns()) - due) / 1e6);
        fflush(stdout);
      }
    }
    if (now - beat > 200'000'000) {
      beat = now;
      for (auto& c : clients) send_to(c, Tick, kAll, 0, 0, "");
    }
    for (size_t k = 0; k < clients.size();) {
      Client& c = clients[k];
      u16 want;
      bool gone = false;
      if (look) {
        ssize_t n = recv(c.fd, &want, sizeof want, 0);
        if (n == sizeof want && want < kStreams) all(c, want);
        gone = n == 0 || (n < 0 && errno != EAGAIN);
      }
      while (!gone && c.sent < c.out.size()) {
        ssize_t w = send(c.fd, c.out.data() + c.sent, c.out.size() - c.sent, 0);
        if (w > 0) c.sent += size_t(w);
        else if (errno == EAGAIN) break;
        else gone = true;
      }
      if (c.sent == c.out.size()) c.out.clear(), c.sent = 0;
      // Real exchanges disconnect a client that cannot keep up. So does this one.
      if (c.out.size() - c.sent > (64u << 20)) gone = true, kicked++;
      if (c.sent > (8u << 20)) c.out.erase(c.out.begin(), c.out.begin() + long(c.sent)), c.sent = 0;
      if (gone) {
        close(c.fd);
        clients.erase(clients.begin() + long(k));
      } else {
        k++;
      }
    }
    if (!spin && (!running || ended || due > double(now) + 200'000)) usleep(100);
  }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "exchange: %s\n", e.what());
  return 1;
}
