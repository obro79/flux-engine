// Crashes the unit tests did not cover: power cuts, reboots, full disks, dead
// recorders and random kills. Each test states what must be true and fails if it
// is not, so a failing line here is a known problem and not a broken test.
//
//     make all build/crashes && build/crashes            every test
//     build/crashes "power cut hole"                     the one you name
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include <random>

#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)

namespace {
std::string programs;  // Where the built programs are.

struct Dir {
  std::string path;
  Dir() {
    char t[] = "/tmp/flux-crash-XXXXXX";
    path = mkdtemp(t);
  }
  ~Dir() { std::filesystem::remove_all(path); }
};
std::string slurp(const std::string& path) {
  std::string s;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return s;
  char b[4096];
  for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
  fclose(f);
  return s;
}
void spill(const std::string& path, const std::string& s, const char* mode = "wb") {
  FILE* f = fopen(path.c_str(), mode);
  fwrite(s.data(), 1, s.size(), f);
  fclose(f);
}
void zero(const std::string& path, size_t at, size_t n) {  // What a page that never reached the disk reads as.
  FILE* f = fopen(path.c_str(), "r+b");
  fseek(f, long(at), SEEK_SET);
  std::string z(n, '\0');
  fwrite(z.data(), 1, n, f);
  fclose(f);
}
Rec rec(size_t len, u16 stream = 0, u8 fmt = Bitstamp, i64 t = 0) {
  Rec r{};
  r.len = u32(len);
  r.stream = stream;
  r.kind = Frame;
  r.fmt = fmt;
  r.t = t;
  return r;
}
Rec mark(Kind kind, i64 t = 0) {
  Rec r{};
  r.stream = kAll;
  r.kind = kind;
  r.t = t;
  return r;
}
// A whole Bitstamp book in one message, one dollar wide. Always the same length.
constexpr u16 kBitstampBtc = Bitstamp * kAssets, kBitfinexBtc = Bitfinex * kAssets;
std::string book(int price, int micros) {
  char b[256];
  snprintf(b, sizeof b,
           "{\"data\":{\"timestamp\":\"1\",\"microtimestamp\":\"%06d\",\"bids\":[[\"%05d\",\"5\"]],\"asks\":[[\"%05d\",\"5\"]]},"
           "\"event\":\"data\"}",
           micros, price, price + 1);
  return b;
}
void add(LogWriter& w, const std::string& text, u16 stream = kBitstampBtc, i64 t = 0) {
  w.add(rec(text.size(), stream, u8(stream / kAssets), t), text.data());
}
void feed(State& s, int side, u64 seq, const std::string& text, u16 stream, i64 t) {
  Rec r = rec(text.size(), stream, u8(stream / kAssets), t);
  r.seq = seq;
  s.apply(side, r, text.data());
}
void tick(State& s, int side, u64 seq, i64 t) {
  Rec r = mark(Tick, t);
  r.seq = seq;
  s.apply(side, r, nullptr);
}

pid_t start(std::vector<std::string> args, rlim_t file_limit = 0) {
  args[0] = programs + "/" + args[0];
  pid_t pid = fork();
  if (pid) return pid;
  if (file_limit) {
    rlimit l{file_limit, file_limit};
    setrlimit(RLIMIT_FSIZE, &l);
    signal(SIGXFSZ, SIG_IGN);  // A full disk is an error from write, not a signal.
  }
  if (!getenv("LOUD")) freopen("/dev/null", "w", stderr);
  std::vector<char*> v;
  for (auto& a : args) v.push_back(a.data());
  v.push_back(nullptr);
  execv(v[0], v.data());
  _exit(127);
}
bool alive(pid_t pid) { return waitpid(pid, nullptr, WNOHANG) == 0; }
void end(pid_t pid, int sig) {
  if (!alive(pid)) return;
  kill(pid, sig);
  waitpid(pid, nullptr, 0);
}
std::string output(const std::string& command) {
  std::string s;
  FILE* f = popen((programs + "/" + command).c_str(), "r");
  char b[4096];
  for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
  pclose(f);
  return s;
}
double field(const std::string& json, const std::string& name) {
  auto at = json.find("\"" + name + "\":");
  return at == std::string::npos ? -1e99 : strtod(json.c_str() + at + name.size() + 3, nullptr);
}

// ---- Power cuts. Pages reach the disk in any order, so an early page can be
// missing while a later one survived.

// A lost page in the newest file reads as zero, which recovery takes for "the
// writer stopped here". It wipes every finished record after it. Losing them
// may be unavoidable. Not saying so is not.
int power_cut_hole() {
  Dir d;
  auto text = book(100, 1);
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 0; i < 100; i++) add(w, text);
  }
  size_t size = record_size(u32(text.size()));
  size_t page = 4096;
  size_t lost = (page + size - 1) / size;  // The first record that starts inside the lost page.
  zero(log_path(d.path, 'A', 1), lost * size, page * 2 - lost * size);
  LogWriter w(d.path, 'A', 65536);
  CHECK(w.seq() == lost);
  CHECK(!w.damage().empty());  // 100 finished records became `lost`, and nobody was told.
  return 0;
}

