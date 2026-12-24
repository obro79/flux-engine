// What must survive a power cut, a reboot, a full disk, a dead or frozen
// program and a kill at any moment. Each test is named after what it guarantees.
//
//     make all build/crashes && build/crashes            every test
//     build/crashes "one damaged log leaves the other serving"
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
Rec mark(Kind kind, i64 t = 0, i64 boot = 0) {
  Rec r{};
  r.sent = boot;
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

std::vector<pid_t> started;  // Whatever a test leaves running is stopped after it.
pid_t start(std::vector<std::string> args, rlim_t file_limit = 0) {
  args[0] = programs + "/" + args[0];
  pid_t pid = fork();
  if (pid) return started.push_back(pid), pid;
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
template <class F>
bool until(F test) {  // Five seconds is plenty, also on a busy machine and with every check built in.
  for (i64 end = now_ns() + 5'000'000'000; now_ns() < end; usleep(10'000))
    if (test()) return true;
  return false;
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

// A lost page in the newest file reads as zero, which looks just like the end of
// the log. The finished records after it cannot be used, but they must not
// vanish without a word: the whole file is kept.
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
  CHECK(!w.damage().empty());
  LogReader kept(d.path, 'A');
  Rec r;
  const char* p;
  u64 n = 0;
  while (kept.next(r, p)) n++;
  kept.check_end();
  CHECK(n == lost);
  CHECK(more_after(map_log(w.damage()), page * 2, lost));  // The other records are still in the copy.
  return 0;
}

// The hole is in the file before the newest, whose last page was still on its
// way to the disk. The recorder must cut there too, or no reader could ever get
// past it. The newest file is kept under another name.
int power_cut_previous_file() {
  Dir d;
  auto text = book(100, 1);
  const size_t size = record_size(u32(text.size())), each = 65536 / size;
  {
    LogWriter w(d.path, 'A', 65536);
    for (size_t i = 0; i < each * 2 + 5; i++) add(w, text);
  }
  const size_t last = each - 1;
  zero(log_path(d.path, 'A', 2), last * size, 65536 - last * size);
  LogWriter w(d.path, 'A', 65536);
  CHECK(w.seq() == each + last && !w.damage().empty());
  CHECK(std::filesystem::exists(log_path(d.path, 'A', 3) + ".damaged"));
  for (int i = 0; i < 1000; i++) add(w, text);
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  while (r.next(x, p)) {
  }
  CHECK(r.seq() == w.seq());
  return 0;
}

// A reader had read past the place where a repair later cut the log. New records
// then take the same numbers. It must not join them to what it already knows.
int reader_past_the_cut() {
  Dir d;
  LogReader r(d.path, 'A'), behind(d.path, 'A');
  Rec x;
  const char* p;
  const size_t size = record_size(u32(book(100, 1).size()));
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 1; i <= 10; i++) add(w, book(100, i));
    while (r.next(x, p)) {
    }
    for (int i = 0; i < 3; i++) behind.next(x, p);
  }
  {
    int fd = open(log_path(d.path, 'A', 1).c_str(), O_RDWR);
    CHECK(pwrite(fd, "?", 1, off_t(5 * size + sizeof(Rec))) == 1);
    close(fd);
  }
  LogWriter w(d.path, 'A', 65536);
  CHECK(w.seq() == 5);
  for (int i = 6; i <= 20; i++) add(w, book(200, i));
  bool told = false;
  try {
    for (int i = 0; i < 300 && !told; i++, usleep(1000)) CHECK(!r.next(x, p));
  } catch (const std::runtime_error&) {
    told = true;
  }
  CHECK(told);
  for (int i = 0; i < 300; i++, usleep(1000))  // One that had not got that far simply goes on.
    while (behind.next(x, p)) {
    }
  CHECK(behind.seq() == 20);
  return 0;
}

