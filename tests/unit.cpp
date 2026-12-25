// Small tests with no processes: torn files, damaged messages, saved state.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <thread>

// Saving a mapped file goes through here, so a test can have a slow or a broken disk.
std::atomic<int> disk{0};  // 1: it takes until this changes. 2: it fails.
inline int test_msync(void* p, size_t n, int how) {
  while (disk == 1) usleep(100);
  return disk == 2 ? (errno = EIO, -1) : msync(p, n, how);
}
// And opening one through here, so a test can do something just before.
std::function<void(const std::string&)> before_open;
template <class... Mode>
int test_open(const char* path, int how, Mode... mode) {
  if (before_open) before_open(path);
  return open(path, how, mode...);
}
#define msync test_msync
#define open test_open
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
  bool told = false;
  try {
    read_all(d.path);
  } catch (const std::runtime_error&) {
    told = true;
  }
  CHECK(told);
  LogWriter w(d.path, 'A', 4096);  // The recorder cuts there, and so uses no number twice.
  CHECK(w.seq() == 2 && !w.damage().empty());
  return 0;
}

// A reader maps the next file early. A repair then deletes it, as every start of
// a recorder does, and makes a new one. The reader must follow the new one.
int reader_survives_a_repair() {
  Dir d;
  std::string text(200, 'y');
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  {
    LogWriter w(d.path, 'A', 4096);
    w.sync(true);  // Nothing written yet. Must do no harm.
    for (int i = 0; i < 5; i++) w.add(rec(text), text.data());
    w.sync();
    w.sync(true);
  }  // Closing waits for the files being prepared, so file 2 now exists.
  while (r.next(x, p)) {
  }
  CHECK(x.seq == 5);
  auto path = log_path(d.path, 'A', 1);
  auto s = slurp(path);
  s[4 * record_size(200) + sizeof(Rec) + 2] ^= 1;
  FILE* f = fopen(path.c_str(), "r+b");  // Change it in place, as a bad disk would.
  fwrite(s.data(), 1, s.size(), f);
  fclose(f);
  LogWriter w(d.path, 'A', 4096);
  CHECK(w.seq() == 4 && !w.damage().empty() && std::filesystem::exists(log_path(d.path, 'A', 1) + ".damaged"));
  for (int i = 5; i <= 100; i++) w.add(rec(text), text.data());
  // It looks for a repair ten times a second, once it has nothing to read.
  for (i64 until = now_ns() + 5'000'000'000; r.seq() < 100 && now_ns() < until;) r.next(x, p);
  CHECK(x.seq == 100 && r.place().file > 5);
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
  CHECK(r.place().file > 30);
  return 0;
}

// Making a file waits for the disk. A program that never asks for the next one to be
// made, as the exchange does not, must still find it ready.
int files_are_ready_unasked() {
  Dir d;
  LogWriter w(d.path, 'A', 4096);
  std::string text(300, 'x');
  for (int i = 0; i < 200; i++) {
    w.add(rec(text), text.data());
    if (i < 30) continue;  // It takes two files to see that nobody asks.
    const u64 last = log_files(d.path, 'A').back();
    for (int wait = 0; log_files(d.path, 'A').back() == last && map_log(log_path(d.path, 'A', last)).word(0); wait++) {
      CHECK(wait < 5000);  // No file to spare, and none is on its way.
      usleep(1000);
    }
  }
  return 0;
}

// A run under sudo leaves files that we can read but not write. They are not damaged.
int a_file_of_somebody_else() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 0; i < 200; i++) w.add(rec("x"), "x");
  }
  chmod(log_path(d.path, 'A', last_in_use(d.path, 'A')).c_str(), 0444);
  try {
    LogWriter w(d.path, 'A', 4096);
    CHECK(w.seq() == 200);  // Only root gets here.
  } catch (const std::runtime_error&) {
  }
  CHECK(!std::filesystem::exists(log_path(d.path, 'A', 1) + ".damaged"));
  return 0;
}

