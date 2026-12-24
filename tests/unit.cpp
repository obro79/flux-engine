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

// Real-looking books on every market in both logs, some of them broken.
void write_logs(const std::string& dir, int rounds) {
  std::mt19937_64 rnd(3);
  for (char name : {'A', 'B'}) {
    LogWriter w(dir, name, 1 << 16);
    for (int i = 0; i < rounds; i++) {
      u16 stream = u16(2 * kAssets + rnd() % kAssets);
      std::string text = R"({"data":{"timestamp":"1","microtimestamp":")" + std::to_string(i + 1) + R"(","bids":[["10.5",")" +
                         std::to_string(rnd() % 90 + 1) + R"("]],"asks":[[")" + (rnd() % 50 ? "11" : "9") + R"(","3"]]},"channel":"x"})";
      w.add(rec(text, stream, Bitstamp), text.data());
      Rec other{};
      other.kind = rnd() % 100 ? Tick : Close;
      other.stream = kAll;
      other.t = i;
      if (!(rnd() % 10)) w.add(other, nullptr);
    }
  }
}

// However the work is split, the answers are the ones a single reader gives.
int split_is_the_same() {
  for (size_t n = 1; n <= kAssets; n++) {
    u32 seen = 0;
    for (u32 mine : split(n)) {
      CHECK(mine && !(seen & mine));
      seen |= mine;
    }
    CHECK(seen == kEveryAsset);
  }
  Dir d;
  write_logs(d.path, 5000);
  auto whole = std::make_unique<State>(), half = std::make_unique<State>();
  std::array<checkpoint::Where, 2> middle{};
  Rec r;
  const char* p;
  for (size_t s = 0; s < 2; s++) {
    LogReader log(d.path, char('A' + s));
    while (log.next(r, p)) {
      whole->apply(int(s), r, p);
      if (r.seq <= 2000) half->apply(int(s), r, p), middle[s] = {log.index(), log.offset()};
    }
  }
  checkpoint::save(d.path + "/checkpoint", *half, middle);
  for (size_t per_log : {1, 2, 5})
    for (bool restored : {false, true}) {
      auto state = std::make_unique<State>();
      std::array<checkpoint::Where, 2> where{};
      if (restored) CHECK(checkpoint::load(d.path + "/checkpoint", *state, where));
      rebuild(d.path, *state, where, per_log);
      for (size_t s = 0; s < 2; s++) {
        CHECK(state->side[s].seq == whole->side[s].seq && state->side[s].last == whole->side[s].last);
        CHECK(state->side[s].bad == whole->side[s].bad && state->side[s].bad > 0);
        CHECK(state->side[s].updates == whole->side[s].updates);
      }
      for (int asset = 0; asset < kAssets; asset++) CHECK(state->quote(asset) == whole->quote(asset));
      LogReader next(d.path, 'A', where[0].index, where[0].offset, state->side[0].seq);
      CHECK(!next.next(r, p));
    }
  return 0;
}

// A worker steps over another's payload without checking it, so the damage must
// stop its owner, and a rebuild, whoever else gets past it.
int damage_stops_its_owner() {
  Dir d;
  write_logs(d.path, 200);
  auto path = log_path(d.path, 'A', 1), s = slurp(path);
  size_t at = 0;
  Rec r;
  for (int i = 0; i < 50 || r.stream == kAll; i++, at += record_size(r.len)) memcpy(&r, s.data() + at, sizeof r);
  at -= record_size(r.len);
  s[at + sizeof r + 20] ^= 1;
  write_file(path, s);
  auto damaged = [&](auto&& f) {
    try {
      f();
    } catch (const std::runtime_error&) {
      return true;
    }
    return false;
  };
  u32 owner = 1u << (r.stream % kAssets);
  auto read = [&](u32 mine) {
    LogReader log(d.path, 'A');
    Rec x;
    const char* p;
    while (log.next(x, p, mine)) {
      if (!p != (x.stream < kStreams && !(mine >> (x.stream % kAssets) & 1))) throw std::logic_error("wrong payload given out");
    }
  };
  CHECK(damaged([&] { read(owner); }) && !damaged([&] { read(kEveryAsset & ~owner); }));
  for (size_t per_log : {1, 4}) {
    State state;
    std::array<checkpoint::Where, 2> where{};
    CHECK(damaged([&] { rebuild(d.path, state, where, per_log); }));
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
           {"saved state", saved_state}, {"split is the same", split_is_the_same},
           {"damage stops its owner", damage_stops_its_owner}, {"delays", delays}}) {
    int r = test();
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    bad += r;
  }
  return bad != 0;
}