// A hole further back than recovery looks. The recorder carries on, because new
// messages matter more, and every reader that comes to the hole says so.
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
// writes new records there, with the same numbers. The checkpoint knows the CRC
// of the last record it used, so it can tell that this is another log now.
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
    checkpoint::save(path, *s, {ra.place(), {}});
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
  auto state = std::make_unique<State>();
  std::array<Place, 2> at{};
  CHECK(!checkpoint::restore(d.path, *state, at));
  CHECK(at[0].seq == 0 && state->side[0].seq == 0);  // Read it all again instead.
  return 0;
}

// The same accident with sizes that do not match. The old position now lands
// inside a tick, on a field that is always zero for real feeds, and zero means
// "nothing yet". A reader must not wait there for ever.
int checkpoint_inside_a_record() {
  Dir d;
  size_t size = record_size(u32(book(100, 1).size()));
  Place before;
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 1; i <= 10; i++) add(w, book(100 + i, i));
    LogReader r(d.path, 'A');
    Rec x;
    const char* p;
    while (r.next(x, p)) {
    }
    before = r.place();  // What a checkpoint remembers.
  }
  zero(log_path(d.path, 'A', 1), 5 * size, 5 * size);
  LogWriter w(d.path, 'A', 65536);
  for (int i = 0; i < 200; i++) w.add(mark(Tick, 12345), nullptr);
  LogReader r(d.path, 'A', before);
  Rec x;
  const char* p;
  try {
    r.next(x, p);
  } catch (const std::runtime_error&) {
    return 0;
  }
  fprintf(stderr, "  it did not notice\n");
  return 1;
}

// ---- Reboots. The clock starts again near zero and the logs do not.

// The first recorder back has times far below the other log's last record. Its
// live copy must win all the same, because the other is from an earlier start.
int reboot_prefers_dead_copy() {
  State s;
  const i64 before = 900'000 * kOne * 10, after = 60 * kOne * 10;  // Ten days up, then one minute.
  for (int side = 0; side < 2; side++) feed(s, side, 1, book(100, 1), kBitstampBtc, before);
  // Recorder A is back and has a new book. Recorder B is not back yet.
  Rec open = mark(Open, after, 1);
  open.seq = 2;
  s.apply(0, open, "");
  CHECK(s.quote(0).venues == 0);  // A knows nothing yet, and what B knows is from yesterday.
  feed(s, 0, 3, book(500, 2), kBitstampBtc, after);
  Quote q = s.quote(0);
  if (q.bid != 500 * kOne) fprintf(stderr, "  bid %lld from log %c, the live price is 500\n", (long long)(q.bid / kOne), char('A' + q.from[Bitstamp]));
  CHECK(q.bid == 500 * kOne && q.from[Bitstamp] == 0);
  return 0;
}

// The same with the real programs. Every file says "yesterday" but the first
// recorder back, which has no feed yet. No price is right, and none is shown.
int reboot_with_real_programs() {
  Dir d;
  const i64 boot = boot_number(d.path);
  CHECK(boot_number(d.path) == boot);  // The same for everyone until the machine starts again.
  for (char name : {'A', 'B'}) {
    LogWriter w(d.path, name, 1 << 20);
    w.add(mark(Open, now_ns() + 1'000'000'000'000, boot), nullptr);
    add(w, book(100, 1), kBitstampBtc, now_ns() + 1'000'000'000'000);
  }
  spill(d.path + "/boot", "another-start-of-this-machine " + std::to_string(boot + 1'000'000) + "\n");
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  auto view = [&] { return output("tool view --dir " + d.path); };
  CHECK(until([&] { return view().find("\"seq\":[2,2]") != std::string::npos; }));
  auto v = view();
  CHECK(field(v, "ready") == 0);  // Nothing was heard since the machine started.
  pid_t r = start({"recorder", "--dir", d.path, "--name", "A", "--port", d.path + "/feed", "--file-mb", "1"});
  until([&] { return field(v = view(), "ready") == 1; });
  end(e, SIGTERM);
  end(r, SIGKILL);
  CHECK(boot_number(d.path) == boot + 1'000'001);  // Up by one, though the time of day is behind it.
  if (field(v, "venues") > 0) fprintf(stderr, "  ready %g, bid %g from before the reboot\n", field(v, "ready"), field(v, "bid"));
  CHECK(field(v, "ready") == 1 && field(v, "venues") == 0);
  return 0;
}

