// Small tests with no processes: torn files, damaged messages, saved state.
#include <map>
#include <random>

#include "shared.hpp"
using namespace flux;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)

namespace {
struct Dir {
  std::string path;
  Dir() {
    char t[] = "/tmp/flux-unit-XXXXXX";
    path = mkdtemp(t);
  }
  ~Dir() { std::filesystem::remove_all(path); }
};
Rec rec(const std::string& text, u16 stream = 12, u8 fmt = Kraken) {
  Rec r{};
  r.len = u32(text.size());
  r.stream = stream;
  r.kind = Frame;
  r.fmt = fmt;
  return r;
}
std::string slurp(const std::string& path) {
  std::string s;
  FILE* f = fopen(path.c_str(), "rb");
  char b[4096];
  for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
  fclose(f);
  return s;
}

// Kraken's published example, so the checksum rule is checked against its author.
int published_checksum() {
  CHECK(crc32("123456789", 9) == 0xCBF43926);
  Book b;
  b.pdec = 1, b.qdec = 8;
  const std::array<std::array<i64, 2>, 10> asks{{{452852, 100000}, {452864, 154571953}, {452866, 154571109}, {452896, 154560911}, {452902, 15890660}, {452918, 154553491}, {452947, 4454749}, {452961, 35380000}, {452975, 9945542}, {452995, 18772827}}};
  const std::array<std::array<i64, 2>, 10> bids{{{452835, 10000000}, {452834, 154582015}, {452821, 10000000}, {452810, 10000000}, {452803, 154592586}, {452790, 7990000}, {452776, 3310103}, {452775, 30000000}, {452773, 154602737}, {452766, 15445238}}};
  for (auto [p, q] : asks) b.set(1, p * 10'000'000, q);
  for (auto [p, q] : bids) b.set(0, p * 10'000'000, q);
  CHECK(kraken_checksum(b) == 3310070434u);
  return 0;
}

void write_file(const std::string& path, const std::string& s) {
  FILE* f = fopen(path.c_str(), "wb");
  fwrite(s.data(), 1, s.size(), f);
  fclose(f);
}
size_t read_all(const std::string& dir, std::string* last = nullptr) {
  LogReader r(dir, 'A');
  Rec x;
  const char* p;
  size_t n = 0;
  while (r.next(x, p)) {
    n++;
    if (last) last->assign(p, x.len);
  }
  return n;
}

// Stop the writer after every possible byte. Its first eight bytes go last, so a
// stop anywhere inside a record leaves zero there. Recovery keeps every
// finished record, wipes the rest, and carries on with the next number.
int killed_mid_write() {
  Dir d;
  std::vector<std::string> texts{"one", "", "three three three", "4444444444444"};
  {
    LogWriter w(d.path, 'A', 4096);
    for (auto& t : texts) w.add(rec(t), t.data());
  }
  auto path = log_path(d.path, 'A', 1), whole = slurp(path);
  size_t start = 0;
  for (size_t kept = 0; kept < texts.size(); kept++) {
    size_t size = record_size(u32(texts[kept].size()));
    for (size_t written = 0; written < size; written += 3) {
      std::string s = whole.substr(0, start) + std::string(8, 0) + whole.substr(start + 8, written);
      s.resize(whole.size());
      std::filesystem::remove(log_path(d.path, 'A', 2));
      write_file(path, s);
      CHECK(read_all(d.path) == kept);
      LogWriter w(d.path, 'A', 4096);
      CHECK(w.seq() == kept && w.damage().empty());
      w.add(rec("x"), "x");  // Shorter than what it replaces: old bytes must not show through.
      std::string last;
      CHECK(read_all(d.path, &last) == kept + 1 && last == "x");
    }
    start += size;
  }
  return 0;
}

// A finished record with wrong contents is damage, not a crash. It is cut, and
// the evidence is kept.
int damage_is_kept() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 0; i < 5; i++) w.add(rec("payload"), "payload");
  }
  auto path = log_path(d.path, 'A', 1);
  auto s = slurp(path);
  s[2 * record_size(7) + sizeof(Rec) + 2] ^= 1;
  write_file(path, s);
  {
    LogReader r(d.path, 'A');
    Rec x;
    const char* p;
    CHECK(r.next(x, p) && r.next(x, p));
    bool threw = false;
    try {
      r.next(x, p);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    CHECK(threw);
  }
  LogWriter w(d.path, 'A', 4096);
  CHECK(w.seq() == 2 && slurp(w.damage()) == s);
  w.add(rec("again"), "again");
  CHECK(read_all(d.path) == 3);
  return 0;
}

