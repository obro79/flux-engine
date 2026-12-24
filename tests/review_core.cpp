// Written by a reviewer against d2ad887. The first group fails on that commit. The
// second group passes there, and is here because the other tests all still passed
// when the bug it is about was planted.
//
//     make all build/review_core && build/review_core
//     build/review_core "a repaired log is read on"
#include <signal.h>
#include <sys/wait.h>

#include <thread>

#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)

namespace {
std::string programs;
struct Dir {
  std::string path;
  Dir() {
    char t[] = "/tmp/flux-review-XXXXXX";
    path = mkdtemp(t);
  }
  ~Dir() { std::filesystem::remove_all(path); }
};
std::string book(int price, int micros) {
  char b[256];
  snprintf(b, sizeof b,
           "{\"data\":{\"timestamp\":\"1\",\"microtimestamp\":\"%06d\",\"bids\":[[\"%05d\",\"5\"]],\"asks\":[[\"%05d\",\"5\"]]},"
           "\"event\":\"data\"}",
           micros, price, price + 1);
  return b;
}
void add(LogWriter& w, const std::string& text, int asset = 0, i64 t = now_ns()) {
  Rec r{};
  r.len = u32(text.size()), r.stream = u16(Bitstamp * kAssets + asset), r.kind = Frame, r.fmt = Bitstamp, r.t = t;
  w.add(r, text.data());
}
Rec mark(Kind kind) {
  Rec r{};
  r.stream = kAll, r.kind = kind, r.t = now_ns();
  return r;
}
void flip(const std::string& path, size_t at) {  // One bit of a file, as a bad disk would.
  int fd = open(path.c_str(), O_RDWR);
  char c;
  if (pread(fd, &c, 1, off_t(at)) == 1) c ^= 1, pwrite(fd, &c, 1, off_t(at));
  close(fd);
}
void zero(const std::string& path, size_t at, size_t n) {  // What a page that never reached the disk reads as.
  int fd = open(path.c_str(), O_RDWR);
  std::string zeros(n, 0);
  pwrite(fd, zeros.data(), n, off_t(at));
  close(fd);
}
std::vector<pid_t> started;
pid_t start(std::vector<std::string> args) {
  args[0] = programs + "/" + args[0];
  pid_t pid = fork();
  if (pid) return started.push_back(pid), pid;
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
bool until(F test) {
  for (i64 end = now_ns() + 5'000'000'000; now_ns() < end; usleep(10'000))
    if (test()) return true;
  return false;
}
std::string output(const std::string& command, int* code = nullptr) {
  std::string s;
  FILE* f = popen((programs + "/" + command).c_str(), "r");
  char b[4096];
  for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
  int c = pclose(f);
  if (code) *code = WEXITSTATUS(c);
  return s;
}
double field(const std::string& json, const std::string& name) {
  auto at = json.find("\"" + name + "\":");
  return at == std::string::npos ? -1e99 : strtod(json.c_str() + at + name.size() + 3, nullptr);
}
const size_t kSize = record_size(u32(book(100, 1).size()));

// A reader looks at the next file early. A repair then renames that file. The
// reader finds its own place again, but still holds the renamed one, sees that it
// is in use, and calls a perfectly repaired log damaged.
int repaired_log_is_read_on() {
  Dir d;
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 1; i <= 3; i++) add(w, book(100, i));
    until([&] { return std::filesystem::exists(log_path(d.path, 'A', 2)); });
    while (r.next(x, p)) {
    }  // Caught up at record 3, and file 2 is looked at early.
    for (int i = 4; i <= 25; i++) add(w, book(100, i));  // The reader is slow for a moment. File 2 is in use now.
  }
  flip(log_path(d.path, 'A', 1), 6 * kSize + sizeof(Rec));
  LogWriter w(d.path, 'A', 4096);
  CHECK(w.seq() == 6);
  for (int i = 7; i <= 10; i++) add(w, book(200, i));
  std::string why;
  try {
    for (int i = 0; i < 300; i++, usleep(1000))
      while (r.next(x, p)) {
      }
  } catch (const std::exception& e) {
    why = e.what();
  }
  LogReader fresh(d.path, 'A');
  while (fresh.next(x, p)) {
  }
  CHECK(fresh.seq() == 10);  // There is nothing wrong with the log.
  if (!why.empty()) fprintf(stderr, "  %s\n", why.c_str());
  CHECK(why.empty() && r.seq() == 10);
  return 0;
}

