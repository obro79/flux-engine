// More ways to break the core, in orders that crashes.cpp does not try. Written
// by a reviewer. A test fails here while the program is wrong.
//
//     make all build/crashes_attack && build/crashes_attack
#define main crashes_main  // Its helpers and its kinds of accident are used here.
#include "crashes.cpp"
#undef main

namespace {
size_t count(LogReader& r) {
  Rec x;
  const char* p;
  size_t n = 0;
  while (r.next(x, p)) n++;
  return n;
}
std::string why(const std::string& dir, char name) {  // What a new reader says about a log, if anything.
  try {
    LogReader r(dir, name);
    count(r);
    r.check_end();
  } catch (const std::exception& e) {
    return e.what();
  }
  return "";
}
void hurt(const std::string& path, size_t at) {
  int fd = open(path.c_str(), O_RDWR);
  pwrite(fd, "?", 1, off_t(at));
  close(fd);
}
void copy(LogWriter& w, int price, int n) {  // Records that are alive now.
  auto text = book(price, n);
  Rec r = rec(text.size(), kBitstampBtc, Bitstamp, now_ns());
  r.src = u64(n);
  w.add(r, text.data());
}
bool checkpoint_runs(const std::string& dir) {
  pid_t c = start({"tool", "checkpoint", "--every-ms", "50", "--dir", dir});
  usleep(500'000);
  bool up = alive(c);
  end(c, SIGKILL);
  return up;
}

// The engine is paused, or is still reading its way back, while another program
// saves a checkpoint and prunes. Both logs are perfect.
int prune_under_a_slow_engine() {
  Dir d;
  LogWriter a(d.path, 'A', 4096), b(d.path, 'B', 4096);
  int n = 0;
  auto more = [&] {
    for (int i = 0; i < 100; i++) n++, copy(a, 100, n), copy(b, 100, n);
  };
  more();
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
  usleep(500'000);
  kill(e, SIGSTOP);
  more();
  CHECK(checkpoint_runs(d.path));
  CHECK(field(output("tool prune --dir " + d.path), "deleted") > 0);
  kill(e, SIGCONT);
  usleep(500'000);
  bool up = alive(e);
  auto v = output("tool view --dir " + d.path);
  if (!up) fprintf(stderr, "  the engine stopped. It had read %.0f of %d records\n", strtod(v.c_str() + v.find("\"seq\":[") + 7, nullptr), n);
  CHECK(up && v.find("\"damaged\":[0,0]") != std::string::npos);
  return 0;
}

// One old record in A goes bad while everything runs. Both recorders are fine.
// Everything is then restarted, which the notes say brings A back.
int old_damage_is_for_ever() {
  Dir d;
  auto a = std::make_unique<LogWriter>(d.path, 'A', 4096), b = std::make_unique<LogWriter>(d.path, 'B', 4096);
  int n = 0;
  auto more = [&] {
    for (int i = 0; i < 100; i++) n++, copy(*a, 100, n), copy(*b, 100, n);
  };
  more();
  CHECK(checkpoint_runs(d.path));
  CHECK(field(output("tool prune --dir " + d.path), "deleted") > 0);
  u64 file = log_files(d.path, 'A').back();  // Everything from here on is after the checkpoint.
  more();
  hurt(log_path(d.path, 'A', file), sizeof(Rec) + 3);
  more();
  a.reset(), b.reset();
  a = std::make_unique<LogWriter>(d.path, 'A', 4096), b = std::make_unique<LogWriter>(d.path, 'B', 4096);
  more();
  bool saves = checkpoint_runs(d.path);
  double deleted = field(output("tool prune --dir " + d.path), "deleted");
  pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
  usleep(500'000);
  auto v = output("tool view --dir " + d.path);
  end(e, SIGTERM);
  bool back = v.find("\"damaged\":[0,0]") != std::string::npos;
  fprintf(stderr, "  log A used again: %s. Checkpoint program runs: %s. Files pruned: %g of %zu\n", back ? "yes" : "no", saves ? "yes" : "no", deleted,
          log_files(d.path, 'A').size() + log_files(d.path, 'B').size());
  CHECK(saves && deleted > 0);  // Log B is perfect. Its files must not pile up until the disk is full.
  CHECK(back);
  return 0;
}

// After a power cut a scheduled prune runs before the recorder has repaired its
// log. The checkpoint's last record is there, but a page before it is not.
int prune_before_the_repair() {
  Dir d;
  const size_t size = record_size(u32(book(100, 1).size()));
  int n = 0;
  {
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    for (; n < 900;) n++, copy(a, 100, n), copy(b, 100, n);
  }
  CHECK(checkpoint_runs(d.path));
  for (char name : {'A', 'B'}) {
    auto files = log_files(d.path, name);
    while (!more_after(map_log(log_path(d.path, name, files.back())), 0, 0)) files.pop_back();
    zero(log_path(d.path, name, files.back()), 4096, 4096);
  }
  CHECK(size < 4096);
  auto pruned = output("tool prune --dir " + d.path);  // It may refuse. Then there is nothing to fear.
  LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
  CHECK(!a.damage().empty() && !b.damage().empty());
  for (int i = 0; i < 100; i++) n++, copy(a, 200, n), copy(b, 200, n);
  pid_t e = start({"engine", "--dir", d.path});
  usleep(500'000);
  bool up = alive(e);
  auto v = output("tool view --dir " + d.path);
  if (up) end(e, SIGTERM);
  if (!up) fprintf(stderr, "  the engine cannot start. pruned: %s  A: %s\n", pruned.c_str(), why(d.path, 'A').c_str());
  CHECK(up && field(v, "bid") == 200);
  return 0;
}

// The file in use is lost while the spare ones after it are not. Readers say so.
// A recorder that restarts must not make a new empty one and use the numbers again.
int recorder_hides_a_missing_file() {
  Dir d;
  u64 before = 0;
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 1; i <= 40; i++) copy(w, 100, i);
    for (int i = 0; i < 200; i++) w.tidy(), usleep(1000);  // As the recorder does, so the spare files exist.
    before = w.seq();
  }
  auto files = log_files(d.path, 'A');
  while (!more_after(map_log(log_path(d.path, 'A', files.back())), 0, 0)) files.pop_back();
  std::filesystem::remove(log_path(d.path, 'A', files.back()));
  CHECK(why(d.path, 'A').find("missing") != std::string::npos);
  try {
    LogWriter w(d.path, 'A', 4096);
    if (w.seq() == before || !w.damage().empty()) return 0;
    fprintf(stderr, "  %llu records are gone, their numbers are used again, and nobody says so. Reader: \"%s\"\n",
            (unsigned long long)(before - w.seq()), why(d.path, 'A').c_str());
  } catch (const std::exception&) {
    return 0;  // Refusing is loud too.
  }
  return 1;
}

// "Nothing is thrown away." Two accidents in one file, one after the other.
int second_cut_keeps_the_first_evidence() {
  Dir d;
  const size_t size = record_size(u32(book(100, 1).size()));
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 1; i <= 25; i++) copy(w, 100, i);  // Into a second file.
  }
  hurt(log_path(d.path, 'A', 1), 10 * size + sizeof(Rec) + 3);
  auto kept = log_path(d.path, 'A', 1) + ".damaged", next = log_path(d.path, 'A', 2) + ".damaged";
  {
    LogWriter w(d.path, 'A', 4096);
    CHECK(w.seq() == 10 && !w.damage().empty());
    copy(w, 100, 11);
  }
  auto one = slurp(kept), two = slurp(next);
  CHECK(more_after(map_log(next), 0, 0));
  hurt(log_path(d.path, 'A', 1), 5 * size + sizeof(Rec) + 3);
  LogWriter w(d.path, 'A', 4096);
  CHECK(w.seq() == 5);
  std::vector<std::string> all;
  for (auto& e : std::filesystem::directory_iterator(d.path)) all.push_back(slurp(e.path().string()));
  bool first = std::count(all.begin(), all.end(), one), second = std::count(all.begin(), all.end(), two);
  if (!first || !second) fprintf(stderr, "  first damaged file kept: %d. The good file after it kept: %d\n", first, second);
  CHECK(first && second);
  return 0;
}

// A repair is interrupted half way, by a full disk or a kill. The next start
// must still say that something was lost.
int interrupted_repair_is_still_loud() {
  Dir d;
  std::string page(4096 - sizeof(Rec), 'x');  // Records that end where a page does.
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 0; i < 20; i++) w.add(rec(page.size()), page.data());  // 16 in the first file.
  }
  zero(log_path(d.path, 'A', 1), 15 * 4096, 4096);  // Its last page was lost. Four records come after it.
  room_for_files(false);
  std::string said;
  try {
    LogWriter w(d.path, 'A', 65536);
  } catch (const std::exception& e) {
    said = e.what();
  }
  room_for_files(true);
  CHECK(!said.empty());  // "No room" is all it said.
  LogWriter w(d.path, 'A', 65536);
  if (w.damage().empty()) fprintf(stderr, "  first start: \"%s\". Second start: nothing wrong, %llu of 20 records\n", said.c_str(), (unsigned long long)w.seq());
  CHECK(!w.damage().empty());
  return 0;
}