// Whoever waits for the disk has to hear that something was not saved, also if a later try works.
int a_failed_save_is_told() {
  Dir d;
  LogWriter w(d.path, 'A', 4096);
  w.add(rec("x"), "x");
  w.sync(true);
  bool told = false;
  disk = 2;
  w.add(rec("y"), "y");
  w.sync();        // This one fails later, and nobody asks.
  usleep(50'000);
  disk = 0;        // The next one works, but proves nothing about the last.
  try {
    w.sync(true);
  } catch (const std::runtime_error&) {
    told = true;
  }
  CHECK(told);
  return 0;
}

// A power cut took the last page of one file and the first page of the next.
int the_end_is_checked_across_files() {
  Dir d;
  const std::string text(4096 - sizeof(Rec), 'x');  // A page each. The mark takes the last one of a file.
  {
    LogWriter w(d.path, 'A', 16384);
    for (int i = 0; i < 6; i++) w.add(rec(text), text.data());
  }
  for (auto [file, page] : {std::pair{1, 2}, {1, 3}, {2, 0}}) {
    auto path = log_path(d.path, 'A', u64(file));
    write_file(path, slurp(path).replace(size_t(page) * 4096, 4096, 4096, 0));
  }
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  while (r.next(x, p)) {
  }
  CHECK(r.seq() == 2);
  bool told = false;
  try {
    r.check_end();
  } catch (const std::runtime_error&) {
    told = true;
  }
  CHECK(told);
  return 0;
}

// A recorder that starts takes the spare files away and makes them again. If that happens
// while a reader asks whether the log is whole, it still is.
int spare_files_come_and_go() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 4096);  // Gone before the rest, because it makes spare files too.
    w.add(rec("one"), "one");
  }
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  CHECK(r.next(x, p) && !r.next(x, p));
  const auto spare = log_path(d.path, 'A', 2);
  write_file(spare, std::string(4096, 0));
  int opened = 0;
  before_open = [&](const std::string& path) {
    if (path != spare) return;
    if (++opened == 1) std::filesystem::remove(spare);
    if (opened == 2) write_file(spare, std::string(4096, 0));
  };
  try {
    r.check_end();
  } catch (...) {
    before_open = nullptr;
    throw;
  }
  before_open = nullptr;
  CHECK(opened == 2);
  return 0;
}

// A reader is about to open the next file when a repair cuts the one it is in.
int a_repair_while_a_reader_changes_file() {
  Dir d;
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  const std::string text(952, 'x');  // Four records to a file.
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 0; i < 5; i++) w.add(rec(text), text.data());
  }
  while (r.seq() < 4 && r.next(x, p)) {
  }
  auto s = slurp(log_path(d.path, 'A', 1));
  s[2000] ^= 1;  // In the second record.
  write_file(log_path(d.path, 'A', 1), s);
  before_open = [&](const std::string& path) {
    if (path != log_path(d.path, 'A', 2)) return;
    before_open = nullptr;
    LogWriter w(d.path, 'A', 4096);
    const std::string other(952, 'y');
    for (int i = 0; i < 5; i++) w.add(rec(other), other.data());
  };
  bool told = false;
  try {
    r.next(x, p);
  } catch (const std::runtime_error&) {
    told = true;
  }
  CHECK(told);
  return 0;
}

