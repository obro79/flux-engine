// What must survive a power cut, a reboot, a full disk, a dead or frozen
// program and a kill at any moment. Each test is named after what it guarantees.
//
//     make all build/crashes && build/crashes            every test
//     build/crashes "one damaged log leaves the other serving"
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include <random>
#include <thread>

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
void hurt(const std::string& path, size_t at) {  // One bit of a file, as a bad disk would.
  FILE* f = fopen(path.c_str(), "r+b");
  fseek(f, long(at), SEEK_SET);
  int c = fgetc(f) ^ 1;
  fseek(f, long(at), SEEK_SET);
  fputc(c, f);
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
void live(LogWriter& w, int price, int n, int asset = 0) {  // Message `n` of a market that is alive now.
  auto text = book(price, n);
  Rec r = rec(text.size(), u16(kBitstampBtc + asset), Bitstamp, now_ns());
  r.src = u64(n);
  w.add(r, text.data());
}
const size_t kSize = record_size(u32(book(100, 1).size()));
// Root may open any file, whatever its mode says, and most containers run as root.
bool may_open_anything() {
  Dir d;
  const std::string path = d.path + "/closed";
  close(::open(path.c_str(), O_CREAT | O_WRONLY, 0));
  if (access(path.c_str(), R_OK)) return false;
  printf("     (run by root, so a file that may not be opened is not tested)\n");
  return true;
}
// Reads all there is. Returns what a reader has to say about it, if anything.
std::string read_on(LogReader& r) {
  Rec x;
  const char* p;
  try {
    while (r.next(x, p)) {
    }
    r.check_end();
  } catch (const std::exception& e) {
    return e.what();
  }
  return "";
}
std::string read_all(const std::string& dir, char name) {
  LogReader r(dir, name);
  return read_on(r);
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
pid_t start(std::vector<std::string> args, rlim_t file_limit = 0, const std::string& said = "") {
  args[0] = programs + "/" + args[0];
  pid_t pid = fork();
  if (pid) return started.push_back(pid), pid;
  if (file_limit) {
    rlimit l{file_limit, file_limit};
    setrlimit(RLIMIT_FSIZE, &l);
    signal(SIGXFSZ, SIG_IGN);  // A full disk is an error from write, not a signal.
  }
  if (!getenv("LOUD") && !freopen(said.empty() ? "/dev/null" : said.c_str(), "w", stderr)) _exit(127);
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
std::string output(const std::string& command, int* code = nullptr) {
  std::string s;
  FILE* f = popen((programs + "/" + command).c_str(), "r");
  char b[4096];
  for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
  int c = pclose(f);
  if (code) *code = WEXITSTATUS(c);
  return s;
}
std::string view(const Dir& d) { return output("tool view --dir " + d.path); }
std::string mend(const Dir& d, int* code) { return output("tool mend --name A --dir " + d.path + " 2>&1", code); }
bool has(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }
double field(const std::string& json, const std::string& name) {
  auto at = json.find("\"" + name + "\":");
  return at == std::string::npos ? -1e99 : strtod(json.c_str() + at + name.size() + 3, nullptr);
}

// Runs the checkpoint program for a moment. False if it did not stay up.
bool save_checkpoint(const Dir& d) {
  pid_t c = start({"tool", "checkpoint", "--every-ms", "20", "--dir", d.path});
  until([&] { return std::filesystem::exists(d.path + "/checkpoint") || !alive(c); });
  usleep(400'000);
  bool up = alive(c);
  end(c, SIGKILL);
  return up;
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
  CHECK(more_after(map_log(w.damage()), lost * size, lost));  // The other records are still in the copy.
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
  CHECK(!std::filesystem::exists(log_path(d.path, 'A', 5) + ".damaged"));  // Empty spare files are not evidence.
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

// The file in use is lost, or empty, or cannot be opened, while the spare ones after
// it are there. Readers say so. A recorder that restarts must not make a new one and
// use the same numbers again without a word.
int unreadable_file() {
  const bool root = may_open_anything();
  for (int how = 0; how < 4; how++) {
    if (how == 2 && root) continue;
    Dir d;
    u64 before = 0;
    {
      LogWriter w(d.path, 'A', 4096), b(d.path, 'B', 4096);
      for (int i = 1; i <= 100; i++) live(w, 100, i), live(b, 100, i);
      for (int i = 0; i < 200; i++) w.tidy(), usleep(1000);  // As the recorder does, so there are spare files.
      before = w.seq();
    }
    auto path = log_path(d.path, 'A', last_in_use(d.path, 'A'));
    if (how == 0) std::filesystem::remove(path);
    if (how == 1) std::filesystem::resize_file(path, 0);
    if (how == 2 && !geteuid()) continue;  // Root may read it anyway, so nothing is wrong with it.
    if (how == 2) chmod(path.c_str(), 0);
    if (how == 3)  // The spare ones are gone too, as if the disk had never heard of any of them.
      for (u64 i = last_in_use(d.path, 'A'), end = log_files(d.path, 'A').back(); i <= end; i++) std::filesystem::remove(log_path(d.path, 'A', i));
    CHECK(has(read_all(d.path, 'A'), "missing or cannot be read"));
    int code = 0;
    CHECK(has(output("tool verify --dir " + d.path, &code), "\"damaged\":[1,0]") && code);
    {
      Lock running(d.path, "A", "");  // As its recorder would have it. A restart puts this right.
      CHECK(has(mend(d, &code), "Restart recorder A") && code);
    }
    LogWriter w(d.path, 'A', 4096);
    CHECK(w.seq() < before && !w.damage().empty() && read_all(d.path, 'A').empty());
    if (how == 1 || how == 2) CHECK(std::filesystem::exists(path + ".damaged"));  // It was not empty for sure, so it is kept.
  }
  return 0;
}

// The end of one file and the first page of the next were lost, while later pages of
// that one were not. It looks like a spare file to whoever sees only its first word.
int file_with_a_lost_first_page() {
  Dir d;
  std::string text(4096 - sizeof(Rec), 'x');
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 0; i < 22; i++) w.add(rec(text.size()), text.data());  // 15 in the first file, 7 in the second.
  }
  zero(log_path(d.path, 'A', 1), 14 * 4096, 2 * 4096);
  zero(log_path(d.path, 'A', 2), 0, 4096);
  auto evidence = slurp(log_path(d.path, 'A', 2));
  LogWriter w(d.path, 'A', 65536);
  CHECK(w.seq() == 14 && !w.damage().empty() && slurp(log_path(d.path, 'A', 2) + ".damaged") == evidence);
  return 0;
}

// One of the empty files made ahead cannot be read, or the first record of the last file
// but one is bad. The record before that is known, so there is no reason not to start.
int start_despite_a_bad_file() {
  for (int how = 0; how < 3; how++) {
    Dir d;
    {
      LogWriter w(d.path, 'A', 4096);
      for (int i = 1; i <= 50; i++) live(w, 100, i);
      for (int i = 0; i < 300; i++) w.tidy(), usleep(1000);
    }
    const u64 used = last_in_use(d.path, 'A'), last = log_files(d.path, 'A').back();
    CHECK(used == 3 && last >= used + 2);
    if (how == 0) std::filesystem::resize_file(log_path(d.path, 'A', last), 0);
    if (how == 1) hurt(log_path(d.path, 'A', used - 1), 20);               // Its header,
    if (how == 2) hurt(log_path(d.path, 'A', used - 1), sizeof(Rec) + 3);  // or its contents.
    LogWriter w(d.path, 'A', 4096);
    CHECK(w.seq() == (how ? (4096 - 8) / kSize : 50) && !w.damage().empty() && read_all(d.path, 'A').empty());
  }
  return 0;
}

// The recording made by import_frames.py is one file that ends with its last record. A
// recorder that went on there would write its mark past the end of the file.
int imported_recording_is_left_alone() {
  Dir d;
  std::string text(4096 - sizeof(Rec), 'x');
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 0; i < 8; i++) w.add(rec(text.size()), text.data());
  }
  for (u64 i = 2; i <= log_files(d.path, 'A').back(); i++) std::filesystem::remove(log_path(d.path, 'A', i));
  std::filesystem::resize_file(log_path(d.path, 'A', 1), 8 * 4096);
  std::string why;
  try {
    LogWriter w(d.path, 'A', 65536);
  } catch (const std::exception& e) {
    why = e.what();
  }
  CHECK(has(why, "no room") && read_all(d.path, 'A').empty());
  return 0;
}

// "Nothing is thrown away." Two accidents in one file, one after the other.
int second_cut_keeps_the_first_evidence() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 1; i <= 25; i++) live(w, 100, i);  // Into a second file.
  }
  hurt(log_path(d.path, 'A', 1), 10 * kSize + sizeof(Rec) + 3);
  auto one = slurp(log_path(d.path, 'A', 1)), two = slurp(log_path(d.path, 'A', 2));
  for (u64 left : {10, 5}) {
    LogWriter w(d.path, 'A', 4096);
    CHECK(w.seq() == left && !w.damage().empty());
    for (int i = 0; i < 20; i++) live(w, 100, 30 + i);
    if (left == 10) hurt(log_path(d.path, 'A', 1), 5 * kSize + sizeof(Rec) + 3);
  }
  std::vector<std::string> all;
  for (auto& e : std::filesystem::directory_iterator(d.path)) all.push_back(slurp(e.path().string()));
  CHECK(std::count(all.begin(), all.end(), one) && std::count(all.begin(), all.end(), two));
  return 0;
}