// A crash at every point around a change of file, including just after it.
int restart_every_record() {
  Dir d;
  std::string text(200, 'y');
  for (u64 i = 1; i <= 200; i++) {
    LogWriter w(d.path, 'A', 1024);
    CHECK(w.seq() == i - 1);
    w.add(rec(text), text.data());
  }
  CHECK(read_all(d.path) == 200);
  std::string huge(20000, 'z');  // Far bigger than a whole file.
  LogWriter w(d.path, 'A', 1024);
  w.add(rec(huge), huge.data());
  w.add(rec(text), text.data());
  std::string last;
  CHECK(read_all(d.path, &last) == 202 && last == text);
  return 0;
}

int one_writer_only() {
  Dir d;
  LogWriter w(d.path, 'A', 1 << 20);
  try {
    LogWriter again(d.path, 'A', 1 << 20);
  } catch (const std::exception&) {
    return 0;
  }
  fprintf(stderr, "two writers opened one log\n");
  return 1;
}

int files_roll_over() {
  Dir d;
  LogWriter w(d.path, 'A', 4096);
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  std::string text(300, 'x');
  for (u64 i = 1; i <= 500; i++) {
    w.add(rec(text), text.data());
    CHECK(r.next(x, p) && x.seq == i && std::string(p, x.len) == text);
    CHECK(!r.next(x, p));
  }
  CHECK(r.index() > 30);
  return 0;
}

// The book against a sorted map, through random changes.
int book_against_map() {
  std::mt19937_64 rnd(1);
  Book b;
  std::map<i64, i64> truth[2];
  for (int i = 0; i < 200000; i++) {
    int s = int(rnd() % 2);
    i64 p = 1 + i64(rnd() % 300), q = rnd() % 3 ? i64(rnd() % 1000) + 1 : 0;
    b.set(s, p, q);
    if (q) truth[s][p] = q;
    else truth[s].erase(p);
    if (i % 100) continue;
    for (int k = 0; k < 2; k++) {
      std::vector<Level> want;
      for (auto [price, size] : truth[k]) want.push_back({price, size});
      if (k) std::reverse(want.begin(), want.end());
      CHECK(b.side[k] == want);
    }
  }
  return 0;
}

// Break real-looking messages at random. Built with address and undefined
// behaviour checks, this is where a parser that reads too far gets caught.
int damaged_messages() {
  std::mt19937_64 rnd(2);
  const std::array<std::vector<std::string>, kVenues> good{{
      {R"({"channel":"l2_data","timestamp":"2026-12-23T21:46:03.56781646Z","sequence_num":0,"events":[{"type":"snapshot","product_id":"BTC-USD","updates":[{"side":"bid","event_time":"2026-12-23T21:46:03.505195Z","price_level":"46849.86","new_quantity":"0.00021703"},{"side":"offer","event_time":"2026-12-23T21:46:03.505195Z","price_level":"46850.01","new_quantity":"0.5"}]}]})",
       R"({"channel":"l2_data","timestamp":"2026-12-23T21:46:03.596838118Z","sequence_num":1,"events":[{"type":"update","product_id":"BTC-USD","updates":[{"side":"bid","event_time":"2026-12-23T21:46:03.533961Z","price_level":"46849.87","new_quantity":"1"}]}]})"},
      {R"({"channel":"book","type":"snapshot","data":[{"symbol":"BTC/USD","bids":[{"price":45283.5,"qty":0.10000000}],"asks":[{"price":45285.2,"qty":0.00100000}],"checksum":1,"timestamp":"2026-12-23T21:46:04.207179Z"}]})"},
      {R"({"data":{"timestamp":"1798062364","microtimestamp":"1798062364172720","bids":[["46846.04","0.27470786"]],"asks":[["46847.00","0.1"]]},"channel":"order_book_btcusd","event":"data"})"},
      {R"({"event":"subscribed","channel":"book","chanId":887212,"symbol":"tBTCUSD","prec":"P0","freq":"F0","len":"25","pair":"BTCUSD"})",
       "[887212,[[46924,2,0.01385034],[46976,1,-0.384112]],1]", "[887212,[46925,1,1e-05],2]", "[887212,\"hb\",3]"},
  }};
  u64 applied = 0;
  for (int round = 0; round < 300000; round++) {
    u8 v = u8(rnd() % kVenues);
    Book b;
    for (auto text : good[v]) {
      for (u64 n = rnd() % 3; n--;) {
        size_t at = rnd() % (text.size() + 1);
        switch (rnd() % 4) {
          case 0: text.resize(at); break;
          case 1: if (at < text.size()) text[at] = char(rnd()); break;
          case 2: text.insert(at, 1, "0123456789.,-\"[]{}e"[rnd() % 19]); break;
          default: text.erase(at, 1 + rnd() % 4);
        }
        if (text.empty()) break;
      }
      // Copied to the exact size, so one byte too far is an error.
      std::vector<char> exact(text.begin(), text.end());
      applied += apply(b, rec(text, u16(v * kAssets), v), exact.data()) == Result::Updated;
      if (b.valid) CHECK(b.sane());
    }
  }
  CHECK(applied > 100000);
  return 0;
}

