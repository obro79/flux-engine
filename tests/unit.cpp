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

// Every record left is perfect, but one is gone. Only the numbers can show it.
int holes_are_noticed() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 0; i < 5; i++) w.add(rec("payload"), "payload");
  }
  auto path = log_path(d.path, 'A', 1);
  auto s = slurp(path);
  s.erase(2 * record_size(7), record_size(7));
  write_file(path, s);
  try {
    read_all(d.path);
  } catch (const std::runtime_error&) {
    return 0;
  }
  fprintf(stderr, "a missing record went unnoticed\n");
  return 1;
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

Result feed(Book& b, u8 v, const std::string& text) { return apply(b, rec(text, u16(v * kAssets), v), text.data()); }
std::string coinbase(int n, const char* type = "update") {
  return R"({"channel":"l2_data","timestamp":"2026-12-23T21:46:03.1Z","sequence_num":)" + std::to_string(n) + R"(,"events":[{"type":")" + type +
         R"(","product_id":"BTC-USD","updates":[{"side":"bid","event_time":"","price_level":"1","new_quantity":"1"},{"side":"offer","event_time":"","price_level":"2","new_quantity":"1"}]}]})";
}
std::string bitstamp(int micros, const char* bid) {
  return R"({"data":{"timestamp":"1","microtimestamp":")" + std::to_string(micros) + R"(","bids":[[")" + bid + R"(","1"]],"asks":[["9","1"]]},"channel":"order_book_btcusd","event":"data"})";
}

// The fake exchange only speaks Kraken, so the other three rules for noticing a
// lost, repeated or late message are checked here.
int lost_messages_are_noticed() {
  Book b;
  CHECK(feed(b, Coinbase, coinbase(0, "snapshot")) == Result::Updated && feed(b, Coinbase, coinbase(1)) == Result::Updated);
  CHECK(feed(b, Coinbase, coinbase(3)) == Result::Bad && !b.valid);
  b = {};
  feed(b, Coinbase, coinbase(0, "snapshot"));
  CHECK(feed(b, Coinbase, coinbase(0)) == Result::Bad && !b.valid);  // The same number twice.

  const char *hello = R"({"event":"subscribed","channel":"book","chanId":7,"symbol":"tBTCUSD"})", *snap = "[7,[[1,1,1],[2,1,-1]],1]";
  for (auto text : {"[7,[1,2,1],3]", "[7,[1,2,1],1]", "[7,\"hb\",3]"}) {
    b = {};
    feed(b, Bitfinex, hello);
    CHECK(feed(b, Bitfinex, snap) == Result::Updated && feed(b, Bitfinex, text) == Result::Bad && !b.valid);
  }
  b = {};
  CHECK(feed(b, Bitstamp, bitstamp(5, "3")) == Result::Updated && feed(b, Bitstamp, bitstamp(4, "2")) == Result::Ignored);
  CHECK(b.best(0).price == 3 * kOne);
  CHECK(feed(b, Bitstamp, bitstamp(6, "9")) == Result::Bad && !b.valid);  // Bid meets ask.

  b = {};  // Kraken: right numbers, wrong checksum.
  std::string kraken = R"({"channel":"book","type":"snapshot","data":[{"symbol":"BTC/USD","bids":[{"price":1.0,"qty":1.00000000}],"asks":[{"price":2.0,"qty":1.00000000}],"checksum":)";
  std::string end = R"(,"timestamp":"2026-12-23T21:46:04.2Z"}]})", sum = std::to_string(crc32("2010000000010100000000", 22));
  CHECK(feed(b, Kraken, kraken + sum + end) == Result::Updated && b.valid);
  CHECK(feed(b, Kraken, kraken + "1" + end) == Result::Bad && !b.valid);
  return 0;
}