// A repair is interrupted, by a full disk or by a kill between two of its steps.
// The next start must still say that something was lost.
void room_for_files(bool yes);
int interrupted_repair_is_still_loud() {
  for (bool full : {true, false}) {
    Dir d;
    std::string page(4096 - sizeof(Rec), 'x');  // Records that end where a page does.
    {
      LogWriter w(d.path, 'A', 65536);
      for (int i = 0; i < 20; i++) w.add(rec(page.size()), page.data());  // 15 in the first file.
    }
    zero(log_path(d.path, 'A', 1), 14 * 4096, 2 * 4096);  // Its end was lost. Five records come after it.
    if (full) {
      room_for_files(false);
      bool refused = false;
      try {
        LogWriter w(d.path, 'A', 65536);
      } catch (const std::exception&) {
        refused = true;
      }
      room_for_files(true);
      CHECK(refused);
    } else {  // The repaired file is in place, and the later ones are not yet put aside.
      auto later = slurp(log_path(d.path, 'A', 2));
      { LogWriter w(d.path, 'A', 65536); }
      spill(log_path(d.path, 'A', 2), later);
    }
    LogWriter w(d.path, 'A', 65536);
    CHECK(!w.damage().empty() && w.seq() == 14 && read_all(d.path, 'A').empty());
  }
  return 0;
}

// The damage is in the last file, so nothing is left to put aside once the repaired file has its
// place. A recorder killed there has not said a word yet, and the next one finds a log that is whole.
int killed_right_after_a_cut() {
#if defined(__APPLE__)
  const std::string source = programs + "/../";
  CHECK(!system(("c++ -std=c++20 -O1 -march=native -pthread -include " + source + "tests/slow_sync.h " + source + "src/recorder.cpp -o " + programs + "/recorder_watched").c_str()));
  Dir d;
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 1; i <= 100; i++) live(w, 100, i);
  }
  zero(log_path(d.path, 'A', 1), 4096, 4096);
  auto started_with = [&](const std::string& said) { return start({"recorder_watched", "--dir", d.path, "--name", "A", "--port", d.path + "/feed", "--file-mb", "1"}, 0, d.path + said); };
  char whole[1024];
  CHECK(realpath(d.path.c_str(), whole));
  const std::string hang = std::string(whole) + ".hang", log = log_path(d.path, 'A', 1);
  spill(hang, "");  // It stops where it saves the folder, just after the repaired file got its name.
  pid_t r = started_with("/first");
  const bool there = until([&] { return std::filesystem::exists(log + ".damaged") && !std::filesystem::equivalent(log, log + ".damaged"); });
  end(r, SIGKILL);
  std::filesystem::remove(hang);
  CHECK(there);
  r = started_with("/second");
  CHECK(until([&] { return has(slurp(d.path + "/second"), "starting after record"); }));
  end(r, SIGKILL);
  CHECK(has(slurp(d.path + "/first") + slurp(d.path + "/second"), ".damaged"));  // About 80 records are gone. Somebody has to say where they are.
#endif
  return 0;
}

// A power cut leaves the later part of a big record in a file whose first page was lost.
// The recorder then goes on with small ones. Nobody may ever read what lay there.
int old_bytes_in_a_spare_file() {
  Dir d;
  std::string page(4096 - sizeof(Rec), 'x'), big(20000, 'x');
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 0; i < 15; i++) w.add(rec(page.size()), page.data());
    w.add(rec(big.size()), big.data());  // Goes into file 2.
  }
  zero(log_path(d.path, 'A', 1), 15 * 4096, 4096);  // The mark that says "carry on in the next file",
  zero(log_path(d.path, 'A', 2), 0, 4096);          // and the page where that record starts, were lost.
  spill(log_path(d.path, 'A', 3) + ".new", std::string(65536, 'z'));  // Killed while making a file. It has no name yet.
  LogWriter w(d.path, 'A', 65536);
  CHECK(w.seq() == 15 && !w.damage().empty());  // A finished record was lost, so it says so.
  LogReader r(d.path, 'A');
  for (int i = 0; i < 1000; i++) {
    live(w, 100, i + 1);
    CHECK(read_on(r).empty());
  }
  CHECK(r.seq() == w.seq());
  return 0;
}

// A reader looks at the next file early. A repair then puts that file aside. The
// reader finds its own place again, and must not go on holding the old next file.
int repaired_log_is_read_on() {
  Dir d;
  LogReader r(d.path, 'A');
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 1; i <= 3; i++) live(w, 100, i);
    CHECK(until([&] { return std::filesystem::exists(log_path(d.path, 'A', 2)); }));
    CHECK(read_on(r).empty());  // Caught up at record 3, and file 2 is looked at early.
    for (int i = 4; i <= 25; i++) live(w, 100, i);  // File 2 is in use now.
  }
  hurt(log_path(d.path, 'A', 1), 6 * kSize + sizeof(Rec));
  LogWriter w(d.path, 'A', 4096);
  CHECK(w.seq() == 6);
  for (int i = 7; i <= 10; i++) live(w, 200, i);
  std::string why;
  for (int i = 0; i < 300 && why.empty(); i++, usleep(1000)) why = read_on(r);
  if (!why.empty()) fprintf(stderr, "  %s\n", why.c_str());
  CHECK(why.empty() && r.seq() == 10);
  return 0;
}