// A file whose size never reached the disk, or that cannot be opened, is not
// "the next file is not there yet": later ones are in use.
int file_that_cannot_be_read(bool empty) {
  Dir d;
  {
    LogWriter a(d.path, 'A', 4096), b(d.path, 'B', 4096);
    for (int i = 1; i <= 100; i++) add(a, book(100, i)), add(b, book(100, i));
  }
  for (char name : {'A', 'B'}) {
    auto path = log_path(d.path, name, 2);
    if (empty)
      std::filesystem::resize_file(path, 0);
    else
      chmod(path.c_str(), 0);
  }
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  bool told = false;
  try {
    while (r.next(x, p)) {
    }
  } catch (const std::exception&) {
    told = true;
  }
  int code = 0;
  auto v = output("tool verify --dir " + d.path, &code);
  if (!told) fprintf(stderr, "  reader stopped at %llu of 100 and says it is caught up. verify exits %d: %s\n", (unsigned long long)r.seq(), code, v.substr(0, 200).c_str());
  CHECK(told && code);
  return 0;
}
int file_of_no_size() { return file_that_cannot_be_read(true); }
int file_without_permission() { return file_that_cannot_be_read(false); }

// The engine is behind for a moment, here because it is stopped. The checkpoint
// is newer than it is, and prune deletes what it still has to read.
int prune_under_a_slow_engine() {
  Dir d;
  LogWriter a(d.path, 'A', 4096), b(d.path, 'B', 4096);
  auto both = [&](int from, int n) {
    for (int i = from; i < from + n; i++) add(a, book(100, i)), add(b, book(100, i)), usleep(200);
  };
  Rec open = mark(Open);
  open.sent = boot_number(d.path);
  a.add(open, nullptr), b.add(open, nullptr);
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  both(1, 50);
  CHECK(until([&] { return field(output("tool view --dir " + d.path), "ready") == 1; }));
  kill(e, SIGSTOP);
  both(51, 200);
  pid_t c = start({"tool", "checkpoint", "--every-ms", "20", "--dir", d.path});
  usleep(400'000);
  end(c, SIGTERM);
  CHECK(field(output("tool prune --dir " + d.path), "deleted") > 0);
  kill(e, SIGCONT);
  both(251, 200);
  usleep(300'000);
  bool up = alive(e);
  if (!up) fprintf(stderr, "  the engine stopped: a pruned file it had not read yet counts as damage in both logs\n");
  end(e, SIGTERM);
  CHECK(up);
  return 0;
}

// An engine killed with kill -9 cannot take back its ready flag. The view knows
// the heartbeat is old, and still prints ready.
int killed_engine_is_not_ready() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  Rec open = mark(Open);
  open.sent = boot_number(d.path);
  a.add(open, nullptr), b.add(open, nullptr);
  add(a, book(100, 1)), add(b, book(100, 1));
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  std::string v;
  CHECK(until([&] {
    a.add(mark(Tick), nullptr), b.add(mark(Tick), nullptr);
    return field(v = output("tool view --dir " + d.path), "ready") == 1;
  }));
  end(e, SIGKILL);
  sleep(3);
  v = output("tool view --dir " + d.path);
  if (field(v, "ready") == 1)
    fprintf(stderr, "  dead for %.0f ms, records %.0f ms old, yet ready 1 and bid %g\n", field(v, "engine_age_ms"), field(v, "feed_age_ms"), field(v, "bid"));
  CHECK(field(v, "ready") == 0);
  return 0;
}

// Five coins are for sale and the standard order is ten. The view gives the cost
// of five as the cost of the order.
int part_of_an_order_says_so() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  add(a, book(100, 1), 1);  // ETH: the order is 10, and the book holds 5 at 101.
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  std::string v, eth;
  CHECK(until([&] {
    v = output("tool view --dir " + d.path);
    auto at = v.find("{\"asset\":\"ETH\"");
    return at != std::string::npos && field(eth = v.substr(at, v.find('}', at) - at + 1), "venues") == 1;
  }));
  end(e, SIGTERM);
  if (eth.find("filled") == std::string::npos) fprintf(stderr, "  10 ETH at 101 is 1010, and only 5 can be had: %s\n", eth.c_str());
  CHECK(eth.find("filled") != std::string::npos);
  return 0;
}