// Starting again reads two files. So the one before those has to be on the disk, however slow it is.
int one_unsaved_file_at_most() {
  Dir d;
  LogWriter w(d.path, 'A', 4096);
  const std::string text(952, 'x');  // Four records to a file.
  for (int i = 0; i < 4; i++) w.add(rec(text), text.data());
  for (int i = 0; i < 300; i++) w.tidy(), usleep(1000);  // Now there are files to spare.
  disk = 1;
  std::thread later([] { usleep(200'000), disk = 0; });
  for (int i = 0; i < 4; i++) w.add(rec(text), text.data()), w.tidy();
  const bool went_on = disk;  // The second file is full, and the first is still being saved. That is allowed.
  w.add(rec(text), text.data());
  const bool too_far = disk;
  later.join();
  CHECK(went_on && !too_far);
  return 0;
}

int other_names_are_not_log_files() {
  Dir d;
  for (auto name : {"A-original.log", "A-1.log", "A-00000001.log.damaged", "B-00000003.log", "x"}) write_file(d.path + "/" + name, "?");
  for (u64 file : {2, 1, 123456789}) write_file(log_path(d.path, 'A', file), "?");
  CHECK((log_files(d.path, 'A') == std::vector<u64>{1, 2, 123456789}));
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
  b = {};  // A row with no price must not borrow the next row's.
  feed(b, Coinbase, coinbase(0, "snapshot"));
  std::string torn = coinbase(1), row = R"({"side":"bid","event_time":"x","new_quantity":"7"},)";
  torn.insert(torn.find("\"updates\":[") + 11, row);
  CHECK(feed(b, Coinbase, torn) == Result::Bad && !b.valid);
  b = {};  // Two events in one message, and the second is lost.
  feed(b, Coinbase, coinbase(0, "snapshot"));
  std::string two = coinbase(1);
  two.insert(two.size() - 2, "," + two.substr(two.find("{\"type\""), two.size() - 2 - two.find("{\"type\"")));
  Book whole = b;
  CHECK(feed(whole, Coinbase, two) == Result::Updated && feed(b, Coinbase, two.substr(0, two.rfind(",{\"type\""))) == Result::Bad);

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

// After a hole, changes are refused and a whole new list on the same connection mends the book.
int a_new_list_mends_a_book() {
  Book b;
  feed(b, Coinbase, coinbase(0, "snapshot"));
  for (int n : {2, 3, 5}) CHECK(feed(b, Coinbase, coinbase(n)) == Result::Bad);
  CHECK(feed(b, Coinbase, coinbase(6, "snapshot")) == Result::Updated && feed(b, Coinbase, coinbase(7)) == Result::Updated);
  CHECK(feed(b, Coinbase, coinbase(9)) == Result::Bad);  // And holes are noticed again.
  b = {};
  feed(b, Bitfinex, R"({"event":"subscribed","channel":"book","chanId":7,"symbol":"tBTCUSD"})");
  feed(b, Bitfinex, "[7,[[1,1,1],[2,1,-1]],1]");
  for (auto text : {"[7,[1,2,1],3]", "[7,[1,2,1],4]"}) CHECK(feed(b, Bitfinex, text) == Result::Bad);
  feed(b, Bitfinex, R"({"event":"subscribed","channel":"book","chanId":8,"symbol":"tBTCUSD"})");
  CHECK(feed(b, Bitfinex, "[8,[[1,1,1],[2,1,-1]],5]") == Result::Updated && feed(b, Bitfinex, "[8,[1,2,1],6]") == Result::Updated);
  CHECK(feed(b, Bitfinex, "[8,[1,2,1],8]") == Result::Bad);
  return 0;
}

// Old prices may not stay up because their exchange changed how it writes a book.
// What it says about the link itself changes no book.
int a_new_shape_is_noticed() {
  auto after = [](u8 v, const std::string& text) {
    Book b;
    b.valid = true, b.side[0] = {{1, 1}}, b.side[1] = {{2, 1}};
    return feed(b, v, text);
  };
  CHECK(after(Kraken, R"({"channel":"book","data":[{"symbol":"BTC/USD"}],"type":"update"})") == Result::Bad);
  CHECK(after(Bitstamp, R"({"event":"data","channel":"order_book_btcusd","data":{"microtimestamp":"5"}})") == Result::Bad);
  CHECK(after(Bitstamp, R"({"event":"bts:request_reconnect","channel":"","data":""})") == Result::Bad);
  for (auto text : {R"({"channel":"heartbeat"})", R"({"channel":"status","type":"update","data":[{"system":"online"}]})",
                    R"({"method":"subscribe","result":{"channel":"book","depth":25,"snapshot":true,"symbol":"BTC/USD"},"success":true})"})
    CHECK(after(Kraken, text) == Result::Ignored);
  for (auto text : {R"({"event":"bts:subscription_succeeded","channel":"order_book_btcusd","data":{}})", R"({"event":"bts:heartbeat","channel":"","data":{"status":"success"}})"})
    CHECK(after(Bitstamp, text) == Result::Ignored);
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
  for (size_t v : {0, 2, 3}) s->side[0].book[v * 12].valid = s->side[1].book[v * 12].valid = false;
  CHECK(s->quote(0).buy_filled == 10);
  return 0;
}

// Three coins, and the exchange with the best price is not the cheapest once it took its share.
int fees_decide() {
  auto s = std::make_unique<State>();
  for (size_t v = 0; v < 2; v++) {
    Book& b = s->side[0].book[v * kAssets];
    b.valid = true;
    b.side[0] = {{i64(v ? 990 : 991) * kOne, 9 * kOne}}, b.side[1] = {{i64(v ? 1001 : 1000) * kOne, 9 * kOne}};
  }
  Quote q = s->quote(0);  // One coin.
  CHECK(q.buy_cost == 1000 * kOne && q.sell_cost == 991 * kOne && q.fee == Fees{});
  q = s->quote(0, {6000, 2600, 0, 0});
  CHECK(q.buy_cost == 100'360'260'000 && q.sell_cost == 98'742'600'000);  // 1001 * 1.0026 and 990 * 0.9974: both at the second one.
  CHECK(q.ask == 1000 * kOne && q.ask_venue == 0 && q.bid == 991 * kOne && q.bid_venue == 0 && q.fee[1] == 2600);  // The best prices have no fees in them.
  // A price that no market has, and the fee takes its cost past 63 bits.
  s->side[0].book[0].side[1] = s->side[0].book[kAssets].side[1] = {{90'000'000'000 * kOne, kOne}};
  CHECK(s->quote(0, {600'000, 600'000, 0, 0}).buy_cost == LLONG_MAX);

  CHECK((read_fees("6000,2600,0,999999") == Fees{6000, 2600, 0, 999'999}));
  for (auto wrong : {"", "1", "1,2,3", "1,2,3,", "1,2,3,4,", "1,2,3,4,5", "1,2,3,4x", "1,2,3,0.26", "-1,2,3,4", "1,2,3,-1", "1,2,3,1000000", "1,2,3,4294967296", "a,b,c,d"}) {
    bool refused = false;
    try {
      read_fees(wrong);
    } catch (const std::exception&) {
      refused = true;
    }
    if (!refused) return fprintf(stderr, "the fees \"%s\" were taken\n", wrong), 1;
  }
  return 0;
}

// Every way to fill an order from small books, against the way route() takes. It may
// even skip a venue's better price for a worse one, which no exchange allows.
using U128 = unsigned __int128;  // Clang can not check the signed kind for overflow with gcc's library.
struct EveryWay {
  struct Row {
    U128 price;  // With the fee, in millionths.
    i64 size;
  };
  std::vector<Row> rows;
  i64 step, want;
  int s;
  i64 filled = 0;
  U128 total = 0;
  bool any = false;
  void go(size_t i, i64 have, U128 money) {
    if (i == rows.size() || have == want) {
      if (!any || have > filled || (have == filled && (s ? money < total : money > total))) filled = have, total = money, any = true;
      return;
    }
    for (i64 take = 0; take <= rows[i].size && have + take <= want; take += step) go(i + 1, have + take, money + rows[i].price * take);
  }
};
int no_way_is_cheaper() {
  std::mt19937_64 rnd(11);
  auto below = [&](u64 n) { return i64(rnd() % n); };
  int moved = 0, equal = 0, part = 0;
  for (int round = 0; round < 40'000; round++) {
    // Close prices and few different fees, so that fees change the order and two venues often cost the same.
    const i64 step = round % 3 ? kOne : round % 2 ? 1 : 1 + below(kOne), base = round % 5 ? 100'000 * kOne : 1 + below(1000);
    const i64 tick = round % 5 ? kOne : 1;
    Fees fee{};
    for (u32& f : fee) f = round % 7 ? u32(below(5) * 1000) : u32(below(kMillion));
    std::array<Book, kVenues> books;
    std::array<const Book*, kVenues> all{};
    const int s = int(below(2));
    EveryWay slow{{}, step, (1 + below(6)) * step, s};
    std::set<U128> prices;
    for (size_t v = 0; v < kVenues; v++) {
      if (!below(6)) continue;  // This venue has no book.
      all[v] = &books[v];
      for (i64 n = below(4); n > 0; n--) books[v].set(s, base + below(8) * tick, (1 + below(3)) * step);
      for (const Level& l : books[v].side[s]) {
        slow.rows.push_back({U128(l.price) * U128(s ? 1'000'000 + i64(fee[v]) : 1'000'000 - i64(fee[v])), l.size});
        equal += !prices.insert(slow.rows.back().price).second;
      }
    }
    slow.go(0, 0, 0);
    i64 cost, filled, before, plain;
    State::route(all, s, slow.want, cost, filled, kProven, fee);
    State::route(all, s, slow.want, before, plain);
    CHECK(filled == slow.filled && plain == filled && cost == i64(slow.total / 100'000'000'000'000));
    moved += cost != before, part += filled < slow.want;
  }
  CHECK(moved > 10'000 && equal > 1000 && part > 1000);  // Or this proved nothing.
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
  Book& all_set = s->side[0].book[40];  // Broken, but still holding levels: it must not come back usable.
  all_set.next = 2, all_set.stamp = 3, all_set.heard = 4, all_set.channel = 5, all_set.src = 6, all_set.pdec = 7, all_set.qdec = 8;
  all_set.side[0] = {{1, 2}}, all_set.side[1] = {{3, 4}};
  s->side[0].bad = 9, s->side[0].updates = 10, s->side[0].last = 11, s->side[0].boot = 12, s->side[0].ended = true;
  std::array<Place, 2> w{{{1, 2, 3, 4}, {5, 6, 77, 8}}}, v{};
  auto path = d.path + "/c";
  checkpoint::save(path, *s, w);
  CHECK(checkpoint::load(path, *t, v) && t->side[1].seq == 77 && v[1].offset == 6 && v[1].seq == 77 && v[1].head == 8);
  CHECK(t->side[1].book[5].side[0] == s->side[1].book[5].side[0] && t->quote(5) == s->quote(5));
  const Book& back = t->side[0].book[40];
  CHECK(!back.valid && back.next == 2 && back.stamp == 3 && back.heard == 4 && back.channel == 5 && back.src == 6 && back.pdec == 7 && back.qdec == 8);
  const Side& other = t->side[0];
  CHECK(other.bad == 9 && other.updates == 10 && other.last == 11 && other.boot == 12 && other.ended && v[0].file == 1 && v[0].offset == 2 && v[1].file == 5);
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

// Found by fuzz_checkpoint. The right checksum over a file that this program could
// not have saved: load() read past the end of it, or said no after it had already
// changed the state.
int impossible_checkpoints() {
  Dir d;
  auto s = std::make_unique<State>();
  s->side[0].seq = 5;
  Book& b = s->side[0].book[0];
  b.valid = true, b.side[0] = {{1, 2}}, b.side[1] = {{3, 4}};
  std::array<Place, 2> at{{{1, 0, 5, 6}, {}}};
  const auto path = d.path + "/c";
  checkpoint::save(path, *s, at);
  const std::string good = slurp(path);
  constexpr size_t kHead = 8, kSide = sizeof(Place) + 7 * 8, kBook = 7 * 8;  // Before a book's bids: their number.
  const size_t ended = kHead + kSide - 8, book = kHead + kSide;
  auto refused = [&](std::string file) {
    const u64 sum = crc32(file.data(), file.size() - 8);
    memcpy(file.data() + file.size() - 8, &sum, 8);
    write_file(path, file);
    auto t = std::make_unique<State>();
    t->side[0].seq = 9;
    std::array<Place, 2> was{{{7, 7, 7, 7}, {}}}, now = was;
    return !checkpoint::load(path, *t, now) && t->side[0].seq == 9 && !t->side[0].book[0].valid && now == was;
  };
  CHECK(!refused(good));
  CHECK(refused(good.substr(0, good.size() / 2)) && refused(good.substr(0, kHead + 8)));
  CHECK(refused(good + std::string(8, 0)));
  auto with = [&](size_t place, u64 v) {
    std::string file = good;
    return file.replace(place, 8, reinterpret_cast<const char*>(&v), 8);
  };
  CHECK(refused(with(ended, 2)) && refused(with(book, 2)));
  CHECK(refused(with(book + kBook, 1'000'000)) && refused(with(book + kBook, ~u64(0))));  // More levels than there are.
  CHECK(refused(with(book + kBook, 0)));
  CHECK(refused(with(book + kBook - 8, 9)));      // Nine decimal places. Kraken's checksum looks that number up.
  CHECK(refused(with(book + kBook + 8, 5)));      // A crossed book that says it may be used.
  return 0;
}

// Found by fuzz_log. A power cut took the last page of one file and the first page
// of the next. Both places read as zeros, so the log seemed to end there, and
// flux-tool verify found nothing wrong.
int lost_between_two_files() {
  Dir d;
  std::string text(200, 'y');
  {
    LogWriter w(d.path, 'A', 8192);
    for (int i = 0; i < 60; i++) w.add(rec(text), text.data());
  }
  size_t at = 0;
  u64 next = 1;
  auto one = log_path(d.path, 'A', 1), two = log_path(d.path, 'A', 2), first = slurp(one), second = slurp(two);
  CHECK(walk(map_log(one), at, next) == Stop::NextFile);
  const auto says = [&] {
    LogReader r(d.path, 'A');
    Rec x;
    const char* p;
    while (r.next(x, p)) {
    }
    try {
      r.check_end();
    } catch (const std::runtime_error&) {
      return r.seq();
    }
    return u64(0);
  };
  CHECK(says() == 0);
  write_file(one, first.replace(at, 8, 8, 0));
  write_file(two, second.replace(0, 4096, 4096, 0));
  CHECK(next < 60 && says() == next - 1);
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
  std::array<Place, 2> middle{};
  Rec r;
  const char* p;
  for (size_t s = 0; s < 2; s++) {
    LogReader log(d.path, char('A' + s));
    while (log.next(r, p)) {
      whole->apply(int(s), r, p);
      if (r.seq <= 2000) half->apply(int(s), r, p), middle[s] = log.place();
    }
  }
  checkpoint::save(d.path + "/checkpoint", *half, middle);
  for (size_t per_log : {1, 2, 5})
    for (bool restored : {false, true}) {
      auto start = rebuild(d.path, restored, per_log);
      CHECK(start->wrong[0].empty() && start->wrong[1].empty() && start->checkpoint == restored);
      State* state = &start->state;
      CHECK(start->records == whole->side[0].seq + whole->side[1].seq - (restored ? 4000 : 0));
      for (size_t s = 0; s < 2; s++) {
        CHECK(state->side[s].seq == whole->side[s].seq && state->side[s].last == whole->side[s].last);
        CHECK(state->side[s].bad == whole->side[s].bad && state->side[s].bad > 0);
        CHECK(state->side[s].updates == whole->side[s].updates);
      }
      for (int asset = 0; asset < kAssets; asset++) CHECK(state->quote(asset) == whole->quote(asset));
      LogReader next(d.path, 'A', start->at[0]);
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
    auto start = rebuild(d.path, false, per_log);
    CHECK(!start->wrong[0].empty() && start->wrong[1].empty());  // Half of a damaged log is not used. The other is.
    auto& side = start->state.side;
    CHECK(side[0].seq == 0 && start->at[0].seq == 0 && side[1].seq > 200 && start->at[1].seq == side[1].seq);
  }
  return 0;
}

// Every worker uses the length, number and time in a header, also of records it
// does not own. So any flipped bit must stop them all, not only the owner.
int damaged_headers() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 0; i < 5; i++) w.add(rec("payload"), "payload");
  }
  auto path = log_path(d.path, 'A', 1), good = slurp(path);
  for (size_t bit = 0; bit < sizeof(Rec) * 8; bit++) {
    auto s = good;
    s[2 * record_size(7) + bit / 8] ^= char(1 << bit % 8);
    write_file(path, s);
    LogReader r(d.path, 'A');
    Rec x;
    const char* p;
    int n = 0;
    try {
      while (r.next(x, p, 0)) n++;
      n = -1;
    } catch (const std::runtime_error&) {
    }
    CHECK(n == 2);
  }
  Rec empty{};  // The first word of a finished record is never zero, even with nothing in it.
  LogWriter w(d.path, 'B', 4096);
  w.add(empty, nullptr);
  LogReader r(d.path, 'B');
  const char* p;
  CHECK(r.next(empty, p) && empty.crc == kSeed);
  return 0;
}

// An engine restarts while both logs are being written. Its threads stop at
// different records and must agree on one before they put their books together.
// Each result is compared with one plain reader stopped at the same place.
int rebuild_while_growing() {
  Dir d;
  std::atomic<bool> stop = false;
  auto write = [&](size_t s) {
    std::mt19937_64 rnd(5 + s);
    LogWriter w(d.path, char('A' + s), 1 << 20);  // With 64 KB files it mostly waited for the disk.
    for (u64 i = 1; !stop; i++) {
      std::string text = R"({"data":{"timestamp":"1","microtimestamp":")" + std::to_string(i) + R"(","bids":[["10.5",")" +
                         std::to_string(rnd() % 90 + 1) + R"("]],"asks":[["11","3"]]},"channel":"x"})";
      Rec r = rec(text, u16(24 + rnd() % kAssets), Bitstamp);
      r.t = i64(i);
      w.add(r, text.data());
      // Slower later on, or builds with every check in them never catch up.
      if (i % 64 == 0) usleep(i < 100'000 ? 500 : 20'000), w.tidy();
    }
  };
  std::thread a(write, 0), b(write, 1);
  usleep(50'000);
  std::array<LogReader, 2> plain{LogReader(d.path, 'A'), LogReader(d.path, 'B')};
  auto truth = std::make_unique<State>();
  int bad = 0;
  for (size_t n = 0; n < 24; n++) {
    auto start = rebuild(d.path, false, 1 + n % 6);
    bad += !start->wrong[0].empty() || !start->wrong[1].empty();
    State* state = &start->state;
    Rec r;
    const char* p;
    for (size_t s = 0; s < 2; s++) {
      while (truth->side[s].seq < state->side[s].seq && plain[s].next(r, p)) truth->apply(int(s), r, p);
      bad += truth->side[s].updates != state->side[s].updates || start->at[s].seq != state->side[s].seq;
    }
    for (int k = 0; k < kAssets; k++) bad += state->quote(k) != truth->quote(k);
  }
  stop = true;
  a.join(), b.join();
  CHECK(bad == 0 && truth->side[0].seq > 1000);
  return 0;
}

// Closing a 64 MB file takes up to a millisecond. Work put aside must also let
// go of what it held on the other thread, not when somebody collects the result.
int work_is_really_put_aside() {
  struct Held {
    std::thread::id* freed_by;
    explicit Held(std::thread::id* p) : freed_by(p) {}
    Held(Held&& o) noexcept : freed_by(std::exchange(o.freed_by, nullptr)) {}
    ~Held() {
      if (freed_by) *freed_by = std::this_thread::get_id();
    }
  };
  std::thread::id by{};
  auto done = aside([held = Held(&by)] {});
  done.wait();
  CHECK(by != std::thread::id{} && by != std::this_thread::get_id());
  return 0;
}

// Without a thread the work is done all the same, by whoever asked. The system says no when a
// user or a container has its number of threads. Here because no stack is so large.
int no_thread_to_be_had() {
#if defined(__GLIBC__)
  pthread_attr_t normal, huge;
  pthread_getattr_default_np(&normal), pthread_attr_init(&huge), pthread_attr_setstacksize(&huge, size_t(1) << 50);
  CHECK(!pthread_setattr_default_np(&huge));
  auto done = aside([held = std::make_unique<int>(7)] { return *held; });
  pthread_setattr_default_np(&normal);
  CHECK(done.get() == 7);
#endif
  return 0;
}

int slow_work_leaves_our_core() {
#if !defined(__APPLE__)
  cpu_set_t all;
  sched_getaffinity(0, sizeof all, &all);
  const int ours = sched_getcpu();
  own_core(ours);
  const int its = aside([] { return sched_getcpu(); }).get();
  sched_setaffinity(0, sizeof all, &all);
  CHECK(its != ours || CPU_COUNT(&all) == 1);
#endif
  return 0;
}

int a_failed_map_closes_its_file() {
  const int fd = ::open("/", O_RDONLY);
  try {
    Map(fd, SIZE_MAX / 2, false);
  } catch (const std::runtime_error&) {
    CHECK(fcntl(fd, F_GETFD) < 0);
    return 0;
  }
  return 1;
}

// The live path must not pay for the first write to each page of a new file.
int new_files_are_ready_to_write() {
  Dir d;
  const Map m = make_file(d.path + "/x", 1 << 20);
  auto faults = [] {
    rusage u;
    getrusage(RUSAGE_SELF, &u);
    return u.ru_minflt;
  };
  const long before = faults();
  for (size_t at = 0; at < m.size(); at += 4096) m.data()[at] = 1;
  CHECK(faults() - before < 100);  // It has 256 pages, or 64 on a Mac.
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
           {"restart every record", restart_every_record}, {"reader survives a repair", reader_survives_a_repair},
           {"one writer only", one_writer_only}, {"files roll over", files_roll_over}, {"files are ready unasked", files_are_ready_unasked},
           {"a file of somebody else", a_file_of_somebody_else}, {"a failed save is told", a_failed_save_is_told}, {"the end is checked across files", the_end_is_checked_across_files}, {"spare files come and go", spare_files_come_and_go}, {"a repair while a reader changes file", a_repair_while_a_reader_changes_file}, {"one unsaved file at most", one_unsaved_file_at_most}, {"other names are not log files", other_names_are_not_log_files}, {"book against map", book_against_map}, {"damaged messages", damaged_messages}, {"numbers", numbers},
           {"quick numbers", quick_numbers}, {"quick crc", quick_crc}, {"kept digits", kept_digits}, {"reused rows", reused_rows},
           {"lost messages are noticed", lost_messages_are_noticed}, {"a new list mends a book", a_new_list_mends_a_book}, {"a new shape is noticed", a_new_shape_is_noticed}, {"the right copy is used", the_right_copy_is_used},
           {"fees decide", fees_decide}, {"no way is cheaper", no_way_is_cheaper},
           {"no half written answers", no_half_written_answers},
           {"saved state", saved_state}, {"impossible checkpoints", impossible_checkpoints}, {"lost between two files", lost_between_two_files}, {"split is the same", split_is_the_same},
           {"damage stops its owner", damage_stops_its_owner}, {"damaged headers stop everyone", damaged_headers},
           {"rebuild while growing", rebuild_while_growing}, {"work is really put aside", work_is_really_put_aside}, {"no thread to be had", no_thread_to_be_had}, {"slow work leaves our core", slow_work_leaves_our_core}, {"a failed map closes its file", a_failed_map_closes_its_file}, {"new files are ready to write", new_files_are_ready_to_write}, {"delays", delays}}) {
    int r = 1;
    try {
      r = test();
    } catch (const std::exception& e) {
      fprintf(stderr, "%s\n", e.what());
    }
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    bad += r;
  }
  return bad != 0;
}