// The same hole one file back. Recovery only looks at the newest file, so the
// recorder carries on happily, and every reader waits at the hole for ever.
int power_cut_older_file() {
  Dir d;
  auto text = book(100, 1);
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 0; i < 60; i++) add(w, text);
  }
  zero(log_path(d.path, 'A', 1), 0, 4096);
  LogWriter w(d.path, 'A', 4096);
  bool told = !w.damage().empty();
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  u64 n = 0;
  try {
    while (r.next(x, p)) n++;
  } catch (const std::exception&) {
    told = true;
  }
  if (!told) fprintf(stderr, "  writer is at %llu, reader stopped at %llu and says it is caught up\n", (unsigned long long)w.seq(), (unsigned long long)n);
  CHECK(told);
  return 0;
}

// A checkpoint is synced to disk but the log it describes may not be. After a
// power cut the log can end before the checkpoint's position. The recorder then
// writes new records there, with the same numbers. If their sizes match, a
// reader joins the new log to the old state and never notices.
int checkpoint_ahead_of_log() {
  Dir d;
  const std::string path = d.path + "/checkpoint";
  {
    LogWriter w(d.path, 'A', 65536), b(d.path, 'B', 65536);
    for (int i = 1; i <= 10; i++) add(w, book(100 + i, i));
    LogReader ra(d.path, 'A');
    auto s = std::make_unique<State>();
    Rec x;
    const char* p;
    while (ra.next(x, p)) s->apply(0, x, p);
    checkpoint::save(path, *s, {{{ra.index(), ra.offset()}, {1, 0}}});
  }
  // The last five records never reached the disk. That alone is allowed.
  size_t size = record_size(u32(book(100, 1).size()));
  zero(log_path(d.path, 'A', 1), 5 * size, 5 * size);
  {
    LogWriter w(d.path, 'A', 65536);
    CHECK(w.seq() == 5);
    // The recorder says the books are gone, then the feed is down for a while.
    // Any new records whose sizes add up the same will do. These are all the
    // size of one book, which keeps the numbers in step too.
    Rec close = mark(Close);
    close.len = u32(book(1, 1).size());
    std::string blank(close.len, ' ');
    w.add(close, blank.data());
    close.kind = Tick;
    for (int i = 0; i < 6; i++) w.add(close, blank.data());
  }
  auto fresh = std::make_unique<State>(), restored = std::make_unique<State>();
  auto follow = [&](State& s, LogReader r) {
    Rec x;
    const char* p;
    while (r.next(x, p)) s.apply(0, x, p);
  };
  follow(*fresh, LogReader(d.path, 'A'));
  std::array<checkpoint::Where, 2> where{};
  if (!checkpoint::load(path, *restored, where)) return 0;  // Thrown away: correct.
  try {
    follow(*restored, LogReader(d.path, 'A', where[0].index, where[0].offset, restored->side[0].seq));
  } catch (const std::exception&) {
    return 0;  // Loud: also acceptable.
  }
  Quote a = fresh->quote(0), b = restored->quote(0);
  if (a != b)
    fprintf(stderr, "  both used record %llu. From the log: bid %lld. From the checkpoint: bid %lld\n", (unsigned long long)a.pos[0],
            (long long)(a.bid / kOne), (long long)(b.bid / kOne));
  CHECK(a == b);
  return 0;
}