// Right answers were published up to record 100. Then record 90 goes bad, the
// recorder cuts there and goes on. The numbers after 90 now mean other records.
int answers_before_a_cut() {
  Dir d;
  {
    LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
    pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
    until([&] { return output("tool view --dir " + d.path).size() > 10; });
    for (int i = 1; i <= 100; i++) add(a, book(100 + i, i)), usleep(3000);
    usleep(300'000);
    end(e, SIGTERM);
  }
  CHECK(field(output("tool verify --dir " + d.path), "answers_wrong") == 0);
  flip(log_path(d.path, 'A', 1), 90 * kSize + sizeof(Rec) + 3);
  {
    LogWriter a(d.path, 'A', 1 << 20);
    CHECK(a.seq() == 90 && !a.damage().empty());
    for (int i = 91; i <= 120; i++) add(a, book(300 + i, i));
  }
  auto v = output("tool verify --dir " + d.path);
  if (field(v, "answers_wrong") > 0) fprintf(stderr, "  %g of %g answers now read as wrong, and nothing mentions a cut: %s\n", field(v, "answers_wrong"), field(v, "answers_checked"), v.substr(0, 230).c_str());
  CHECK(field(v, "answers_wrong") == 0);
  return 0;
}

// The recorder repairs a log while an engine is rebuilding. One thread has read
// past the damage, which was in a payload that is not its own, and the other one
// opens the repaired file. Their books must not be put together.
int rebuild_across_a_repair() {
  int mixed = 0, noticed = 0, whole = 0;
  const int rounds = 25, n = 200'000, damaged = n - 200;
  // Nearly everything is ETH, so the thread that owns it is far behind the other one.
  auto asset = [](int i) { return i % 20 ? 1 : i / 20 % 12; };
  for (int round = 0; round < rounds; round++) {
    Dir d;
    Place at;
    {
      LogWriter w(d.path, 'A', 1 << 20), b(d.path, 'B', 4096);
      LogReader r(d.path, 'A');
      Rec x;
      const char* p;
      for (int i = 1; i <= n; i++) {
        add(w, book(100, i), asset(i), i);
        if (i % 1000 == 0) w.tidy();
        if (r.next(x, p) && i == damaged + 1) at = r.place();
      }
    }
    flip(log_path(d.path, 'A', at.file), at.offset + sizeof(Rec) + 3);
    State state;
    std::array<Place, 2> place{};
    std::array<std::string, 2> wrong;
    std::thread t([&] { wrong = rebuild(d.path, state, place, 2); });
    usleep(useconds_t(round * 2000));
    {
      LogWriter w(d.path, 'A', 1 << 20);
      for (int i = int(w.seq()) + 1; i <= n + 100; i++) add(w, book(500, i), asset(i), i);
      t.join();
    }
    // A worker goes on from this place, and that would be the last chance to notice.
    if (!wrong[0].empty() || !checkpoint::fits(d.path, 0, place[0])) {
      noticed++;
      continue;
    }
    State truth;
    LogReader r(d.path, 'A');
    Rec x;
    const char* p;
    while (truth.side[0].seq < state.side[0].seq && r.next(x, p)) truth.apply(0, x, p);
    int differ = 0;
    for (int k = 0; k < kAssets; k++) {
      if (truth.quote(k) == state.quote(k)) continue;
      if (!mixed && !differ++)
        fprintf(stderr, "  %s at record %llu: bid %lld, but one plain reader gets %lld\n", kAssetName[size_t(k)], (unsigned long long)state.side[0].seq,
                (long long)(state.quote(k).bid / kOne), (long long)(truth.quote(k).bid / kOne));
      differ++;
    }
    mixed += differ > 0, whole += !differ;
  }
  fprintf(stderr, "  %d rebuilds: %d right, %d noticed the repair, %d put two different logs together without a word\n", rounds, whole, noticed, mixed);
  CHECK(!mixed);
  return 0;
}

// The same with the real programs: engine and recorder are started together,
// as a supervisor does. The recorder has no feed yet. It writes that every book
// is gone, so no price of its log may be shown.
int start_together(bool power_cut) {
  int shown = 0, wrong = 0;
  const int rounds = 25, n = 200'000;
  auto asset = [](int i) { return i % 20 ? 1 : i / 20 % 12; };
  for (int round = 0; round < rounds; round++) {
    Dir d;
    Place at;
    const i64 boot = boot_number(d.path);
    {
      LogWriter w(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
      LogReader r(d.path, 'A');
      Rec x, open = mark(Open);
      const char* p;
      open.sent = boot;
      w.add(open, nullptr), b.add(open, nullptr);
      for (int i = 1; i <= n; i++) {
        add(w, book(100, i), asset(i));
        if (i % 1000 == 0) w.tidy();
        if (r.next(x, p) && i == n - 200) at = r.place();
      }
    }
    if (power_cut)  // A page that never reached the disk, instead of one bad bit.
      zero(log_path(d.path, 'A', at.file), at.offset, 4096);
    else
      flip(log_path(d.path, 'A', at.file), at.offset + sizeof(Rec) + 3);
    if (power_cut) {  // So the machine has started again since, and every time in the log is from before.
      FILE* f = fopen((d.path + "/boot").c_str(), "wb");
      fprintf(f, "an-earlier-start-of-this-machine %lld\n", (long long)boot);
      fclose(f);
    }
    pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
    usleep(useconds_t(round * 1500));
    pid_t r = start({"recorder", "--dir", d.path, "--name", "A", "--port", d.path + "/feed", "--file-mb", "1"});
    std::string v;
    until([&] { return field(v = output("tool view --dir " + d.path), "ready") == 1; });
    usleep(300'000);  // Long enough to have read all the recorder said.
    v = output("tool view --dir " + d.path);
    if (field(v, "ready") == 1 && v.find("\"bid\":100.") != std::string::npos) {
      if (!shown++) fprintf(stderr, "  ready, with a bid from a log that says it has none: %s\n", v.substr(0, 330).c_str());
    }
    end(e, SIGTERM), end(r, SIGKILL);
    wrong += field(output("tool verify --dir " + d.path), "answers_wrong") > 0;
  }
  fprintf(stderr, "  %d of %d starts showed dead prices as ready. verify found wrong answers after %d\n", shown, rounds, wrong);
  CHECK(!shown && !wrong);
  return 0;
}
int start_together_bad_bit() { return start_together(false); }
int start_together_lost_page() { return start_together(true); }

// ---- Guards. Each passes today, and nothing else noticed when its bug was planted.

// The view speaks for all workers. One that is behind, or that lost a log, counts.
int view_speaks_for_every_worker() {
  Dir d;
  Shared<Board> board(d.path + "/board", true);
  board->boot = boot_number(d.path);
  board->workers = 3;
  for (size_t bad = 0; bad < 3; bad++) {
    for (size_t i = 0; i < 3; i++) {
      Status s{};
      s.at = s.last[0] = s.last[1] = now_ns();
      s.ready = i != bad;
      s.gone[1] = i == bad;
      board->worker[i].status.write(s);
    }
    auto v = output("tool view --dir " + d.path);
    CHECK(field(v, "ready") == 0 && v.find("\"damaged\":[0,1]") != std::string::npos);
  }
  return 0;
}

// An engine that was asked to stop leaves its prices behind, and must not vouch for them.
int stopped_engine_is_not_ready() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  Rec open = mark(Open);
  open.sent = boot_number(d.path);
  a.add(open, nullptr), b.add(open, nullptr);
  add(a, book(100, 1));
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  CHECK(until([&] {
    a.add(mark(Tick), nullptr);
    return field(output("tool view --dir " + d.path), "ready") == 1;
  }));
  end(e, SIGTERM);
  CHECK(field(output("tool view --dir " + d.path), "ready") == 0);
  return 0;
}

// Scripts look at how verify ends, not at what it prints.
int verify_fails_on_damage() {
  for (bool hole : {false, true}) {
    Dir d;
    {
      LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
      for (int i = 1; i <= 50; i++) add(a, book(100, i)), add(b, book(100, i));
    }
    int code = -1;
    output("tool verify --dir " + d.path, &code);
    CHECK(code == 0);
    if (hole) {  // A lost page in the newest file. Only a look past the end shows it.
      zero(log_path(d.path, 'A', 1), 20 * kSize, 4 * kSize);
    } else {
      flip(log_path(d.path, 'A', 1), 20 * kSize + sizeof(Rec));
    }
    auto v = output("tool verify --dir " + d.path, &code);
    CHECK(code != 0 && v.find("\"damaged\":[1,0]") != std::string::npos);
  }
  return 0;
}

// Log A was pruned and is damaged after that. The engine answers from B alone.
// The replay must not bring back A's books from the base.
int damage_after_a_prune() {
  Dir d;
  Place at;
  {
    LogWriter a(d.path, 'A', 4096), b(d.path, 'B', 4096);
    LogReader r(d.path, 'A');
    Rec x;
    const char* p;
    auto both = [&](int from) {
      for (int i = from; i < from + 100; i++) {
        add(a, book(100, i), 1);  // Only A has this market.
        add(a, book(100, i)), add(b, book(100, i));
        while (r.next(x, p)) {
        }
      }
    };
    both(1);
    pid_t c = start({"tool", "checkpoint", "--every-ms", "20", "--dir", d.path});
    usleep(300'000);
    end(c, SIGKILL);
    CHECK(field(output("tool prune --dir " + d.path), "deleted") > 0);
    both(101);
    at = r.place();
    std::filesystem::remove(d.path + "/checkpoint");
  }
  flip(log_path(d.path, 'A', at.file), at.offset + sizeof(Rec));
  LogWriter b(d.path, 'B', 4096);
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
  CHECK(until([&] { return output("tool view --dir " + d.path).find("\"damaged\":[1,0]") != std::string::npos; }));
  for (int i = 201; i < 230; i++) add(b, book(100, i)), usleep(1000);
  usleep(200'000);
  end(e, SIGTERM);
  auto v = output("tool verify --dir " + d.path);
  CHECK(field(v, "answers_checked") > 20 && field(v, "answers_wrong") == 0);
  return 0;
}

// The checkpoint describes records that the repaired log no longer has. Deleting
// what came before it would leave no way to start.
int prune_wants_a_checkpoint_that_fits() {
  Dir d;
  {
    LogWriter a(d.path, 'A', 4096), b(d.path, 'B', 4096);
    for (int i = 1; i <= 100; i++) add(a, book(100, i)), add(b, book(100, i));
    pid_t c = start({"tool", "checkpoint", "--every-ms", "20", "--dir", d.path});
    usleep(300'000);
    end(c, SIGKILL);
  }
  auto last = log_files(d.path, 'A');
  std::erase_if(last, [&](u64 f) { return !more_after(map_log(log_path(d.path, 'A', f)), 0, 0); });
  flip(log_path(d.path, 'A', last.back()), sizeof(Rec) + 3);
  LogWriter a(d.path, 'A', 4096);
  CHECK(!a.damage().empty());
  for (int i = 0; i < 50; i++) add(a, book(200, 200 + i));
  CHECK(output("tool prune --dir " + d.path).empty());
  CHECK(log_files(d.path, 'A').front() == 1 && log_files(d.path, 'B').front() == 1);
  return 0;
}

// A reader is about to change file when the one it is in is cut and written
// again. With records of one size the numbers fit by chance, so only the file can tell.
int change_of_file_after_a_cut() {
  Dir d;
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  const u64 each = 4096 / kSize;
  {
    LogWriter w(d.path, 'A', 4096);
    for (u64 i = 1; i <= each + 1; i++) add(w, book(100, int(i)));
    while (r.seq() < each && r.next(x, p)) {
    }
  }
  CHECK(r.seq() == each);
  flip(log_path(d.path, 'A', 1), 5 * kSize + sizeof(Rec));
  LogWriter w(d.path, 'A', 4096);
  CHECK(w.seq() == 5);
  for (u64 i = 6; i <= each + 5; i++) add(w, book(500, int(i)));
  try {
    while (r.next(x, p)) {
    }
  } catch (const std::exception&) {
    return 0;
  }
  fprintf(stderr, "  it read on to record %llu of another history\n", (unsigned long long)r.seq());
  return 1;
}

// With both logs damaged there is nothing left to answer from.
int both_logs_damaged_stops() {
  Dir d;
  {
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    for (int i = 1; i <= 50; i++) add(a, book(100, i)), add(b, book(100, i));
  }
  for (char name : {'A', 'B'}) flip(log_path(d.path, name, 1), 20 * kSize + sizeof(Rec));
  pid_t e = start({"engine", "--dir", d.path});
  CHECK(until([&] { return !alive(e); }));
  CHECK(field(output("tool view --dir " + d.path), "ready") == 0);
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  std::string me = argv[0];
  programs = me.find('/') == std::string::npos ? "." : me.substr(0, me.rfind('/'));
  int bad = 0;
  for (auto [name, test] : std::initializer_list<std::pair<const char*, int (*)()>>{
           {"a repaired log is read on", repaired_log_is_read_on},
           {"a file of no size is noticed", file_of_no_size},
           {"a file that may not be opened is noticed", file_without_permission},
           {"prune does not stop a slow engine", prune_under_a_slow_engine},
           {"a killed engine is not ready", killed_engine_is_not_ready},
           {"part of an order says so", part_of_an_order_says_so},
           {"answers before a cut are not called wrong", answers_before_a_cut},
           {"a rebuild never joins two logs", rebuild_across_a_repair},
           {"engine and recorder start together, one bad bit", start_together_bad_bit},
           {"engine and recorder start together, a lost page", start_together_lost_page},
           {"guard: the view speaks for every worker", view_speaks_for_every_worker},
           {"guard: a stopped engine is not ready", stopped_engine_is_not_ready},
           {"guard: verify fails on damage", verify_fails_on_damage},
           {"guard: damage after a prune", damage_after_a_prune},
           {"guard: prune wants a checkpoint that fits", prune_wants_a_checkpoint_that_fits},
           {"guard: a change of file after a cut", change_of_file_after_a_cut},
           {"guard: both logs damaged stops the engine", both_logs_damaged_stops}}) {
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