int numbers() {
  auto parse = [](std::string_view s) { return Cursor(s.data(), s.size()).decimal(); };
  CHECK(parse("46849.86") == 4684986000000);
  CHECK(parse("1e-05") == 1000 && parse("1.5E+3") == 150000000000 && parse("0.0000000100") == 1);
  CHECK(parse("-0.6") == -60000000);
  for (auto bad : {"", ".", "5.", "abc", "0.000000001", "99999999999999999999", "1e30"}) {
    bool threw = false;
    try {
      parse(bad);
    } catch (const Malformed&) {
      threw = true;
    }
    CHECK(threw);
  }
  std::string_view t = "2026-12-23T21:46:04.246031Z";
  CHECK(Cursor(t.data(), t.size()).time() == 1798062364246031000);
  return 0;
}

// What reading a number gives: the value, its places, and where it stopped.
struct Read {
  bool ok = true;
  i64 value = 0;
  int places = -1;
  size_t used = 0;
  bool operator==(const Read&) const = default;
};
template <class F>
Read reading(const std::vector<char>& text, F f) {
  Cursor c(text.data(), text.size());
  Read r;
  try {
    r.value = f(c, &r.places);
    r.used = size_t(c.here() - text.data());
  } catch (const Malformed&) {
    r = Read{.ok = false};
  }
  return r;
}

// The quick number reader must agree with the careful one on anything at all.
int quick_numbers() {
  std::mt19937_64 rnd(3);
  int fine = 0;
  for (int round = 0; round < 1000000; round++) {
    std::string s = rnd() % 4 ? "" : "-";
    auto digits = [&](u64 n) {
      while (n--) s += char('0' + (rnd() % 3 ? rnd() % 10 : 0));
    };
    digits(rnd() % 10);
    if (rnd() % 4) s += '.', digits(rnd() % 11);
    if (rnd() % 8 == 0) s += rnd() % 2 ? "e-0" : "E+", digits(rnd() % 2);
    for (u64 n = rnd() % 14; n--;) s += "\"],}{0.9e- "[rnd() % 11];
    if (rnd() % 4 == 0 && !s.empty()) s[rnd() % s.size()] = char(rnd());
    std::vector<char> exact(s.begin(), s.end());
    Read quick = reading(exact, [](Cursor& c, int* places) { return c.decimal(places); });
    Read careful = reading(exact, [](Cursor& c, int* places) { return c.careful_decimal(places); });
    if (quick != careful) fprintf(stderr, "read differently: %s\n", s.c_str());
    CHECK(quick == careful);
    fine += quick.ok;
  }
  CHECK(fine > 300000 && fine < 950000);
  return 0;
}

