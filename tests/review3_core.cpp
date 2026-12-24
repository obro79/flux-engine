// Third review of the core. Each test is named after a promise that the notes or
// the comments make. All of them fail on b5cdf9d, but for the ones called "guard:".
// Those pass, and fail when the line they are about is taken out. No other test does.
// "mend of a growing log" and "a recorder starts during a prune" wait for a moment that
// does not come in every run.
//
//     make all build/review3_core && build/review3_core ["one test"]
#define main crashes_main
#include "crashes.cpp"
#undef main

namespace {
std::string mend(const Dir& d, int* code, char name = 'A') { return output(std::string("tool mend --name ") + name + " --dir " + d.path + " 2>&1", code); }
// Can a program that starts now read this log to its end?
std::string readable(const Dir& d, size_t s) {
  State state;
  std::array<Place, 2> at{};
  checkpoint::restore(d.path, state, at);
  LogReader r(d.path, char('A' + s), at[s]);
  return read_on(r);
}
// What a power cut may take from the end of a file that was saved only up to here.
void lose_after(const std::string& path, size_t saved) {
  const size_t page = size_t(getpagesize()), from = (saved + page - 1) / page * page, all = std::filesystem::file_size(path);
  if (from < all) zero(path, from, all - from);
}

// Prune forces the beginning it writes down onto the disk, "or it would not outlive a
// power cut". It saves only the header of that record. When the rest of the record is
// on another page and is lost, the recorder cuts the record away, and the log that is
// left does not begin anywhere. Both logs go the same way.
int power_cut_after_a_prune() {
  Dir d;
  std::string big(40'000, 'x');  // A Coinbase snapshot is far larger.
  {
    LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
    for (auto* w : {&a, &b}) {
      for (int i = 1; i <= 400; i++) live(*w, 100, i);
      w->add(rec(big.size(), u16(Coinbase * kAssets), Coinbase, now_ns()), big.data());
    }
  }
  CHECK(save_checkpoint(d));
  // The real tool, but it writes down how much of a file it saved.
  auto build = "c++ -std=c++20 -O1 -march=native -pthread -include " + programs + "/../tests/review3_saved.h " + programs + "/../src/tool.cpp -o " + programs + "/tool_saved";
  CHECK(!system(build.c_str()));
  CHECK(field(output("tool_saved prune --dir " + d.path), "deleted") > 0);
  State s;
  std::array<Place, 2> base{};
  CHECK(checkpoint::load(d.path + "/base", s, base) && base[0].seq == 401 && base[1].seq == 401);
  for (size_t k = 0; k < 2; k++) {
    auto path = log_path(d.path, char('A' + k), base[k].file);
    lose_after(path, std::stoul(slurp(path + ".saved")));
  }
  LogWriter a(d.path, 'A', 65536), b(d.path, 'B', 65536);
  fprintf(stderr, "  the recorders go on after record %llu, and the logs begin after record 401\n", (unsigned long long)a.seq());
  for (int i = 401; i <= 450; i++) live(a, 200, i), live(b, 200, i);
  pid_t e = start({"engine", "--dir", d.path});
  const bool up = until([&] { return field(view(d), "bid") == 200; });
  int code = 0;
  if (!up) fprintf(stderr, "  no engine: %s. mend: %s", readable(d, 0).c_str(), mend(d, &code).c_str());
  CHECK(up && alive(e));
  return 0;
}

// mend writes down where the log now begins and saves nothing of the log. Its own
// instructions say: restart the recorder, then run it. So that place is new.
int power_cut_after_a_mend() {
  Pair x;
  x.more();
  hurt(log_path(x.d.path, 'A', 1), sizeof(Rec) + 3);
  x.a->sync(true);  // Everything so far is safe.
  x.restart();
  int code = 1;
  mend(x.d, &code);
  CHECK(!code);
  x.a.reset();
  State s;
  std::array<Place, 2> base{};
  CHECK(checkpoint::load(x.d.path + "/base", s, base));
  zero(log_path(x.d.path, 'A', base[0].file), base[0].offset, 4096 - base[0].offset);  // Written after the last save.
  x.restart();
  x.more();
  auto why = readable(x.d, 0);
  if (!why.empty()) fprintf(stderr, "  %s. mend: %s", why.c_str(), mend(x.d, &code).c_str());
  CHECK(why.empty() || !code);
  return 0;
}

// Everybody stops at a first file that is gone. mend begins at the first file it
// finds, so it says that nothing is wrong, and the log stays out for ever.
int mend_sees_a_lost_first_file() {
  Pair x;
  x.more();
  std::filesystem::remove(log_path(x.d.path, 'A', 1));
  x.restart();
  x.more();
  CHECK(has(readable(x.d, 0), "missing or cannot be read"));
  int code = 0;
  auto said = mend(x.d, &code);
  if (code) fprintf(stderr, "  %s", said.c_str());
  CHECK(!code && readable(x.d, 0).empty());
  return 0;
}

// The first page of an old file was lost, which is the accident of the test "a hole in
// an older file stops readers". Everybody stops there. mend takes a file whose first
// word is zero for a spare one, and says that nothing is wrong.
int mend_sees_a_lost_first_page() {
  for (u64 file : {1, 3}) {
    Pair x;
    x.more();
    zero(log_path(x.d.path, 'A', file), 0, 4096);
    x.restart();
    x.more();
    CHECK(!readable(x.d, 0).empty());
    int code = 0;
    auto said = mend(x.d, &code);
    if (code) fprintf(stderr, "  readers: %s. mend: %s", readable(x.d, 0).c_str(), said.c_str());
    CHECK(!code && readable(x.d, 0).empty());
  }
  return 0;
}

// A pruned log begins in the middle of its first file. One bit goes bad before that
// place. prune says "restart its recorder first". That cuts the beginning away.
int damage_before_the_beginning() {
  Pair x;
  x.more(110);
  CHECK(save_checkpoint(x.d) && x.prune() > 0);
  State s;
  std::array<Place, 2> base{};
  CHECK(checkpoint::load(x.d.path + "/base", s, base) && base[0].offset > 2 * kSize);
  hurt(log_path(x.d.path, 'A', base[0].file), kSize + sizeof(Rec) + 3);
  x.restart();
  x.more();
  int code = 0;
  auto why = readable(x.d, 0), said = mend(x.d, &code);
  if (!why.empty()) fprintf(stderr, "  %s. mend: %s", why.c_str(), said.c_str());
  CHECK(why.empty() || !code);
  return 0;
}

// The first page of the newest file and the end of the one before it were lost. Two
// whole pages of finished records after them were not. The recorder takes the file
// for a spare one and deletes it, without a word and without keeping it.
int a_file_with_a_lost_first_page_is_kept() {
  Dir d;
  std::string text(4096 - sizeof(Rec), 'x');
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 0; i < 22; i++) w.add(rec(text.size()), text.data());  // 15 in the first file, 7 in the second.
  }
  zero(log_path(d.path, 'A', 1), 14 * 4096, 2 * 4096);
  zero(log_path(d.path, 'A', 2), 0, 4096);
  CHECK(more_after(map_log(log_path(d.path, 'A', 2)), 0, 17));
  LogWriter w(d.path, 'A', 65536);
  bool kept = false;
  for (auto& e : std::filesystem::directory_iterator(d.path)) kept |= has(e.path().string(), ".damaged");
  fprintf(stderr, "  it goes on after record %llu of 22. Said so: %d. Kept: %d\n", (unsigned long long)w.seq(), !w.damage().empty(), kept);
  CHECK(!w.damage().empty() && kept);
  return 0;
}