// A power cut leaves part of a big record in a file that does not count as in
// use. The recorder later writes small records over it. A reader must never see
// what lies behind them.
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
  LogWriter w(d.path, 'A', 65536);
  CHECK(w.seq() == 15 && w.damage().empty());  // One second of loss is allowed.
  LogReader r(d.path, 'A');
  for (int i = 0; i < 100; i++) {
    copy(w, 100, i + 1);
    try {
      count(r);
    } catch (const std::exception& e) {
      fprintf(stderr, "  record %llu was just written by a healthy recorder. Reader: %s\n", (unsigned long long)w.seq(), e.what());
      return 1;
    }
  }
  return 0;
}

// The last second is lost in a power cut, which is allowed. The answers made from
// it were right. The proof must not call them wrong.
int answers_from_a_lost_second() {
  Dir d;
  const size_t size = record_size(u32(book(100, 1).size()));
  {
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    pid_t e = start({"engine", "--dir", d.path, "--audit-every", "1"});
    for (int i = 1; i <= 20; i++) copy(a, 100 + i, i), copy(b, 100 + i, i), usleep(5000);
    usleep(300'000);
    CHECK(alive(e));
    end(e, SIGTERM);
  }
  CHECK(field(output("tool verify --dir " + d.path), "answers_wrong") == 0);
  for (char name : {'A', 'B'}) zero(log_path(d.path, name, 1), 15 * size, 5 * size);
  LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
  CHECK(a.seq() == 15 && a.damage().empty());
  for (int i = 16; i <= 40; i++) copy(a, 200 + i, i), copy(b, 200 + i, i);
  auto v = output("tool verify --dir " + d.path);
  if (field(v, "answers_wrong") > 0) fprintf(stderr, "  %.90s\n", v.c_str());
  CHECK(field(v, "answers_wrong") == 0);
  return 0;
}

// DIR/boot is lost while everything runs, then one recorder restarts. The other
// copy is live and perfect.
int lost_boot_file() {
  Dir d;
  LogWriter b(d.path, 'B', 1 << 20);
  b.add(mark(Close, now_ns(), boot_number(d.path)), nullptr);
  usleep(1'100'000);  // The new number is the time of day in seconds.
  std::filesystem::remove(d.path + "/boot");
  LogWriter a(d.path, 'A', 1 << 20);
  a.add(mark(Close, now_ns(), boot_number(d.path)), nullptr);
  copy(b, 100, 1);
  a.add(mark(Tick, now_ns()), nullptr);
  auto s = std::make_unique<State>();
  LogReader ra(d.path, 'A'), rb(d.path, 'B');
  Rec x;
  const char* p;
  while (ra.next(x, p)) s->apply(0, x, p);
  while (rb.next(x, p)) s->apply(1, x, p);
  if (!s->quote(0).venues) fprintf(stderr, "  B is live and has a price, and it is not used\n");
  CHECK(s->quote(0).venues == 1);
  return 0;
}

// A recorder for a log that no reader has.
int wrong_name() {
  Dir d;
  pid_t r = start({"recorder", "--dir", d.path, "--name", "C", "--port", d.path + "/feed", "--file-mb", "1"});
  bool refused = until([&] { return !alive(r); });
  if (!refused) fprintf(stderr, "  it records into C-00000001.log, which nothing ever reads\n");
  CHECK(refused);
  return 0;
}

// The engine is killed, not stopped. Only its age then says so.
int killed_engine_says_ready() {
  Dir d;
  LogWriter a(d.path, 'A', 1 << 20), b(d.path, 'B', 1 << 20);
  const i64 boot = boot_number(d.path);
  a.add(mark(Close, now_ns(), boot), nullptr), b.add(mark(Close, now_ns(), boot), nullptr);
  pid_t e = start({"engine", "--dir", d.path});
  CHECK(until([&] {
    copy(a, 100, 1);
    return field(output("tool view --dir " + d.path), "ready") == 1;
  }));
  end(e, SIGKILL);
  usleep(3'000'000);
  auto v = output("tool view --dir " + d.path);
  if (field(v, "ready") == 1) fprintf(stderr, "  dead for %.0f ms, ready 1\n", field(v, "engine_age_ms"));
  CHECK(field(v, "ready") == 0);
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  std::string me = argv[0];
  programs = me.find('/') == std::string::npos ? "." : me.substr(0, me.rfind('/'));
  if (argc > 1 && std::string(argv[1]) == "crashes") return crashes_main(1, argv);
  int bad = 0;
  for (auto [name, test] : std::initializer_list<std::pair<const char*, int (*)()>>{
           {"pruning never stops a slow engine", prune_under_a_slow_engine},
           {"old damage in one log does not last for ever", old_damage_is_for_ever},
           {"a prune before the repair leaves a usable log", prune_before_the_repair},
           {"a recorder notices a missing file", recorder_hides_a_missing_file},
           {"a second cut keeps what the first one kept", second_cut_keeps_the_first_evidence},
           {"an interrupted repair is still reported", interrupted_repair_is_still_loud},
           {"old bytes in a spare file are never read", old_bytes_in_a_spare_file},
           {"answers from a lost second are not called wrong", answers_from_a_lost_second},
           {"a lost boot file does not hide a live copy", lost_boot_file},
           {"a recorder with a name nobody reads is refused", wrong_name},
           {"a killed engine is not ready", killed_engine_says_ready}}) {
    if (argc > 1 && argv[1] != std::string(name)) continue;
    int r = 1;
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