// A reader is about to change file when the one it is in is cut and written
// again. With records of one size the numbers fit by chance, so only the file can tell.
int change_of_file_after_a_cut() {
  Dir d;
  LogReader r(d.path, 'A');
  Rec x;
  const char* p;
  const u64 each = (4096 - 8) / kSize;
  {
    LogWriter w(d.path, 'A', 4096);
    for (u64 i = 1; i <= each + 1; i++) live(w, 100, int(i));
    while (r.seq() < each && r.next(x, p)) {
    }
  }
  CHECK(r.seq() == each);
  hurt(log_path(d.path, 'A', 1), 5 * kSize + sizeof(Rec));
  LogWriter w(d.path, 'A', 4096);
  CHECK(w.seq() == 5);
  for (u64 i = 6; i <= each + 5; i++) live(w, 500, int(i));
  auto why = read_on(r);
  if (why.empty()) fprintf(stderr, "  it read on to record %llu of another history\n", (unsigned long long)r.seq());
  CHECK(!why.empty());
  return 0;
}

// Answers were made from records that both logs then lost, or that a repair cut
// off. New records have their numbers now. Those answers are not wrong.
int answers_from_lost_records(bool power_cut) {
  Dir d;
  {
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
    CHECK(until([&] { return has(view(d), "\"workers\""); }));
    for (int i = 1; i <= 20; i++) live(a, 100 + i, i), live(b, 100 + i, i), usleep(5000);
    CHECK(until([&] { return has(view(d), "\"seq\":[20,20]"); }));
    usleep(100'000);
    end(e, SIGTERM);
  }
  auto v = output("tool verify --dir " + d.path);
  CHECK(field(v, "answers_wrong") == 0 && field(v, "answers_from_lost_records") == 0);
  for (char name : {'A', 'B'})
    if (power_cut)
      zero(log_path(d.path, name, 1), 15 * kSize, 5 * kSize);
    else
      hurt(log_path(d.path, name, 1), 15 * kSize + sizeof(Rec) + 3);
  LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
  CHECK(a.seq() == 15 && a.damage().empty() == power_cut);
  for (int i = 16; i <= 40; i++) live(a, 200 + i, i), live(b, 200 + i, i);
  v = output("tool verify --dir " + d.path);
  if (field(v, "answers_wrong") > 0) fprintf(stderr, "  %.120s\n", v.c_str());
  CHECK(field(v, "answers_wrong") == 0 && field(v, "answers_from_lost_records") >= 5 && field(v, "answers_checked") > 10);
  // The proof has not gone soft: an answer that really is wrong is still called wrong.
  auto audit = slurp(d.path + "/audit");
  audit[3 * sizeof(Quote) + offsetof(Quote, bid)] ^= 1;
  spill(d.path + "/audit", audit);
  CHECK(field(output("tool verify --dir " + d.path), "answers_wrong") == 1);
  return 0;
}
// An engine is started again with other fees. Every answer is replayed with its own,
// and whoever asks for one set of fees is not given a proof about another.
int answers_name_their_fees() {
  Dir d;
  LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
  int code = 0;
  auto run = [&](const std::string& fees, const char* cost, const char* every) {
    pid_t e = start({"engine", "--dir", d.path, "--audit-every", every, "--fees-ppm", fees});
    bool shown = until([&] {
      auto v = view(d);
      return has(v, cost) && has(v, "\"fees_ppm\":[" + fees + "]");
    });
    end(e, SIGTERM);
    return shown;
  };
  auto refused = [&](const std::string& fees, const std::string& why) {
    auto v = output("tool verify --dir " + d.path + " --fees-ppm '" + fees + "' 2>&1", &code);
    return code == 1 && has(v, why) && !has(v, "answers_checked");
  };
  const std::string verify = "tool verify --dir " + d.path, first = "1,20000,3000,4", second = "1,20000,1000,4";
  for (int i = 1; i <= 20; i++) live(a, 100, i), live(b, 100, i);  // Bitstamp only, which is third.
  CHECK(refused(first, "nothing was checked"));                    // No answer yet.
  CHECK(run(first, "\"buy_cost\":101.30300000", "1"));
  auto v = output(verify + " --fees-ppm " + first, &code);
  CHECK(!code && field(v, "answers_checked") > 0 && field(v, "answers_wrong") == 0);
  CHECK(refused("4,20000,3000,1", "not 4,20000,3000,1") && refused("1,20000,3000,5", "not 1,") && refused("", "are not four whole numbers"));
  // Nothing new arrives, and the next one gives far fewer than a thousand answers. Still its fees must show.
  const size_t before = slurp(d.path + "/audit").size();
  CHECK(run(second, "\"buy_cost\":101.10100000", "1000"));
  v = output(verify, &code);
  CHECK(!code && field(v, "answers_checked") > double(before / sizeof(Quote)) && field(v, "answers_wrong") == 0);
  CHECK(refused(first, "not " + first) && refused(second, "not " + second));
  // The live page's checker and the speed test count them too.
  CHECK(has(output("look --dir " + d.path + " --coin 0 & sleep 0.5; kill $!"), "\"checked\":1,\"wrong\":0"));
  auto speed = [&](const std::string& fees) {
    auto s = output("tool bench --dir " + d.path + " --fees-ppm " + fees);
    return s.substr(s.rfind("\"check\""));
  };
  CHECK(speed(first) != speed(second) && speed(first) == speed(first));
  // An answer that names other fees than it was made with is wrong.
  const auto audit = slurp(d.path + "/audit");
  auto changed = audit;
  size_t at = 0;
  for (Quote q{}; !q.buy_cost; at += sizeof(Quote)) memcpy(&q, audit.data() + at, sizeof q);  // One with a cost. No book, no fee.
  changed[at - sizeof(Quote) + offsetof(Quote, fee) + 2 * sizeof(u32)] ^= 1;
  spill(d.path + "/audit", changed);
  v = output(verify, &code);
  CHECK(code == 1 && field(v, "answers_wrong") == 1);
  // Answers from before they named their fees were 80 bytes. They are not read as something else.
  std::string old;
  for (at = 0; at < audit.size(); at += sizeof(Quote)) old += audit.substr(at, 80);
  spill(d.path + "/audit", old);
  v = output(verify + " 2>&1", &code);
  CHECK(code == 1 && has(v, "is not an answer") && !has(v, "answers_checked"));
  return 0;
}
int answers_from_a_lost_second() { return answers_from_lost_records(true); }
int answers_before_a_cut() { return answers_from_lost_records(false); }

// The recorder repairs a log while an engine is rebuilding. One thread has read
// past the damage, which was in a payload that is not its own, and the other one
// opens the repaired file. Their books must not be put together.
struct Uneven {  // A long log, nearly all ETH, so the thread that owns it is far behind the other one.
  static constexpr int n = 200'000;
  Dir whole;
  Place at;  // A record near its end.
  static int asset(int i) { return i % 20 ? 1 : i / 20 % 12; }
  Uneven() {
    const i64 boot = boot_number(whole.path);
    LogWriter w(whole.path, 'A', 1 << 20), b(whole.path, 'B', 1 << 20);
    LogReader r(whole.path, 'A');
    Rec x;
    const char* p;
    w.add(mark(Open, now_ns(), boot), nullptr), b.add(mark(Open, now_ns(), boot), nullptr);
    for (int i = 1; i <= n; i++) {
      live(w, 100, i, asset(i));
      if (r.next(x, p) && i == n - 200) at = r.place();
    }
  }
  // Another copy, with that record damaged.
  void copy_to(const Dir& d) const {
    std::filesystem::copy(whole.path, d.path);
    hurt(log_path(d.path, 'A', at.file), at.offset + sizeof(Rec) + 3);
  }
};
int rebuild_across_a_repair() {
  Uneven log;
  Dir fixed;  // What the recorder makes of it, and then goes on writing. It ends at the same number, but not with the same record.
  log.copy_to(fixed);
  LogWriter w(fixed.path, 'A', 1 << 20);
  while (w.seq() < Uneven::n + 1) live(w, 500, int(w.seq()), Uneven::asset(int(w.seq())));
  i64 took = now_ns();
  rebuild(log.whole.path, true, 2);
  took = now_ns() - took;
  int mixed = 0, noticed = 0, whole = 0;
  for (int round = 0; round < 40; round++) {
    Dir d;
    log.copy_to(d);
    std::vector<std::string> files;
    for (u64 i = log.at.file; i <= last_in_use(fixed.path, 'A'); i++)
      files.push_back(log_path(d.path, 'A', i)), std::filesystem::copy(log_path(fixed.path, 'A', i), files.back() + ".new");
    auto running = std::async(std::launch::async, [&] { return rebuild(d.path, true, 2); });
    usleep(useconds_t(took / 1000 * round / 40));
    for (auto& f : files) std::filesystem::rename(f + ".new", f);  // In the order in which a repair does it.
    auto start = running.get();
    if (!start->wrong[0].empty()) {
      noticed++;
      continue;
    }
    State truth;
    LogReader r(d.path, 'A'), b(d.path, 'B');
    Rec x;
    const char* p;
    while (truth.side[0].seq < start->state.side[0].seq && r.next(x, p)) truth.apply(0, x, p);
    while (b.next(x, p)) truth.apply(1, x, p);
    bool same = true;
    for (int k = 0; k < kAssets; k++) same &= truth.quote(k) == start->state.quote(k);
    mixed += !same, whole += same;
  }
  printf("     (40 rebuilds: %d right, %d noticed the damage, %d put two logs together)\n", whole, noticed, mixed);
  CHECK(!mixed && whole);
  return 0;
}

// The same with the real programs, started together as a supervisor does. The
// recorder has no feed yet, and writes that every book is gone.
int start_together() {
  Uneven log;
  int shown = 0, wrong = 0;
  for (int round = 0; round < 16; round++) {
    Dir d;
    log.copy_to(d);
    if (round % 2) {  // A lost page instead of a bad bit, and the machine has started again since.
      zero(log_path(d.path, 'A', log.at.file), log.at.offset, 4096);
      spill(d.path + "/boot", "an-earlier-start-of-this-machine " + std::to_string(boot_number(d.path)) + "\n");
    }
    pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
    usleep(useconds_t(round * 3000));
    pid_t r = start({"recorder", "--dir", d.path, "--name", "A", "--port", d.path + "/feed", "--file-mb", "1"});
    until([&] { return field(view(d), "ready") == 1; });
    usleep(300'000);  // Long enough to have read all the recorder said.
    auto v = view(d);
    shown += field(v, "ready") == 1 && has(v, "\"bid\":100.");
    end(e, SIGTERM), end(r, SIGKILL);
    wrong += field(output("tool verify --dir " + d.path), "answers_wrong") > 0;
  }
  if (shown + wrong) fprintf(stderr, "  %d of 16 starts showed dead prices as ready. verify found wrong answers after %d\n", shown, wrong);
  CHECK(!shown && !wrong);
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
  for (int i = 0; i < 200; i++) w.add(mark(Tick, 12345), "");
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

// The number is lost while programs run. That cannot be undone, only said.
int lost_boot_number() {
  Dir d;
  const i64 boot = boot_number(d.path);
  LogWriter b(d.path, 'B', 1 << 20);
  fflush(stderr);
  int real = dup(2), fake = open((d.path + "/said").c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  dup2(fake, 2);
  boot_number(d.path);
  const auto early = slurp(d.path + "/said");
  std::filesystem::remove(d.path + "/boot");
  const i64 again = boot_number(d.path);
  dup2(real, 2);
  close(real), close(fake);
  if (!early.empty()) fprintf(stderr, "  too early: %s\n", early.c_str());
  CHECK(early.empty());
  const auto said = slurp(d.path + "/said");
  if (again < boot || !has(said, "boot was lost")) fprintf(stderr, "  %lld after %lld, and it said: %s\n", (long long)again, (long long)boot, said.c_str());
  CHECK(again >= boot && has(said, "boot was lost"));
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

// An engine killed with kill -9, or frozen, cannot take back its ready flag, and its
// prices stay on the board. Whoever looks must be told.
int dead_or_frozen_engine() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  a.add(mark(Open, now_ns(), boot_number(d.path)), nullptr);
  live(a, 100, 1);
  pid_t e = start({"engine", "--dir", d.path});
  auto ready = [&] {
    a.add(mark(Tick, now_ns()), nullptr);
    return field(view(d), "ready") == 1;
  };
  CHECK(until(ready));
  kill(e, SIGSTOP);
  usleep(1'200'000);
  CHECK(!ready());
  kill(e, SIGCONT);
  CHECK(until(ready));
  end(e, SIGKILL);
  usleep(1'200'000);
  CHECK(!ready());
  return 0;
}

// An engine that was asked to stop leaves its prices behind, and does not vouch for them.
int stopped_engine_is_not_ready() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  a.add(mark(Open, now_ns(), boot_number(d.path)), nullptr);
  live(a, 100, 1);
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  CHECK(until([&] {
    a.add(mark(Tick, now_ns()), nullptr);
    return field(view(d), "ready") == 1;
  }));
  end(e, SIGTERM);
  CHECK(field(view(d), "ready") == 0);
  return 0;
}

// The view speaks for all workers. One that is behind, or that lost a log, counts.
// One that was killed while writing cannot be read, and that is said too.
int view_speaks_for_every_worker() {
  Dir d;
  Shared<Board> board(d.path + "/board", true);
  board->boot = boot_number(d.path);
  board->workers = 3;
  auto write = [&](size_t bad) {
    for (size_t i = 0; i < 3; i++) {
      Status s{};
      s.at = s.last[0] = s.last[1] = now_ns();
      s.seq[0] = s.seq[1] = 7;
      s.ready = i != bad;
      s.gone[1] = i == bad;
      board->worker[i].status.write(s);
    }
  };
  for (size_t bad = 0; bad < 3; bad++) {
    write(bad);
    auto v = view(d);
    CHECK(field(v, "ready") == 0 && has(v, "\"damaged\":[0,1]"));
  }
  Quote q{};
  q.bid = 5 * kOne;
  board->quote[1].write(q);
  write(9);
  CHECK(field(view(d), "ready") == 1 && has(view(d), "{\"asset\":\"ETH\",\"bid\":5.0"));
  auto half = [](auto& slot) { ++*reinterpret_cast<u64*>(&slot); };  // An odd version: a write that never ended.
  half(board->quote[1]);
  auto v = view(d);
  CHECK(has(v, "{\"asset\":\"ETH\",\"unreadable\":true") && has(v, "{\"asset\":\"SOL\",\"bid\":0.0"));
  half(board->worker[0].status);
  v = view(d);
  CHECK(field(v, "ready") == 0 && field(v, "unreadable_workers") == 1 && has(v, "\"seq\":[7,7]"));
  return 0;
}

// Five coins are for sale and the standard order is ten. The cost of five must not
// look like the cost of the order.
int part_of_an_order_says_so() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  live(a, 100, 1, 1);  // ETH: the order is 10, and the book holds 5 at 101.
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "0"});
  CHECK(until([&] { return has(view(d), "\"buy_cost\":505.00000000,\"buy_filled\":5.00000000"); }));
  end(e, SIGTERM);
  return 0;
}