// The same accident with sizes that do not match. The old position now lands
// inside a tick, on a field that is always zero for real feeds. Zero means
// "nothing yet", so the reader waits there for ever and calls itself caught up.
int checkpoint_inside_a_record() {
  Dir d;
  size_t size = record_size(u32(book(100, 1).size()));
  u64 index = 1, offset, seq;
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 1; i <= 10; i++) add(w, book(100 + i, i));
    LogReader r(d.path, 'A');
    Rec x;
    const char* p;
    while (r.next(x, p)) {
    }
    index = r.index(), offset = r.offset(), seq = r.seq();  // What a checkpoint remembers.
  }
  zero(log_path(d.path, 'A', 1), 5 * size, 5 * size);
  LogWriter w(d.path, 'A', 65536);
  for (int i = 0; i < 200; i++) w.add(mark(Tick, 12345), nullptr);
  LogReader r(d.path, 'A', index, offset, seq);
  Rec x;
  const char* p;
  try {
    CHECK(r.next(x, p));  // 190 more records are there. "Nothing yet" is the wrong answer.
  } catch (const std::runtime_error&) {
  }
  return 0;
}

// ---- Reboots. The clock starts again near zero and the logs do not.

// The first recorder back has times far below the other log's last record, so
// the live copy looks ancient and yesterday's book looks fresh.
int reboot_prefers_dead_copy() {
  State s;
  const i64 before = 900'000 * kOne * 10, after = 60 * kOne * 10;  // Ten days up, then one minute.
  for (int side = 0; side < 2; side++) feed(s, side, 1, book(100, 1), kBitstampBtc, before);
  // Recorder A is back and has a new book. Recorder B is not back yet.
  Rec open = mark(Open, after);
  open.seq = 2;
  s.apply(0, open, nullptr);
  feed(s, 0, 3, book(500, 2), kBitstampBtc, after);
  Quote q = s.quote(0);
  if (q.bid != 500 * kOne) fprintf(stderr, "  bid %lld from log %c, the live price is 500\n", (long long)(q.bid / kOne), char('A' + q.from[Bitstamp]));
  CHECK(q.bid == 500 * kOne && q.from[Bitstamp] == 0);
  return 0;
}