// The CRC a bit at a time, from its definition.
int quick_crc() {
  std::mt19937_64 rnd(4);
  auto plain = [](const std::vector<char>& v) {
    u32 c = ~0u;
    for (char x : v) {
      c ^= u8(x);
      for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return ~c;
  };
  for (size_t n = 0; n < 2000; n++) {
    std::vector<char> v(n);
    for (char& x : v) x = char(rnd());
    size_t cut = rnd() % (n + 1);
    CHECK(crc32(v.data(), n) == plain(v));
    CHECK(crc32(v.data() + cut, n - cut, crc32(v.data(), cut)) == plain(v));
  }
  return 0;
}

// Kept digits against writing every level out again, while levels come and go
// and the number of places changes under them.
int kept_digits() {
  std::mt19937_64 rnd(5);
  Book b;
  for (int i = 0; i < 100000; i++) {
    if (i % 2500 == 0) b.side[0].clear(), b.side[1].clear(), b.pdec = int(rnd() % 9), b.qdec = int(rnd() % 9);
    if (i % 2500 == 1250) b.qdec = std::min(8, b.qdec + 1);  // The same levels, sizes written with one more place.
    int s = int(rnd() % 2);
    i64 far = rnd() % 8 ? 40 : 2000;  // Sometimes far enough apart to share a place.
    i64 tick = 5000 + (s ? 1 : -1) * i64(rnd() % u64(far)) + s, size = rnd() % 3 ? i64(rnd() >> (4 + rnd() % 58)) : 0;
    b.set(s, tick * kPow[size_t(kDecimals - b.pdec)], size - size % kPow[size_t(kDecimals - b.qdec)]);
    std::string text;
    for (int k : {1, 0})
      for (size_t n = 0; n < 10 && n < b.side[k].size(); n++) {
        const Level& l = b.side[k][b.side[k].size() - 1 - n];
        text += std::to_string(l.price / kPow[size_t(kDecimals - b.pdec)]) + std::to_string(l.size / kPow[size_t(kDecimals - b.qdec)]);
      }
    CHECK(kraken_checksum(b) == crc32(text.data(), text.size()));
  }
  return 0;
}

// Bitstamp's rows are reused from the message before. A book that has seen every
// earlier message must end up exactly like one that has seen only this one,
// whatever is dropped, added, resized, shuffled or damaged on the way. An
// undamaged message must also give what a sorted map of its rows gives.
int reused_rows() {
  std::mt19937_64 rnd(6);
  int updated = 0, bad = 0;
  for (int run = 0; run < 3000; run++) {
    Book warm;
    std::vector<std::string> rows[2];
    auto row = [&](int s) {
      auto cents = std::to_string(10 + rnd() % 90);
      return "[\"" + std::to_string(s ? 500 + rnd() % 60 : 440 + rnd() % 60) + "." + cents + "\",\"" + (rnd() % 30 ? std::to_string(rnd() % 20) + ".5" : "0") + "\"]";
    };
    for (int message = 1; message <= 40; message++) {
      std::vector<Level> want[2];
      bool twice = false;
      std::string text = R"({"data":{"timestamp":"1","microtimestamp":")" + std::to_string(message) + "\"";
      for (int s = 0; s < 2; s++) {
        auto& v = rows[s];
        while (v.size() < 30) v.push_back(row(s));
        for (u64 n = rnd() % 4; n--;) {
          size_t i = rnd() % v.size();
          switch (rnd() % 3) {
            case 0: v.erase(v.begin() + long(i)); break;
            case 1: v.insert(v.begin() + long(i), row(s)); break;
            default: v[i] = row(s);
          }
        }
        // Usually best first, as the exchange sends them.
        if (rnd() % 8) std::sort(v.begin(), v.end(), [&](auto& a, auto& b) { return s ? a < b : a > b; });
        // Two rows with one price are an error, so mostly leave one out.
        if (rnd() % 16) {
          std::map<std::string, int> price;
          std::erase_if(v, [&](auto& x) { return price[x.substr(0, 9)]++ > 0; });
        }
        std::map<i64, i64> truth;
        for (auto& x : v) {
          i64 size = i64(std::stod(x.substr(11)) * 10 + .5) * (kOne / 10);
          if (size) twice |= !truth.emplace(i64(std::stod(x.substr(2)) * 100 + .5) * (kOne / 100), size).second;
        }
        for (auto [price, size] : truth) want[s].push_back({price, size});
        if (s) std::reverse(want[s].begin(), want[s].end());
        want[s].erase(want[s].begin(), want[s].end() - long(std::min<size_t>(25, want[s].size())));
        text += s ? ",\"asks\":[" : ",\"bids\":[";
        for (size_t i = 0; i < v.size(); i++) text += (i ? "," : "") + v[i];
        text += "]";
      }
      text += "}}";
      const std::string whole = text;
      // A list closed too early, just after a comma, must never pass as a short one.
      std::string cut = text;
      size_t comma = 0;
      for (u64 n = 1 + rnd() % 40; n--;) comma = cut.find("],[", comma + 1);
      if (comma != std::string::npos) {
        cut.insert(comma + 2, "]");
        Book copy = warm;
        CHECK(apply(copy, rec(cut, 24, Bitstamp), cut.data()) != Result::Updated);
      }
      if (rnd() % 8 == 0) text.erase(40 + rnd() % (text.size() - 40), 1);
      if (rnd() % 8 == 0) text[40 + rnd() % (text.size() - 40)] = "0123456789.,\"[]"[rnd() % 15];
      std::vector<char> exact(text.begin(), text.end());
      Book fresh;
      fresh.stamp = warm.stamp;
      Result a = apply(warm, rec(text, 24, Bitstamp), exact.data()), b = apply(fresh, rec(text, 24, Bitstamp), exact.data());
      CHECK(a == b && warm.stamp == fresh.stamp);
      if (a == Result::Ignored) continue;  // Too old to use, so both are as they were.
      CHECK(warm.valid == fresh.valid);
      if (text == whole) CHECK(twice ? a == Result::Bad : warm.side[0] == want[0] && warm.side[1] == want[1]);
      if (a == Result::Updated) CHECK(warm.side[0] == fresh.side[0] && warm.side[1] == fresh.side[1]);
      updated += a == Result::Updated;
      bad += a == Result::Bad;
    }
  }
  CHECK(updated > 50000 && bad > 10000);
  return 0;
}