// With both logs damaged there is nothing left to answer from.
int both_logs_damaged_stops() {
  Dir d;
  {
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    for (int i = 1; i <= 50; i++) live(a, 100, i), live(b, 100, i);
  }
  for (char name : {'A', 'B'}) hurt(log_path(d.path, name, 1), 20 * kSize + sizeof(Rec));
  pid_t e = start({"engine", "--dir", d.path});
  CHECK(until([&] { return !alive(e); }));
  CHECK(field(view(d), "ready") == 0);
  return 0;
}

// Scripts look at how verify ends, not at what it prints.
int verify_fails_on_damage() {
  for (bool hole : {false, true}) {
    Dir d;
    {
      LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
      for (int i = 1; i <= 50; i++) live(a, 100, i), live(b, 100, i);
    }
    int code = -1;
    output("tool verify --dir " + d.path, &code);
    CHECK(code == 0);
    if (hole)  // A lost page in the newest file. Only a look past the end shows it.
      zero(log_path(d.path, 'A', 1), 20 * kSize, 4 * kSize);
    else
      hurt(log_path(d.path, 'A', 1), 20 * kSize + sizeof(Rec));
    auto v = output("tool verify --dir " + d.path, &code);
    CHECK(code != 0 && has(v, "\"damaged\":[1,0]"));
  }
  return 0;
}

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
  int real = dup(2), fake = open(out.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
  dup2(fake, 2);
  {
    LogWriter w(d.path, 'A', 4096);
    auto says = [&](const char* what) { return until([&] { return w.tidy(), has(slurp(out), what); }); };
    room_for_files(false);
    says("Will keep trying");
    room_for_files(true);
    says("at last");
    until([&] { return w.tidy(), std::filesystem::exists(log_path(d.path, 'A', 4)); });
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
    CHECK(save_checkpoint(d));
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

// Two logs, both growing, for the tests of pruning.
struct Pair {
  Dir d;
  std::unique_ptr<LogWriter> a, b;
  int n = 0;
  Pair() { restart(); }
  void restart() {  // As two recorders do: the lost books are the first thing they write.
    a.reset(), b.reset();
    a = std::make_unique<LogWriter>(d.path, 'A', 4096), b = std::make_unique<LogWriter>(d.path, 'B', 4096);
    for (auto* w : {&*a, &*b}) w->add(mark(Close, now_ns(), boot_number(d.path)), nullptr);
  }
  void more(int count = 100, int price = 100) {
    for (int i = 0; i < count; i++) n++, live(*a, price, n), live(*b, price, n);
  }
  double prune(int* code = nullptr) { return field(output("tool prune --dir " + d.path, code), "deleted"); }
  pid_t engine() { return start({"engine", "--dir", d.path, "--audit-every", "1"}); }
  bool at_end() {
    auto want = "\"seq\":[" + std::to_string(a->seq()) + "," + std::to_string(b->seq()) + "]";
    return until([&] { return has(view(d), want); });
  }
};

// The engine is behind for a moment, here because it is stopped, or it is still
// starting. The checkpoint is newer than it is. Both logs are perfect.
int prune_under_a_slow_engine() {
  Pair x;
  x.more();
  pid_t e = x.engine();
  CHECK(x.at_end());
  kill(e, SIGSTOP);
  x.more();
  CHECK(save_checkpoint(x.d));
  CHECK(x.prune() > 0);  // What it has read may go.
  kill(e, SIGCONT);
  x.more();
  CHECK(x.at_end() && alive(e) && has(view(x.d), "\"damaged\":[0,0]"));
  end(e, SIGTERM);
  CHECK(x.prune() > 0);  // Nobody needs the rest now.

  x.more();
  Lock running(x.d.path, "engine", "");
  Shared<Board> board(x.d.path + "/board", true);
  board->worker[0].status.write(Status{});  // As an engine does first of all.
  CHECK(save_checkpoint(x.d));
  int code = 0;
  CHECK(x.prune(&code) == 0 && code == 0);
  return 0;
}

// After a power cut a scheduled prune runs before the recorder has repaired its
// log. The checkpoint's last record is there, but a page before it is not.
int prune_before_the_repair() {
  Dir d;
  int n = 0;
  {
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    while (n < 900) n++, live(a, 100, n), live(b, 100, n);
  }
  CHECK(save_checkpoint(d));
  for (char name : {'A', 'B'}) zero(log_path(d.path, name, last_in_use(d.path, name)), 4096, 4096);
  int code = 0;
  CHECK(field(output("tool prune --dir " + d.path, &code), "deleted") == 0 && code);
  LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
  CHECK(!a.damage().empty() && !b.damage().empty());
  for (int i = 0; i < 100; i++) n++, live(a, 200, n), live(b, 200, n);
  pid_t e = start({"engine", "--dir", d.path});
  CHECK(until([&] { return field(view(d), "bid") == 200; }) && alive(e));
  return 0;
}

// The same, but the lost page is in the file before the checkpoint's. An engine is just starting,
// so prune keeps that file (a prune killed before it deletes that one leaves the same). It moves the
// beginning past the hole all the same, and then the recorder cuts at the hole and puts the
// file with the beginning aside. Both logs are then useless.
int prune_before_the_repair_one_file_back() {
  Dir d;
  int n = 0;
  auto more = [&](int count) {
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    for (int end = n + count; n < end;) n++, live(a, 100, n), live(b, 100, n);
  };
  more(900);
  CHECK(save_checkpoint(d) && field(output("tool prune --dir " + d.path), "deleted") > 0);  // File 1 is gone.
  more(900);
  std::filesystem::remove(d.path + "/checkpoint");
  CHECK(save_checkpoint(d));
  for (char name : {'A', 'B'}) zero(log_path(d.path, name, last_in_use(d.path, name) - 1), 4096, 4096);
  {
    Lock running(d.path, "engine", "");
    Shared<Board> board(d.path + "/board", true);
    board->workers = 1;  // Its status is all zeros, as an engine writes first of all.
    output("tool prune --dir " + d.path);
  }
  LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
  CHECK(!a.damage().empty() && !b.damage().empty());
  for (int i = 0; i < 100; i++) n++, live(a, 200, n), live(b, 200, n);
  pid_t e = start({"engine", "--dir", d.path});
  CHECK(until([&] { return field(view(d), "bid") == 200; }) && alive(e));
  return 0;
}

// The checkpoint describes records that the repaired log no longer has. Deleting
// what came before it would leave no way to start.
int prune_wants_a_checkpoint_that_fits() {
  Pair x;
  x.more();
  CHECK(save_checkpoint(x.d));
  x.a.reset();
  hurt(log_path(x.d.path, 'A', last_in_use(x.d.path, 'A')), sizeof(Rec) + 3);
  x.a = std::make_unique<LogWriter>(x.d.path, 'A', 4096);
  CHECK(!x.a->damage().empty());
  x.more(50);
  int code = 0;
  CHECK(x.prune(&code) > 0 && code);  // Log B is fine.
  CHECK(log_files(x.d.path, 'A').front() == 1 && log_files(x.d.path, 'B').front() > 1);
  return 0;
}

// What the disk has of a log after a power cut at the worst moment: only what a tool built
// with slow_sync.h has put there. That works on macOS only.
[[maybe_unused]] bool watched_tool_built() {
  static const int bad = system(("c++ -std=c++20 -O1 -march=native -pthread -include " + programs + "/../tests/slow_sync.h " + programs + "/../src/tool.cpp -o " + programs + "/tool_watched").c_str());
  return !bad;
}
[[maybe_unused]] void power_cut(const Dir& d, char name) {
  const size_t page = size_t(getpagesize());
  for (u64 file : log_files(d.path, name)) {
    const auto path = log_path(d.path, name, file);
    if (std::filesystem::exists(path + ".whole")) continue;
    const size_t saved = size_t(atol(slurp(path + ".part").c_str())), from = (saved + page - 1) / page * page, all = std::filesystem::file_size(path);
    if (from < all) zero(path, from, all - from);
  }
}

// Prune deletes what came before the place where a log now begins. So that place has to be
// on the disk first: all of its record, which can be larger than a page, and the file
// before it, if that one is still there. A recorder cuts at the first hole it finds.
int power_cut_after_a_prune() {
#if defined(__APPLE__)
  CHECK(watched_tool_built());
  for (bool engine : {false, true}) {
    Dir d;
    std::string big(40'000, 'x');  // A Coinbase snapshot is far larger.
    {
      LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
      for (auto* w : {&a, &b}) {
        for (int i = 1; i <= 900; i++) live(*w, 100, i);
        w->add(rec(big.size(), u16(Coinbase * kAssets), Coinbase, now_ns()), big.data());
      }
    }
    CHECK(save_checkpoint(d));
    std::unique_ptr<Lock> running;
    if (engine) {  // One is just starting, so nothing is deleted, but the logs begin later all the same.
      running = std::make_unique<Lock>(d.path, "engine", "");
      Shared<Board> board(d.path + "/board", true);
      board->workers = 1;
    }
    CHECK((field(output("tool_watched prune --dir " + d.path), "deleted") > 0) == !engine);
    running.reset();
    std::filesystem::remove(d.path + "/checkpoint");  // Only the base is left.
    for (char name : {'A', 'B'}) power_cut(d, name);
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    CHECK(a.seq() == 901 && b.seq() == 901);
    for (int i = 901; i <= 950; i++) live(a, 200, i), live(b, 200, i);
    pid_t e = start({"engine", "--dir", d.path});
    CHECK(until([&] { return field(view(d), "bid") == 200; }) && alive(e) && has(view(d), "\"damaged\":[0,0]"));
  }
#endif
  return 0;
}

// The messages of prune say what is really the matter.
int prune_says_why() {
  Pair x;
  x.more();
  auto said = [&] { return output("tool prune --dir " + x.d.path + " 2>&1"); };
  CHECK(has(said(), "no whole checkpoint"));
  CHECK(save_checkpoint(x.d));
  {
    Lock other(x.d.path, "", "");
    CHECK(has(said(), "another prune"));
  }
  if (!may_open_anything()) {
    chmod(x.d.path.c_str(), 0500);  // Nothing can be written here now.
    auto why = said();
    chmod(x.d.path.c_str(), 0700);
    CHECK(has(why, "Permission denied") && !has(why, "another prune"));
  }
  CHECK(x.prune() > 0);
  return 0;
}

// One old record in A goes bad while both recorders are fine. Log B is still saved
// and pruned, or the disk would fill. One command puts A back in use.
int old_damage_does_not_last() {
  Pair x;
  x.more();
  CHECK(save_checkpoint(x.d) && x.prune() > 0);
  x.more();
  u64 file = last_in_use(x.d.path, 'A') - 1;  // Everything here is after the checkpoint.
  hurt(log_path(x.d.path, 'A', file), sizeof(Rec) + 3);
  x.more();
  CHECK(save_checkpoint(x.d) && x.prune() > 0);
  int code = 0;
  CHECK(has(mend(x.d, &code), "Restart recorder A") && code);  // Its books never began again after the damage.
  x.restart();
  x.more();
  CHECK(has(mend(x.d, &code), "\"damaged_file\":" + std::to_string(file)) && !code);
  CHECK(std::filesystem::exists(log_path(x.d.path, 'A', file) + ".damaged"));
  std::filesystem::remove(x.d.path + "/audit");
  pid_t e = x.engine();
  x.more();
  CHECK(x.at_end() && has(view(x.d), "\"damaged\":[0,0]"));
  end(e, SIGTERM);
  auto v = output("tool verify --dir " + x.d.path, &code);
  CHECK(!code && field(v, "answers_wrong") == 0 && field(v, "answers_checked") > 0 && field(v, "missing") == 0);
  CHECK(save_checkpoint(x.d) && x.prune() > 0 && log_files(x.d.path, 'A').front() > file);
  CHECK(has(mend(x.d, &code), "nothing is wrong") && code);
  return 0;
}

// Can a program that starts now read log A to its end?
std::string readable(const Dir& d) {
  State state;
  std::array<Place, 2> at{};
  checkpoint::restore(d.path, state, at, false);
  LogReader r(d.path, 'A', at[0]);
  return read_on(r);
}
// Whatever stops the readers of a log, mend has to see it too, and put it right.
int mend_sees_what_readers_see() {
  for (int how = 0; how < 5; how++) {
    Pair x;
    x.more(110);
    auto file = [&](u64 i) { return log_path(x.d.path, 'A', i); };
    if (how == 0) std::filesystem::remove(file(1));
    if (how == 1) zero(file(1), 0, 4096);
    if (how == 2) zero(file(3), 0, 4096);
    if (how == 3) {  // Only the mark that says there is a next file. No number is missing.
      size_t end = 0;
      u64 next = 0;
      CHECK(walk(map_log(file(2)), end, next) == Stop::NextFile);
      zero(file(2), end, 8);
    }
    if (how == 4) {  // A pruned log begins inside its first file. The damage is before that place, and the recorder cuts it off.
      CHECK(save_checkpoint(x.d) && x.prune() > 0);
      State s;
      std::array<Place, 2> base{};
      CHECK(checkpoint::load(x.d.path + "/base", s, base) && base[0].offset > 2 * kSize);
      hurt(file(base[0].file), kSize + sizeof(Rec) + 3);
    }
    x.restart();
    x.more();
    CHECK(!readable(x.d).empty());
    int code = 0;
    auto said = mend(x.d, &code);
    if (code) fprintf(stderr, "  %d: readers: %s. mend: %s", how, readable(x.d).c_str(), said.c_str());
    CHECK(!code && readable(x.d).empty());
    pid_t e = x.engine();
    CHECK(x.at_end() && has(view(x.d), "\"damaged\":[0,0]"));
    end(e, SIGTERM);
    CHECK(has(mend(x.d, &code), "nothing is wrong"));
  }
  return 0;
}

// mend reads a log while its recorder writes, and that is not damage. The file that was the
// last one when it began may be finished, and followed by others, before it gets there.
int mend_of_a_growing_log() {
  Dir d;
  LogWriter w(d.path, 'A', 4 << 20);
  std::atomic<bool> stop = false;
  std::thread writer([&] {
    for (int i = 1; !stop; i++) {
      live(w, 100, i);
      // Slower once it is long. mend reads all of it each time, and where a CRC is slow it hardly gains on a
      // writer going flat out. The log then doubles again and again: it was seen to reach 8 GB.
      if (i % 500 == 0) w.tidy(), usleep(i < 400'000 ? 500 : 20'000);
    }
  });
  std::string why;
  for (int i = 0; i < 60 && why.empty(); i++) {
    int code = 0;
    if (auto said = mend(d, &code); !has(said, "nothing is wrong")) why = said;
  }
  stop = true;
  writer.join();
  if (!why.empty()) fprintf(stderr, "  after %llu good records: %s", (unsigned long long)w.seq(), why.c_str());
  CHECK(why.empty());
  return 0;
}

// The place where a mended log begins was written by a recorder that has only just
// started, so it may not be on the disk yet.
int power_cut_after_a_mend() {
#if defined(__APPLE__)
  CHECK(watched_tool_built());
  Pair x;
  x.more();
  hurt(log_path(x.d.path, 'A', 1), sizeof(Rec) + 3);
  x.restart();
  int code = 1;
  output("tool_watched mend --name A --dir " + x.d.path, &code);
  CHECK(!code);
  const u64 kept = x.a->seq();
  x.more();
  x.a.reset();
  power_cut(x.d, 'A');
  x.restart();
  CHECK(x.a->seq() > kept);
  x.more();
  CHECK(readable(x.d).empty());
#endif
  return 0;
}

// Everybody who reads old files shares a lock that prune must have alone. A recorder
// that starts lists the files too, and may not then find one of them gone.
int recorder_starts_during_a_prune() {
  Pair x;
  x.more();
  x.a.reset();
  auto pruning = std::make_unique<Lock>(x.d.path, "", "");
  auto starting = std::async(std::launch::async, [&] { return LogWriter(x.d.path, 'A', 4096).seq(); });
  CHECK(starting.wait_for(std::chrono::milliseconds(300)) == std::future_status::timeout);
  pruning.reset();
  CHECK(starting.get() == 101);
  return 0;
}
int nobody_reads_during_a_prune() {
  Pair x;
  x.more();
  CHECK(save_checkpoint(x.d));
  {
    Lock reader(x.d.path, "", "", LOCK_SH);
    int code = 0;
    output("tool prune --dir " + x.d.path, &code);
    CHECK(code && log_files(x.d.path, 'A').front() == 1);
  }
  auto pruning = std::make_unique<Lock>(x.d.path, "", "");
  CHECK(output("tool verify --dir " + x.d.path).empty());
  pid_t e = x.engine();
  usleep(500'000);
  CHECK(alive(e) && !std::filesystem::exists(x.d.path + "/board"));  // It waits, and has said nothing yet.
  pruning.reset();
  CHECK(x.at_end());
  return 0;
}

// Also when it could never read any of that log.
int checkpoint_without_a_log_says_so() {
  Pair x;
  x.more();
  std::filesystem::remove(log_path(x.d.path, 'A', 1));
  pid_t c = start({"tool", "checkpoint", "--every-ms", "20", "--dir", x.d.path}, 0, x.d.path + "/said");
  const bool told = until([&] { return has(slurp(x.d.path + "/said"), "without log A"); });
  end(c, SIGKILL);
  CHECK(told);
  return 0;
}

// The recorder cannot start either, because no file says which number it begins with.
// Then the log begins again from nothing, and its old files are kept.
int log_without_a_number() {
  Pair x;
  x.more();
  CHECK(save_checkpoint(x.d) && x.prune() > 0);  // Or it would begin with number 1.
  x.more(50);
  x.a.reset();
  u64 last = last_in_use(x.d.path, 'A');
  for (u64 file = log_files(x.d.path, 'A').front(); file < last; file++) hurt(log_path(x.d.path, 'A', file), 20);
  try {
    LogWriter w(x.d.path, 'A', 4096);
    CHECK(false);
  } catch (const std::exception& e) {
    CHECK(has(e.what(), "flux-tool mend"));
  }
  int code = -1;
  output("tool mend --name A --dir " + x.d.path, &code);
  CHECK(!code && log_files(x.d.path, 'A').empty() && std::filesystem::exists(log_path(x.d.path, 'A', last) + ".damaged"));
  x.a = std::make_unique<LogWriter>(x.d.path, 'A', 4096);
  CHECK(x.a->seq() == 0);
  x.more();
  CHECK(read_all(x.d.path, 'A').empty() && x.a->seq() == 100);
  return 0;
}

// Log A was pruned and is damaged after that. The engine answers from B alone.
// The replay must not bring back A's books from the base.
int damage_after_a_prune() {
  Dir d;
  {
    LogWriter a(d.path, 'A', 4096), b(d.path, 'B', 4096);
    auto both = [&](int from) {
      for (int i = from; i < from + 100; i++) live(a, 100, i, 1), live(a, 100, i), live(b, 100, i);  // Only A has ETH.
    };
    both(1);
    CHECK(save_checkpoint(d));
    CHECK(field(output("tool prune --dir " + d.path), "deleted") > 0);
    both(101);
    std::filesystem::remove(d.path + "/checkpoint");
  }
  hurt(log_path(d.path, 'A', last_in_use(d.path, 'A')), sizeof(Rec));
  LogWriter b(d.path, 'B', 4096);
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
  CHECK(until([&] { return has(view(d), "\"damaged\":[1,0]"); }));
  for (int i = 201; i < 230; i++) live(b, 100, i), usleep(1000);
  usleep(200'000);
  end(e, SIGTERM);
  auto v = output("tool verify --dir " + d.path);
  CHECK(field(v, "answers_checked") > 20 && field(v, "answers_wrong") == 0);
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

// In a mark, `sent` says which start of the machine it is from, and only the recorder
// knows. A feed that puts the time there would make the other, healthy copy look dead.
int mark_from_the_feed() {
  Dir d;
  const std::string port = d.path + "/feed";
  int door = open_link(port, true);
  pid_t r = start({"recorder", "--dir", d.path, "--name", "A", "--port", port, "--file-mb", "1"});
  int fd = accept(door, nullptr, nullptr);
  Wire w{0, kAll, Close, 0, now_ns(), 7, 0, 0};
  w.head = head_crc(w);
  CHECK(send(fd, &w, sizeof w, 0) == sizeof w);
  LogReader log(d.path, 'A');
  Rec x{};
  const char* p;
  CHECK(until([&] { return log.next(x, p) && x.src == 7; }));
  end(r, SIGKILL), close(fd), close(door);
  CHECK(x.kind == Close && x.sent == boot_number(d.path));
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
  for (auto name : {"C", "AB", ""}) CHECK(refused({"recorder", "--dir", d.path, "--name", name, "--port", "1"}));  // Nobody would read it.
  CHECK(refused({"recorder", "--dir", d.path, "--name", "A", "--port", "65537"}));  // Not port 1.
  CHECK(refused({"recorder", "--dir", d.path, "--name", "A", "--port", "1", "--file-mb", "0"}));
  CHECK(refused({"engine", "--dir", d.path, "--checkpoint", "true"}));
  CHECK(refused({"engine", "--dir", d.path, "--fees-ppm", "0.26,0,0,0"}));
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
      LogWriter w(d.path, 'A', round % 2 ? 1024 : 65536);  // Mostly making files, or mostly writing.
      std::mt19937 mine{u32(round)};
      std::string t(8000, char('a' + round % 26));
      for (;;) w.add(rec(mine() % 50 ? mine() % 300 : mine() % t.size()), t.data());
    }
    i64 until = now_ns() + 2'000'000 + rnd() % 30'000'000;
    while (now_ns() < until)
      while (r.next(x, p)) CHECK(x.seq == ++seen);
    end(pid, SIGKILL);
    while (r.next(x, p)) CHECK(x.seq == ++seen);
  }
  LogWriter w(d.path, 'A', 1024);
  // An empty file is made again when one huge record does not fit in it. A reader that waits
  // in the old one looks for that ten times a second. So "nothing yet" is not the end.
  bool good = true;
  until([&] {
    while (r.next(x, p)) good &= x.seq == ++seen;
    return seen >= w.seq();
  });
  if (w.seq() != seen) fprintf(stderr, "  the reader saw %llu records, and the writer goes on after %llu\n", (unsigned long long)seen, (unsigned long long)w.seq());
  CHECK(good && w.seq() == seen && w.damage().empty());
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
           {"a file that cannot be read is damage to everyone", unreadable_file},
           {"a file with a lost first page is reported and kept", file_with_a_lost_first_page},
           {"a recorder starts as long as one file is good", start_despite_a_bad_file},
           {"an imported recording is left alone", imported_recording_is_left_alone},
           {"a second cut keeps what the first one kept", second_cut_keeps_the_first_evidence},
           {"an interrupted repair is still reported", interrupted_repair_is_still_loud},
           {"also when only the last file was cut", killed_right_after_a_cut},
           {"old bytes in a spare file are never read", old_bytes_in_a_spare_file},
           {"a repaired log is read on", repaired_log_is_read_on},
           {"guard: a change of file after a cut", change_of_file_after_a_cut},
           {"answers from a lost second are not called wrong", answers_from_a_lost_second},
           {"nor are answers from before a cut", answers_before_a_cut},
           {"an answer is replayed with the fees it names", answers_name_their_fees},
           {"a rebuild never joins two logs", rebuild_across_a_repair},
           {"engine and recorder may start together", start_together},
           {"a checkpoint must fit its log", checkpoint_ahead_of_log},
           {"a reader never resumes inside a record", checkpoint_inside_a_record},
           {"a live copy beats one from before a reboot", reboot_prefers_dead_copy},
           {"no price from before a reboot is shown", reboot_with_real_programs},
           {"a lost boot number is said out loud", lost_boot_number},
           {"a board from before a reboot is not believed", reboot_board_looks_alive},
           {"a restarted recorder drops its old books", restart_while_feed_is_down},
           {"a dead recorder's prices leave the board", dead_copy_stays_on_the_board},
           {"with no recorder the engine is not ready", both_recorders_dead},
           {"a copy that missed a message loses", copies_disagree_without_a_stamp},
           {"one damaged log leaves the other serving", one_damaged_log_at_start},
           {"a log damaged while running does too", one_damaged_log_live},
           {"a dead or frozen engine is not ready", dead_or_frozen_engine},
           {"guard: a stopped engine is not ready", stopped_engine_is_not_ready},
           {"guard: the view speaks for every worker", view_speaks_for_every_worker},
           {"part of an order says so", part_of_an_order_says_so},
           {"guard: both logs damaged stops the engine", both_logs_damaged_stops},
           {"guard: verify fails on damage", verify_fails_on_damage},
           {"a past disk error stops nothing", full_disk_that_recovered},
           {"a full disk is reported early and retried", full_disk_is_reported_early},
           {"a full disk does not stop prices", full_disk_stops_engine},
           {"nor the checkpoint program", full_disk_stops_checkpoints},
           {"half an answer never shifts the rest", full_disk_tears_audit},
           {"a missing file is noticed", old_files_deleted},
           {"pruned logs still restart and verify", pruned_logs},
           {"prune keeps what a slow engine still needs", prune_under_a_slow_engine},
           {"a prune before the repair leaves a usable log", prune_before_the_repair},
           {"also when the hole is one file further back", prune_before_the_repair_one_file_back},
           {"where a pruned log begins survives a power cut", power_cut_after_a_prune},
           {"guard: prune wants a checkpoint that fits", prune_wants_a_checkpoint_that_fits},
           {"prune gives the real reason", prune_says_why},
           {"old damage in one log does not last for ever", old_damage_does_not_last},
           {"mend sees whatever stops a reader", mend_sees_what_readers_see},
           {"mend never takes a growing log for a damaged one", mend_of_a_growing_log},
           {"where a mended log begins survives a power cut", power_cut_after_a_mend},
           {"a recorder that starts waits for prune", recorder_starts_during_a_prune},
           {"guard: nobody reads old files during a prune", nobody_reads_during_a_prune},
           {"checkpoints without a log are reported", checkpoint_without_a_log_says_so},
           {"a log that lost its number begins again", log_without_a_number},
           {"guard: damage after a prune", damage_after_a_prune},
           {"a frozen feed does not freeze the recorder", frozen_feed_program},
           {"a feed cannot say which boot it is", mark_from_the_feed},
           {"a wrong option is refused", wrong_options},
           {"only one engine and one checkpoint program", only_one_of_each},
           {"two writers would tear an answer", two_writers_tear_a_slot},
           {"a huge first record keeps the count", huge_record_first},
           {"400 random kills lose nothing", random_kills}}) {
    if (argc > 1 && argv[1] != std::string(name)) continue;
    int r = 1;
    clearerr(stderr);  // A test that allows no large files makes writing to it fail, if it goes to a file.
    try {
      r = test();
    } catch (const std::exception& e) {
      fprintf(stderr, "  %s\n", e.what());
    }
    for (pid_t pid : std::exchange(started, {})) kill(pid, SIGCONT), end(pid, SIGKILL);
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    fflush(stdout);
    bad += r;
  }
  return bad != 0;
}