// The board file outlives the engine. After a reboot its heartbeat is in the
// future, so a dead engine's age is negative and passes any "age < limit" test.
int reboot_board_looks_alive() {
  Dir d;
  {
    Shared<Board> board(d.path + "/board", true);
    Status s{};
    s.ready = 1;
    s.at = s.last[0] = s.last[1] = now_ns() + 1'000'000 * i64(1'000'000'000);
    board->workers = 1;
    board->worker[0].status.write(s);
  }
  auto v = output("tool view --dir " + d.path);
  double age = field(v, "engine_age_ms");
  if (age < 0) fprintf(stderr, "  ready %g, engine age %.0f ms\n", field(v, "ready"), age);
  CHECK(field(v, "ready") == 0 || age > 1000);
  return 0;
}

// ---- Dead recorders.

// A recorder killed and restarted while the feed is down writes ticks but never
// says its books are gone. Ticks make the side look alive, so the price from
// before the crash is served as current for as long as the feed stays down.
int restart_while_feed_is_down() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 1 << 20);
    w.add(mark(Open, now_ns()), nullptr);
    add(w, book(100, 1), kBitstampBtc, now_ns());
  }  // Killed here.
  int fd = socket(AF_INET, SOCK_STREAM, 0);  // Find a port, then leave it with nobody answering.
  auto to = local(0);
  socklen_t n = sizeof to;
  CHECK(!bind(fd, reinterpret_cast<sockaddr*>(&to), n) && !getsockname(fd, reinterpret_cast<sockaddr*>(&to), &n));
  close(fd);
  pid_t r = start({"recorder", "--dir", d.path, "--name", "A", "--port", std::to_string(ntohs(to.sin_port)), "--file-mb", "1"});
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  usleep(2'500'000);  // Far longer than the one second after which a copy counts as stale.
  auto v = output("tool view --dir " + d.path);
  end(e, SIGTERM);
  end(r, SIGKILL);
  CHECK(field(v, "ready") == 1);
  bool usable = field(v, "venues") > 0;
  if (usable) fprintf(stderr, "  no feed for 2.5 s, yet bid %g, feed age %.0f ms\n", field(v, "bid"), field(v, "feed_age_ms"));
  CHECK(!usable);
  return 0;
}

// Only log A has this market. A dies. B's ticks prove A is stale, but a tick
// changes no asset, so nobody answers again and the old answer stays up.
int dead_copy_stays_on_the_board() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  a.add(mark(Open, now_ns()), nullptr);
  b.add(mark(Open, now_ns()), nullptr);
  add(a, book(100, 1), kBitstampBtc, now_ns());
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  State truth;
  for (int i = 0; i < 50; i++) {
    b.add(mark(Tick, now_ns()), nullptr);
    usleep(50'000);
  }
  auto v = output("tool view --dir " + d.path);
  end(e, SIGTERM);
  LogReader ra(d.path, 'A'), rb(d.path, 'B');
  Rec x;
  const char* p;
  while (ra.next(x, p)) truth.apply(0, x, p);
  while (rb.next(x, p)) truth.apply(1, x, p);
  CHECK(truth.quote(0).venues == 0);  // The engine's own rule says there is no price.
  if (field(v, "venues") > 0) fprintf(stderr, "  board still says bid %g, feed age %.0f ms\n", field(v, "bid"), field(v, "feed_age_ms"));
  CHECK(field(v, "venues") == 0);
  return 0;
}

// Both recorders are gone, as when their shared disk fills. The heartbeat is
// fine and every answer still looks good, so the engine must stop saying ready.
int both_recorders_dead() {
  Dir d;
  {
    LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
    add(a, book(100, 1), kBitstampBtc, now_ns());
    add(b, book(100, 1), kBitstampBtc, now_ns());
  }
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  usleep(2'500'000);
  auto v = output("tool view --dir " + d.path);
  end(e, SIGTERM);
  bool good = field(v, "ready") == 1 && field(v, "venues") > 0;
  if (good) fprintf(stderr, "  ready 1, bid %g, last heard %.0f ms ago\n", field(v, "bid"), field(v, "feed_age_ms"));
  CHECK(!good);
  return 0;
}