// One of the empty files made ahead cannot be read. Nothing is lost, but the recorder
// refuses to start, says that a file is damaged from its first byte, and names mend.
// mend says that nothing is wrong.
int an_unreadable_spare_file() {
  Dir d;
  {
    LogWriter w(d.path, 'A', 4096);
    for (int i = 1; i <= 50; i++) live(w, 100, i);
    for (int i = 0; i < 300; i++) w.tidy(), usleep(1000);
  }
  const u64 used = last_in_use(d.path, 'A'), last = log_files(d.path, 'A').back();
  CHECK(last >= used + 2);
  std::filesystem::resize_file(log_path(d.path, 'A', last), 0);
  try {
    LogWriter w(d.path, 'A', 4096);
    CHECK(w.seq() == 50);
  } catch (const std::exception& e) {
    int code = 0;
    fprintf(stderr, "  %s\n  mend: %s", e.what(), mend(d, &code).c_str());
    return 1;
  }
  return 0;
}

// Everyone who reads old log files shares a lock with prune, except a recorder that is
// starting. It lists the files, prune deletes the last but one, and the recorder says
// that the log is damaged.
int recorder_starts_during_a_prune() {
  Pair x;
  x.more(3000);
  x.a.reset(), x.b.reset();
  CHECK(save_checkpoint(x.d));
  int refused = 0;
  std::string why;
  std::mt19937 rnd(1);
  for (int round = 0; round < 60; round++) {
    Dir d;
    std::filesystem::copy(x.d.path, d.path);
    const u64 last = last_in_use(d.path, 'A'), aim = last - 2 - rnd() % 30;
    pid_t p = start({"tool", "prune", "--dir", d.path});
    const auto gone = log_path(d.path, 'A', aim);
    for (i64 end = now_ns() + 5'000'000'000; now_ns() < end && !access(gone.c_str(), F_OK);) {
    }
    try {
      LogWriter w(d.path, 'A', 4096);
    } catch (const std::exception& e) {
      refused++, why = e.what();
    }
    until([&] { return !alive(p); });
    LogWriter again(d.path, 'A', 4096);  // Nothing was wrong.
    CHECK(again.seq() == 3001 && again.damage().empty());
  }
  if (refused) fprintf(stderr, "  %d of 60 starts: %s\n", refused, why.c_str());
  CHECK(!refused);
  return 0;
}