// Which copy each venue is priced from, one rule at a time.
int the_right_copy_is_used() {
  auto s = std::make_unique<State>();
  constexpr i64 second = 1'000'000'000;
  auto book = [&](size_t copy, u8 v, i64 stamp) {
    Book& b = s->side[copy].book[size_t(v * kAssets)];
    b.valid = true, b.stamp = stamp, b.heard = 0;
    b.side[0] = {{1, 1}}, b.side[1] = {{2, 1}};
  };
  for (u8 v = 0; v < kVenues; v++) book(0, v, 5), book(1, v, v == Bitfinex ? 5 : 6);
  CHECK(s->pick(0) == 1 && s->pick(12) == 1);  // The newer copy.
  s->side[1].book[0].valid = false;
  CHECK(s->pick(0) == 0);  // Newer once, but broken now, with its old levels still there.
  s->side[0].last = 3 * second;
  CHECK(s->pick(12) == 0 && s->pick(0) == 0);  // Copy B stopped three seconds ago.
  s->side[0].book[0].valid = false;
  CHECK(s->pick(0) == 2 && s->quote(0).from[0] == 2 && s->quote(0).venues == 3);
  // Bitfinex sends no time. A copy that went quiet must lose to one that did not.
  s->side[1].last = 3 * second, s->side[1].book[36].heard = 3 * second;
  CHECK(s->pick(36) == 1);
  // One venue frozen on both copies while the others tick.
  s->side[0].last = s->side[1].last = 40 * second;
  for (size_t i = 0; i < 48; i += 12) s->side[0].book[i].heard = i == 24 ? 0 : 40 * second;
  s->side[1].book[24].heard = second;
  CHECK(s->pick(24) == 2 && s->pick(12) != 2);
  // Kraken's checksum covers ten levels, so an order may not reach the eleventh.
  Book& k = s->side[0].book[12];
  k.stamp = 9;
  k.side[1].clear();
  for (i64 p = 25; p > 0; p--) k.side[1].push_back({p + 1, 1});
  std::array<const Book*, kVenues> only{nullptr, &k};
  i64 cost, filled;
  State::route(only, 1, 100, cost, filled);
  CHECK(filled == 10);
  return 0;
}

// A writer going flat out must never let a reader see half of one answer.
int no_half_written_answers() {
  struct Wide {
    std::array<u64, 64> w;
  };
  auto slot = std::make_unique<Slot<Wide>>();
  std::atomic<bool> stop = false;
  auto writer = std::async(std::launch::async, [&] {
    Wide v;
    for (u64 n = 1; !stop; n++) v.w.fill(n), slot->write(v);
  });
  u64 mixed = 0, seen = 0;
  for (int i = 0; i < 2'000'000; i++) {
    Wide v;
    if (!slot->read(v)) continue;
    seen++;
    for (u64 w : v.w) mixed += w != v.w[0];
  }
  stop = true;
  writer.get();
  CHECK(seen > 1000 && mixed == 0);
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
  Book& all_set = s->side[0].book[40];  // Broken, but still holding levels: it must not come back usable.
  all_set.next = 2, all_set.stamp = 3, all_set.heard = 4, all_set.channel = 5, all_set.src = 6, all_set.pdec = 7, all_set.qdec = 8;
  all_set.side[0] = {{1, 2}}, all_set.side[1] = {{3, 4}};
  s->side[0].bad = 9, s->side[0].updates = 10, s->side[0].last = 11, s->side[0].ended = true;
  std::array<checkpoint::Where, 2> w{{{1, 2}, {3, 4}}}, v{};
  auto path = d.path + "/c";
  checkpoint::save(path, *s, w);
  CHECK(checkpoint::load(path, *t, v) && t->side[1].seq == 77 && v[1].offset == 4);
  CHECK(t->side[1].book[5].side[0] == s->side[1].book[5].side[0] && t->quote(5) == s->quote(5));
  const Book& back = t->side[0].book[40];
  CHECK(!back.valid && back.next == 2 && back.stamp == 3 && back.heard == 4 && back.channel == 5 && back.src == 6 && back.pdec == 7 && back.qdec == 8);
  const Side& other = t->side[0];
  CHECK(other.bad == 9 && other.updates == 10 && other.last == 11 && other.ended && v[0].index == 1 && v[0].offset == 2 && v[1].index == 3);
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
           {"published checksum", published_checksum}, {"killed mid write", killed_mid_write}, {"damage is kept", damage_is_kept}, {"holes are noticed", holes_are_noticed},
           {"restart every record", restart_every_record},
           {"one writer only", one_writer_only}, {"files roll over", files_roll_over},
           {"book against map", book_against_map}, {"damaged messages", damaged_messages}, {"numbers", numbers},
           {"lost messages are noticed", lost_messages_are_noticed}, {"the right copy is used", the_right_copy_is_used},
           {"no half written answers", no_half_written_answers},
           {"saved state", saved_state}, {"delays", delays}}) {
    int r = test();
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    bad += r;
  }
  return bad != 0;
}