// Bitfinex sends no time, so both copies tie and A always wins, even when A's
// copy of that market stopped and B's did not.
int copies_disagree_without_a_stamp() {
  State s;
  const std::string hello = R"({"event":"subscribed","channel":"book","chanId":7,"symbol":"tBTCUSD"})";
  u64 seq[2] = {0, 0};
  for (int side = 0; side < 2; side++) {
    feed(s, side, ++seq[side], hello, kBitfinexBtc, 1);
    feed(s, side, ++seq[side], "[7,[[100,1,5],[101,1,-5]],1]", kBitfinexBtc, 2);
  }
  CHECK(s.quote(0).bid == 100 * kOne);
  // Ten seconds pass. A hears only other markets. B hears the price move.
  for (i64 t = 1; t <= 10; t++) {
    tick(s, 0, ++seq[0], t * 1'000'000'000);
    if (t == 1) feed(s, 1, ++seq[1], "[7,[90,1,5],2]", kBitfinexBtc, 900'000'000);
    if (t == 1) feed(s, 1, ++seq[1], "[7,[100,0,1],3]", kBitfinexBtc, 900'000'001);
    tick(s, 1, ++seq[1], t * 1'000'000'000);
  }
  CHECK(s.side[1].book[kBitfinexBtc].valid && s.side[1].book[kBitfinexBtc].best(0).price == 90 * kOne);
  Quote q = s.quote(0);
  if (q.from[Bitfinex] != 1) fprintf(stderr, "  bid %lld from A's old copy, B has 90\n", (long long)(q.bid / kOne));
  CHECK(q.from[Bitfinex] == 1);
  return 0;
}

// Two logs exist so that one can fail. One damaged record in A stops the engine,
// and it stops again at every restart, while B is perfect.
int one_damaged_log_stops_everything() {
  Dir d;
  LogWriter b(d.path, 'B', 1 << 20);
  {
    LogWriter a(d.path, 'A', 1 << 20);
    add(a, book(100, 1), kBitstampBtc, now_ns());
    add(a, book(100, 2), kBitstampBtc, now_ns());
  }
  auto path = log_path(d.path, 'A', 1);
  auto s = slurp(path);
  s[record_size(u32(book(100, 1).size())) + sizeof(Rec) + 3] ^= 1;
  spill(path, s);
  add(b, book(100, 1), kBitstampBtc, now_ns());
  pid_t e = start({"engine", "--dir", d.path});
  usleep(500'000);
  bool up = alive(e);
  if (up) end(e, SIGTERM);
  CHECK(up);
  return 0;
}

// ---- Disks.

// The disk was full for a moment when the next file was being made. By the time
// that file is needed there is plenty of room, but the old error is still kept
// and kills the recorder.
int full_disk_that_recovered() {
  Dir d;
  auto next = log_path(d.path, 'A', 2);
  std::filesystem::create_directory(next);  // Any error will do. This one is easy to undo.
  LogWriter w(d.path, 'A', 4096);
  usleep(200'000);
  std::filesystem::remove(next);  // Room again.
  std::string why;
  try {
    for (int i = 0; i < 100; i++) add(w, book(100, 1));
  } catch (const std::exception& e) {
    why = e.what();
  }
  if (!why.empty()) fprintf(stderr, "  stopped at record %llu: %s\n", (unsigned long long)w.seq(), why.c_str());
  CHECK(why.empty());
  return 0;
}

// The answer file fills the disk. That must not take the prices down with it,
// and a half-written answer must not make every later one unreadable.
int torn_audit(bool check_engine) {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  auto run = [&](rlim_t limit, int from) {
    pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1", "--checkpoint", "no"}, limit);
    for (int i = from; i < from + 200; i++) {
      add(a, book(100 + i % 7, i), kBitstampBtc, now_ns());
      usleep(1000);
    }
    usleep(300'000);
    bool up = alive(e);
    if (up) end(e, SIGTERM);
    return up;
  };
  bool up = run(8192, 1);  // Not a multiple of 72, like the last free block of a disk.
  auto bytes = slurp(d.path + "/audit").size();
  CHECK(bytes > 0);
  if (check_engine) {
    CHECK(up);
    return 0;
  }
  CHECK(run(0, 1000));  // Restarted with room.
  auto v = output("tool verify --dir " + d.path);
  if (field(v, "answers_wrong") != 0)
    fprintf(stderr, "  audit was cut at %zu bytes (%zu past a whole answer): %g of %g answers now read as wrong\n", bytes,
            bytes % sizeof(Quote), field(v, "answers_wrong"), field(v, "answers_checked"));
  CHECK(field(v, "answers_wrong") == 0);
  return 0;
}
int full_disk_stops_engine() { return torn_audit(true); }
int full_disk_tears_audit() { return torn_audit(false); }

// Months of logs do not fit (42 GB a day each at the recorded rate), so someone
// will delete old files. A reader that starts at file 1 must say it is gone.
int old_files_deleted() {
  Dir d;
  LogWriter w(d.path, 'A', 4096);
  for (int i = 0; i < 100; i++) add(w, book(100, 1));
  std::filesystem::remove(log_path(d.path, 'A', 1));
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  try {
    CHECK(r.next(x, p));  // "Nothing yet", for ever, with files 2 onwards sitting there.
  } catch (const std::runtime_error&) {
  }
  return 0;
}

// ---- A feed program that is frozen, not dead.

// connect() waits when the other end accepts nobody. The recorder then writes no
// ticks and ignores a polite stop, for as long as the system cares to wait.
int frozen_feed_program() {
  Dir d;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  auto to = local(0);
  socklen_t n = sizeof to;
  CHECK(!bind(fd, reinterpret_cast<sockaddr*>(&to), n) && !getsockname(fd, reinterpret_cast<sockaddr*>(&to), &n));
  CHECK(!listen(fd, 1));
  std::vector<int> full;  // Fill its queue, as other clients would.
  for (int i = 0; i < 8; i++) {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    fcntl(c, F_SETFL, O_NONBLOCK);
    connect(c, reinterpret_cast<sockaddr*>(&to), n);
    full.push_back(c);
  }
  usleep(100'000);
  pid_t r = start({"recorder", "--dir", d.path, "--name", "A", "--port", std::to_string(ntohs(to.sin_port)), "--file-mb", "1"});
  usleep(1'500'000);
  LogReader log(d.path, 'A');
  Rec x;
  const char* p;
  int ticks = 0;
  while (log.next(x, p)) ticks += x.kind == Tick;
  end(r, SIGKILL);
  for (int c : full) close(c);
  close(fd);
  if (ticks < 10) fprintf(stderr, "  %d ticks in 1.5 s, about 28 expected\n", ticks);
  CHECK(ticks >= 10);
  return 0;
}

// ---- Two of one program, and kills at any moment.

int two_engines() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  a.add(mark(Open, now_ns()), nullptr);
  pid_t one = start({"engine", "--dir", d.path});
  usleep(300'000);
  pid_t two = start({"engine", "--dir", d.path});
  usleep(300'000);
  bool both = alive(one) && alive(two);
  end(one, SIGTERM);
  end(two, SIGTERM);
  CHECK(!both);
  return 0;
}
// Why that matters: a slot is only safe with one writer.
int two_writers_tear_a_slot() {
  Dir d;
  Shared<Slot<Quote>> slot(d.path + "/slot", true);
  std::vector<pid_t> kids;
  for (int k = 1; k <= 2; k++) {
    pid_t pid = fork();
    if (!pid) {
      Quote q;
      memset(&q, k, sizeof q);
      for (;;) slot->write(q);
    }
    kids.push_back(pid);
  }
  u64 torn = 0, good = 0;
  for (i64 until = now_ns() + 1'000'000'000; now_ns() < until;) {
    Quote q;
    if (!slot->read(q)) continue;
    auto p = reinterpret_cast<const char*>(&q);
    good++;
    torn += !std::all_of(p, p + sizeof q, [&](char c) { return c == p[0]; });
  }
  for (pid_t pid : kids) end(pid, SIGKILL);
  printf("     (two writers: %llu torn answers accepted out of %llu)\n", (unsigned long long)torn, (unsigned long long)good);
  return 0;
}

// Killed just after leaving an untouched file for a huge record. The next start
// sees a file that holds only "carry on in the next file" and forgets the count.
int huge_record_first() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 1024);
    std::string t(200, 'x');
    for (int i = 0; i < 4; i++) w.add(rec(t.size()), t.data());
  }
  auto one = log_path(d.path, 'A', 1);
  auto s = slurp(one);
  memset(s.data() + 992, 0xff, 8);  // Killed in roll(), just after closing file 1.
  spill(one, s);
  {
    LogWriter w(d.path, 'A', 1024);
    CHECK(w.seq() == 4);
    std::string huge(5000, 'z');
    w.add(rec(huge.size()), huge.data());
  }
  zero(log_path(d.path, 'A', 3), 0, 8);  // Killed again before that record was finished.
  LogWriter w(d.path, 'A', 1024);
  if (w.seq() != 4) fprintf(stderr, "  the next record would be number %llu, not 5\n", (unsigned long long)w.seq() + 1);
  CHECK(w.seq() == 4);
  return 0;
}

// The real thing: a writer killed at random instants, with files so small that
// it is nearly always changing file, and a reader following in this process all
// along. The reader must never see a gap, a repeat or a bad record, and a new
// writer must never forget a record that was seen.
int random_kills() {
  Dir d;
  LogReader r(d.path, 'A');
  std::mt19937 rnd(1);
  Rec x;
  const char* p;
  u64 seen = 0;
  for (int round = 0; round < 400; round++) {
    pid_t pid = fork();
    if (!pid) {
      LogWriter w(d.path, 'A', 1024);
      std::mt19937 mine{u32(round)};
      std::string t(8000, char('a' + round % 26));
      w.add(mark(Open), nullptr);  // As the recorder does. A huge first record is a separate test.
      for (;;) w.add(rec(mine() % 50 ? mine() % 300 : mine() % t.size()), t.data());
    }
    i64 until = now_ns() + 2'000'000 + rnd() % 3'000'000;
    while (now_ns() < until)
      while (r.next(x, p)) CHECK(x.seq == ++seen);
    end(pid, SIGKILL);
    while (r.next(x, p)) CHECK(x.seq == ++seen);
  }
  LogWriter w(d.path, 'A', 1024);
  CHECK(w.seq() == seen && w.damage().empty());
  CHECK(seen > 500);  // Slow checked builds get through less.
  printf("     (400 kills, %llu records, %llu files)\n", (unsigned long long)seen, (unsigned long long)r.index());
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  std::string me = argv[0];
  programs = me.find('/') == std::string::npos ? "." : me.substr(0, me.rfind('/'));
  int bad = 0;
  for (auto [name, test] : std::initializer_list<std::pair<const char*, int (*)()>>{
           {"power cut hole", power_cut_hole},
           {"power cut older file", power_cut_older_file},
           {"checkpoint ahead of log", checkpoint_ahead_of_log},
           {"checkpoint inside a record", checkpoint_inside_a_record},
           {"reboot prefers dead copy", reboot_prefers_dead_copy},
           {"reboot board looks alive", reboot_board_looks_alive},
           {"restart while feed is down", restart_while_feed_is_down},
           {"dead copy stays on the board", dead_copy_stays_on_the_board},
           {"both recorders dead", both_recorders_dead},
           {"copies disagree without a stamp", copies_disagree_without_a_stamp},
           {"one damaged log stops everything", one_damaged_log_stops_everything},
           {"full disk that recovered", full_disk_that_recovered},
           {"full disk stops engine", full_disk_stops_engine},
           {"full disk tears audit", full_disk_tears_audit},
           {"old files deleted", old_files_deleted},
           {"frozen feed program", frozen_feed_program},
           {"two engines", two_engines},
           {"two writers tear a slot", two_writers_tear_a_slot},
           {"huge record first", huge_record_first},
           {"random kills", random_kills}}) {
    if (argc > 1 && argv[1] != std::string(name)) continue;
    int r = 1;
    try {
      r = test();
    } catch (const std::exception& e) {
      fprintf(stderr, "  %s\n", e.what());
    }
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    fflush(stdout);
    bad += r;
  }
  return bad != 0;
}