// The board file outlives the engine. After a reboot its heartbeat is in the
// future, so a dead engine's age would pass any "age < limit" test.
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
  CHECK(field(v, "ready") == 0 && age > 1000);
  return 0;
}

// ---- Dead recorders.

// A recorder killed and restarted while the feed is down writes ticks, and ticks
// make its side look alive. So it must first say that its old books are gone.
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

// Only log A has this market. A dies. B's ticks prove A is stale, and although a
// tick changes no asset, the old answer must come down.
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
  CHECK(field(v, "ready") == 0);
  return 0;
}

// Bitfinex sends no time, so both copies tie. A's copy of that market stopped
// and B's did not, and B must win.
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

// Two logs exist so that one can fail. A record in A goes bad under a running
// engine, or while none is running. B is perfect, so prices go on, and a replay
// gives the same answers, with and without A.
int one_damaged_log(bool live) {
  Dir d;
  LogWriter b(d.path, 'B', 1 << 20);
  const std::string hello = R"({"event":"subscribed","channel":"book","chanId":7,"symbol":"tBTCUSD"})", best = "[7,[[300,1,5],[301,1,-5]],1]";
  const size_t first = record_size(u32(hello.size())) + record_size(u32(best.size())), size = record_size(u32(book(100, 1).size()));
  {
    LogWriter a(d.path, 'A', 1 << 20);
    add(a, hello, kBitfinexBtc, now_ns());
    add(a, best, kBitfinexBtc, now_ns());  // The best price, and only A has it. It must go when A does.
    add(a, book(100, 1), kBitstampBtc, now_ns());
    add(a, book(100, 2), kBitstampBtc, now_ns());
  }
  auto engine = [&] {
    pid_t pid = start({"engine", "--dir", d.path, "--audit-every", "1"});
    usleep(300'000);
    return pid;
  };
  pid_t e = live ? engine() : 0;
  auto path = log_path(d.path, 'A', 1);
  auto s = slurp(path);
  int fd = open(path.c_str(), O_RDWR);
  if (live) {  // One more record, whose payload was damaged on its way in.
    Rec r;
    memcpy(&r, s.data() + first + size, sizeof r);
    r.seq = 5, r.head = head_crc(r);
    std::string whole(reinterpret_cast<const char*>(&r), sizeof r);
    CHECK(pwrite(fd, whole.data() + 8, whole.size() - 8, off_t(first + size * 2 + 8)) > 0 && pwrite(fd, whole.data(), 8, off_t(first + size * 2)) == 8);
  } else {
    CHECK(pwrite(fd, "?", 1, off_t(first + size + sizeof(Rec) + 3)) == 1);
    e = engine();
  }
  close(fd);
  for (int i = 0; i < 30; i++) add(b, book(200 + i, 3 + i), kBitstampBtc, now_ns()), usleep(10'000);
  std::string v;
  until([&] { return field(v = output("tool view --dir " + d.path), "bid") == 229; });
  bool up = alive(e);
  if (up) end(e, SIGTERM);
  CHECK(up && field(v, "bid") == 229 && v.find("\"damaged\":[1,0]") != std::string::npos);
  v = output("tool verify --dir " + d.path);
  CHECK(field(v, "answers_checked") > 20 && field(v, "answers_wrong") == 0);
  CHECK(v.find("\"damaged\":[1,0]") != std::string::npos);
  return 0;
}
int one_damaged_log_at_start() { return one_damaged_log(false); }
int one_damaged_log_live() { return one_damaged_log(true); }

// ---- Disks.

// The disk was full for a moment when the next file was being made. By the time
// that file is needed there is plenty of room, and the old error means nothing.
void room_for_files(bool yes) {  // Without it, no file can be made or grown.
  static rlimit was = [] {
    rlimit l;
    getrlimit(RLIMIT_FSIZE, &l);
    signal(SIGXFSZ, SIG_IGN);
    return l;
  }();
  rlimit l{yes ? was.rlim_cur : 512, was.rlim_max};
  setrlimit(RLIMIT_FSIZE, &l);
}
int full_disk_that_recovered() {
  Dir d;
  { LogWriter w(d.path, 'A', 4096); }
  std::filesystem::remove(log_path(d.path, 'A', 2));
  room_for_files(false);
  LogWriter w(d.path, 'A', 4096);
  usleep(200'000);
  room_for_files(true);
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

// A full disk is reported while there are still files to spare, long before one
// is needed, and the recorder keeps trying by itself.
int full_disk_is_reported_early() {
  Dir d;
  auto out = d.path + "/said";
  fflush(stderr);
  int real = dup(2), fake = open(out.c_str(), O_WRONLY | O_CREAT, 0644);
  dup2(fake, 2);
  {
    LogWriter w(d.path, 'A', 4096);
    room_for_files(false);
    for (int i = 0; i < 100; i++) w.tidy(), usleep(1000);
    room_for_files(true);
    for (int i = 0; i < 1500; i++) w.tidy(), usleep(1000);
  }
  dup2(real, 2);
  close(real), close(fake);
  auto said = slurp(out);
  CHECK(said.find("Will keep trying") != std::string::npos && said.find("at last") != std::string::npos);
  CHECK(std::filesystem::exists(log_path(d.path, 'A', 4)));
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
    CHECK(up && bytes % sizeof(Quote) == 0);
    return 0;
  }
  spill(d.path + "/audit", "half an answer", "ab");  // As an engine killed while writing leaves it.
  CHECK(run(0, 1000));  // Restarted with room.
  auto v = output("tool verify --dir " + d.path);
  if (field(v, "answers_wrong") != 0)
    fprintf(stderr, "  audit was cut at %zu bytes (%zu past a whole answer): %g of %g answers now read as wrong\n", bytes,
            bytes % sizeof(Quote), field(v, "answers_wrong"), field(v, "answers_checked"));
  CHECK(field(v, "answers_wrong") == 0);
  return 0;
}
int full_disk_stops_engine() { return torn_audit(true); }
int full_disk_stops_checkpoints() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  add(a, book(100, 1));
  auto run = [&](rlim_t limit) {
    pid_t pid = start({"tool", "checkpoint", "--every-ms", "20", "--dir", d.path}, limit);
    usleep(300'000);
    bool up = alive(pid);
    end(pid, SIGTERM);
    return up;
  };
  CHECK(run(0));
  auto good = slurp(d.path + "/checkpoint");
  add(a, book(200, 2));
  CHECK(run(100) && good.size() > 1000 && slurp(d.path + "/checkpoint") == good);  // The old one is still there.
  CHECK(run(0) && slurp(d.path + "/checkpoint") != good);
  return 0;
}
int full_disk_tears_audit() { return torn_audit(false); }

// A file that somebody deleted must not look like a log with nothing in it yet.
int old_files_deleted() {
  Dir d;
  LogWriter w(d.path, 'A', 4096);
  for (int i = 0; i < 100; i++) add(w, book(100, 1));
  for (u64 gone : {4, 1}) {
    std::filesystem::remove(log_path(d.path, 'A', gone));
    LogReader r(d.path, 'A');
    Rec x;
    const char* p;
    std::string why;
    try {
      while (r.next(x, p)) {
      }
    } catch (const std::runtime_error& e) {
      why = e.what();
    }
    CHECK(why.find("missing") != std::string::npos);
  }
  return 0;
}

// Months of logs do not fit (42 GB a day each at the recorded rate). Pruning
// deletes only what the checkpoint covers. Everything still works after it:
// recorders, a restart with or without the checkpoint, and the proof.
int pruned_logs() {
  Dir d;
  auto a = std::make_unique<LogWriter>(d.path, 'A', 4096), b = std::make_unique<LogWriter>(d.path, 'B', 4096);
  int n = 0;
  auto write_some = [&] {
    for (int i = 0; i < 200; i++, n++) {
      for (auto* w : {&*a, &*b}) {
        auto text = book(100 + n % 50, n + 1);
        Rec r = rec(text.size(), kBitstampBtc, Bitstamp, now_ns());
        r.src = u64(n) + 1;
        if (n != 150 || w == &*a) w->add(r, text.data());  // B misses one.
      }
      if (n % 10 == 0) usleep(1000);
    }
  };
  auto run = [&](std::vector<std::string> more) {
    pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
    usleep(200'000);
    write_some();
    usleep(200'000);
    bool up = alive(e);
    end(e, SIGTERM);
    for (auto& m : more) std::filesystem::remove(d.path + "/" + m);
    return up;
  };
  CHECK(output("tool prune --dir " + d.path).empty());  // No checkpoint, so it must refuse.
  for (int round = 0; round < 3; round++) {
    CHECK(run({}));
    pid_t c = start({"tool", "checkpoint", "--every-ms", "50", "--dir", d.path});
    usleep(400'000);
    end(c, SIGKILL);
    auto before = log_files(d.path, 'A').size();
    CHECK(field(output("tool prune --dir " + d.path), "deleted") > 0);
    CHECK(log_files(d.path, 'A').size() < before && log_files(d.path, 'A').front() > 1);
    a.reset(), b.reset();  // The recorders restart too.
    a = std::make_unique<LogWriter>(d.path, 'A', 4096), b = std::make_unique<LogWriter>(d.path, 'B', 4096);
    CHECK(a->seq() == u64(n) && b->seq() == u64(n) - 1);
    CHECK(run({"checkpoint"}));  // And the engine without its checkpoint, from the base.
    auto v = output("tool verify --dir " + d.path);
    if (field(v, "answers_wrong") != 0 || field(v, "missing") != 0) fprintf(stderr, "  %s\n", v.substr(0, 250).c_str());
    CHECK(field(v, "answers_wrong") == 0 && field(v, "answers_checked") > 10 && field(v, "answers_too_old") > 0);
    CHECK(field(v, "missing") == 0 && field(v, "messages") == n);
  }
  // A log lost from under its base is reported, and the other one still works.
  std::filesystem::remove(log_path(d.path, 'A', log_files(d.path, 'A').front()));
  CHECK(run({}));
  CHECK(output("tool verify --dir " + d.path).find("\"damaged\":[1,0]") != std::string::npos);
  return 0;
}

// ---- A feed program that is frozen, not dead.

// connect() would wait as long as the system cares to when the other end accepts
// nobody. The recorder must go on ticking.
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

// A slip in an option must not run something else than was asked for, or destroy
// a file.
int wrong_options() {
  Dir d;
  auto refused = [&](std::vector<std::string> args) {
    pid_t pid = start(args);
    return until([&] { return !alive(pid); });
  };
  CHECK(refused({"recorder", "--dir", d.path, "--name", "A", "--port", "1", "--spin", "on"}));
  CHECK(refused({"engine", "--dir", d.path, "--checkpoint", "true"}));
  CHECK(refused({"exchange", "--spin", "1", "--port", d.path + "/feed"}));
  spill(d.path + "/notes.txt", "keep me");
  CHECK(refused({"exchange", "--port", d.path + "/notes.txt"}) && slurp(d.path + "/notes.txt") == "keep me");
  pid_t one = start({"exchange", "--port", d.path + "/feed"});
  CHECK(until([&] { return std::filesystem::exists(d.path + "/feed"); }));
  usleep(200'000);
  CHECK(refused({"exchange", "--port", d.path + "/feed"}) && alive(one));  // In use, as TCP would say.
  end(one, SIGKILL);
  one = start({"exchange", "--port", d.path + "/feed"});  // Left behind by a killed run, so it can be taken.
  usleep(200'000);
  bool up = alive(one);
  end(one, SIGKILL);
  CHECK(up);
  return 0;
}

// ---- Two of one program, and kills at any moment.

int only_one_of_each() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  a.add(mark(Open, now_ns()), nullptr);
  for (std::vector<std::string> what : {std::vector<std::string>{"engine"}, {"tool", "checkpoint"}}) {
    what.insert(what.end(), {"--dir", d.path});
    pid_t one = start(what);
    usleep(300'000);
    pid_t two = start(what);
    CHECK(until([&] { return !alive(two); }) && alive(one));
    end(one, SIGKILL);
    one = start(what);  // A killed one leaves nothing in the way.
    usleep(300'000);
    bool up = alive(one);
    end(one, SIGTERM);
    CHECK(up);
  }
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

// Killed just after closing a file, and again while the first record of the next
// one, a huge one, was being written. The count must not start again.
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
  zero(log_path(d.path, 'A', 2), 0, 8);  // Killed again before that record was finished.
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
  printf("     (400 kills, %llu records, %llu files)\n", (unsigned long long)seen, (unsigned long long)r.place().file);
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  std::string me = argv[0];
  programs = me.find('/') == std::string::npos ? "." : me.substr(0, me.rfind('/'));
  int bad = 0;
  for (auto [name, test] : std::initializer_list<std::pair<const char*, int (*)()>>{
           {"a lost page is reported and kept", power_cut_hole},
           {"a hole in the last file but one is cut there", power_cut_previous_file},
           {"a hole in an older file stops readers", power_cut_older_file},
           {"a reader past a cut is told", reader_past_the_cut},
           {"a checkpoint must fit its log", checkpoint_ahead_of_log},
           {"a reader never resumes inside a record", checkpoint_inside_a_record},
           {"a live copy beats one from before a reboot", reboot_prefers_dead_copy},
           {"no price from before a reboot is shown", reboot_with_real_programs},
           {"a board from before a reboot is not believed", reboot_board_looks_alive},
           {"a restarted recorder drops its old books", restart_while_feed_is_down},
           {"a dead recorder's prices leave the board", dead_copy_stays_on_the_board},
           {"with no recorder the engine is not ready", both_recorders_dead},
           {"a copy that missed a message loses", copies_disagree_without_a_stamp},
           {"one damaged log leaves the other serving", one_damaged_log_at_start},
           {"a log damaged while running does too", one_damaged_log_live},
           {"a past disk error stops nothing", full_disk_that_recovered},
           {"a full disk is reported early and retried", full_disk_is_reported_early},
           {"a full disk does not stop prices", full_disk_stops_engine},
           {"nor the checkpoint program", full_disk_stops_checkpoints},
           {"half an answer never shifts the rest", full_disk_tears_audit},
           {"a missing file is noticed", old_files_deleted},
           {"pruned logs still restart and verify", pruned_logs},
           {"a frozen feed does not freeze the recorder", frozen_feed_program},
           {"a wrong option is refused", wrong_options},
           {"only one engine and one checkpoint program", only_one_of_each},
           {"two writers would tear an answer", two_writers_tear_a_slot},
           {"a huge first record keeps the count", huge_record_first},
           {"400 random kills lose nothing", random_kills}}) {
    if (argc > 1 && argv[1] != std::string(name)) continue;
    int r = 1;
    try {
      r = test();
    } catch (const std::exception& e) {
      fprintf(stderr, "  %s\n", e.what());
    }
    for (pid_t pid : std::exchange(started, {})) end(pid, SIGKILL);
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    fflush(stdout);
    bad += r;
  }
  return bad != 0;
}