// mend reads a log while its recorder writes, as its instructions say. The recorder
// changes file while mend looks for records after the end, and a good log "stopped too early".
int mend_of_a_growing_log() {
  Dir d;
  LogWriter w(d.path, 'A', 4 << 20);
  std::atomic<bool> stop = false;
  std::thread writer([&] {
    for (int i = 1; !stop; i++) {
      live(w, 100, i);
      if (i % 500 == 0) w.tidy(), usleep(500);
    }
  });
  int bad = 0;
  std::string why;
  for (int i = 0; i < 100 && !bad; i++) {
    int code = 0;
    auto said = mend(d, &code);
    if (!has(said, "nothing is wrong")) bad++, why = said;
  }
  stop = true;
  writer.join();
  if (bad) fprintf(stderr, "  after %llu good records: %s", (unsigned long long)w.seq(), why.c_str());
  CHECK(!bad);
  return 0;
}

// The checkpoint program says when it goes on without a log, but not if it never read
// any of it.
int a_checkpoint_without_a_log_says_so() {
  Pair x;
  x.more();
  std::filesystem::remove(log_path(x.d.path, 'A', 1));
  pid_t c = fork();
  if (!c) {
    freopen((x.d.path + "/said").c_str(), "w", stderr);
    auto tool = programs + "/tool";
    execl(tool.c_str(), tool.c_str(), "checkpoint", "--every-ms", "20", "--dir", x.d.path.c_str(), nullptr);
    _exit(127);
  }
  started.push_back(c);
  CHECK(until([&] { return std::filesystem::exists(x.d.path + "/checkpoint"); }));
  usleep(300'000);
  end(c, SIGKILL);
  CHECK(has(slurp(x.d.path + "/said"), "without log A"));
  return 0;
}

// The recording made by import_frames.py is one file with no room for a mark. A
// recorder that goes on in it writes the mark past the end of the file.
int a_file_with_no_room_for_a_mark() {
  Dir d;
  std::string text(4096 - sizeof(Rec), 'x');
  {
    LogWriter w(d.path, 'A', 65536);
    for (int i = 0; i < 8; i++) w.add(rec(text.size()), text.data());
  }
  std::filesystem::resize_file(log_path(d.path, 'A', 1), 8 * 4096);
  for (int i = 2; i <= 4; i++) std::filesystem::remove(log_path(d.path, 'A', u64(i)));
  CHECK(read_all(d.path, 'A').empty());
  pid_t pid = fork();
  if (!pid) {
    LogWriter w(d.path, 'A', 65536);
    live(w, 100, 1);
    _exit(0);
  }
  int how = 0;
  waitpid(pid, &how, 0);
  auto why = read_all(d.path, 'A');
  if (WIFSIGNALED(how) || !why.empty()) fprintf(stderr, "  the recorder ended by signal %d. %s\n", WIFSIGNALED(how) ? WTERMSIG(how) : 0, why.c_str());
  CHECK(WIFEXITED(how) && why.empty());
  return 0;
}

// Only the lock on the folder keeps prune away from everybody who reads old files.
// Prune may not run while one of them shares it, and they may not begin while it runs.
int folder_lock() {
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
}  // namespace

int main(int argc, char** argv) {
  std::string me = argv[0];
  programs = me.find('/') == std::string::npos ? "." : me.substr(0, me.rfind('/'));
  int bad = 0;
  for (auto [name, test] : std::initializer_list<std::pair<const char*, int (*)()>>{
           {"a power cut after a prune", power_cut_after_a_prune},
           {"a power cut after a mend", power_cut_after_a_mend},
           {"mend sees a lost first file", mend_sees_a_lost_first_file},
           {"mend sees a lost first page", mend_sees_a_lost_first_page},
           {"damage before the beginning of a pruned log", damage_before_the_beginning},
           {"a file with a lost first page is kept", a_file_with_a_lost_first_page_is_kept},
           {"a spare file that cannot be read", an_unreadable_spare_file},
           {"a recorder starts during a prune", recorder_starts_during_a_prune},
           {"mend of a growing log", mend_of_a_growing_log},
           {"a checkpoint without a log says so", a_checkpoint_without_a_log_says_so},
           {"a file with no room for a mark", a_file_with_no_room_for_a_mark},
           {"guard: the lock on the folder", folder_lock}}) {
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