int saved_state() {
  Dir d;
  auto s = std::make_unique<State>(), t = std::make_unique<State>();
  s->side[1].seq = 77;
  s->side[1].book[5].valid = true;
  s->side[1].book[5].side[0] = {{1, 2}, {3, 4}};
  s->side[1].book[5].side[1] = {{9, 9}};
  std::array<checkpoint::Where, 2> w{{{1, 2}, {3, 4}}}, v{};
  auto path = d.path + "/c";
  checkpoint::save(path, *s, w);
  CHECK(checkpoint::load(path, *t, v) && t->side[1].seq == 77 && v[1].offset == 4);
  CHECK(t->side[1].book[5].side[0] == s->side[1].book[5].side[0] && t->quote(5) == s->quote(5));
  auto all = slurp(path);
  for (size_t at = 0; at < all.size(); at += 13) {  // Any damage means start from the log instead.
    auto broken = all;
    broken[at] ^= 4;
    FILE* f = fopen(path.c_str(), "wb");
    fwrite(broken.data(), 1, broken.size(), f);
    fclose(f);
    CHECK(!checkpoint::load(path, *t, v));
  }
  return 0;
}

int delays() {
  Histogram h;
  for (i64 i = 1; i <= 100000; i++) h.add(i);
  CHECK(std::abs(h.at(.5) - 50000) < 2000 && std::abs(h.at(.999) - 99900) < 4000 && h.at(1) == 100000);
  return 0;
}
}  // namespace

int main() {
  int bad = 0;
  for (auto [name, test] : std::initializer_list<std::pair<const char*, int (*)()>>{
           {"published checksum", published_checksum}, {"killed mid write", killed_mid_write}, {"damage is kept", damage_is_kept},
           {"restart every record", restart_every_record},
           {"one writer only", one_writer_only}, {"files roll over", files_roll_over},
           {"book against map", book_against_map}, {"damaged messages", damaged_messages}, {"numbers", numbers},
           {"quick numbers", quick_numbers}, {"quick crc", quick_crc}, {"kept digits", kept_digits}, {"reused rows", reused_rows},
           {"saved state", saved_state}, {"delays", delays}}) {
    int r = test();
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    bad += r;
  }
  return bad != 0;
}
