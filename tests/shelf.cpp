// What a machine of the exchange deletes (src/safe_files.hpp), on real files: old parts of the
// released log and old snapshots. Too little fills the disk, too much and a start is not possible.
// And whether it notices that its released log says something else than its journal.
// And in which order all that reaches the disk, because no test can cut the power of a real one.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// Every sync from here on is written down: which file or folder, and how large it was.
struct Synced {
  std::string name;
  long long size;
  bool full = true;  // Also out of the drive's own cache. On Linux every sync does that.
};
inline std::vector<Synced> synced;
// A disk that takes nothing for as long as this says so. Or it does all but force finished files of the released log.
inline std::atomic<bool> stuck{false}, saves_none{false};
inline void note_sync(int fd, bool full = true) {
  char path[1024]{};
#if defined(__APPLE__)
  fcntl(fd, F_GETPATH, path);
#else
  if (readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), path, sizeof path - 1) < 0) return;
#endif
  struct stat s;
  if (fstat(fd, &s)) return;
  const std::string all = path;
  while (stuck || (saves_none && all.ends_with(".log"))) usleep(1000);
  static std::mutex one;  // The log makes and saves its files on threads.
  const std::lock_guard g(one);
  synced.push_back({S_ISDIR(s.st_mode) ? "folder" : all.substr(all.rfind('/') + 1), S_ISDIR(s.st_mode) ? 0 : (long long)s.st_size, full});
}
inline int noted_fsync(int fd) {
#if defined(__APPLE__)
  note_sync(fd, false);
#else
  note_sync(fd);
#endif
  return fsync(fd);
}
#define fsync noted_fsync
#if defined(__APPLE__)
template <class... Rest>
int noted_fcntl(int fd, int what, Rest... rest) {
  if (what == F_FULLFSYNC) note_sync(fd);
  return fcntl(fd, what, rest...);
}
#define fcntl noted_fcntl
#else
inline int noted_fdatasync(int fd) { return note_sync(fd), fdatasync(fd); }
#define fdatasync noted_fdatasync
#endif

// And how many bytes each save of a mapped file was.
inline std::vector<size_t> saved_maps;
inline int noted_msync(void* at, size_t size, int how) {
  while (stuck) usleep(1000);
  static std::mutex one;
  const std::lock_guard g(one);
  saved_maps.push_back(size);
  return msync(at, size, how);
}
#define msync noted_msync

// Or it takes only so many bytes more. Negative: all there are.
inline std::atomic<long long> takes{-1};
inline std::atomic<int> waiting{0};  // How many write() calls it holds up.
inline ssize_t stuck_write(int fd, const void* p, size_t n) {
  waiting++;
  while (stuck || !takes) usleep(1000);
  waiting--;
  if (const long long most = takes; most > 0) n = std::min(n, size_t(most)), takes -= (long long)n;
  return write(fd, p, n);
}
#define write stuck_write

#include "safe_files.hpp"
using namespace flux;

namespace {
constexpr u64 kSize = 1000;
struct Folder {
  std::string dir;
  Folder() {
    char name[] = "/tmp/flux-shelf-XXXXXX";
    if (!mkdtemp(name)) fail("make a folder");
    dir = name;
  }
  ~Folder() { std::filesystem::remove_all(dir); }
  void log(u64 n) { write(log_path(dir, 'R', n), std::string(kSize, 'r')); }
  // One of all up to record `seq`. The log goes on from it in file `file`.
  static std::string snapshot(u64 seq, u64 file) {
    const Place at{file, 0, seq, 0};
    return std::string(sizeof(u32) + sizeof(u64), 'x') + std::string(bytes(at)) + "and more";
  }
  void write(const std::string& path, const std::string& all) {
    const File f(path, O_RDWR | O_CREAT | O_TRUNC);
    write_all(f.fd, all, path);
  }
  std::set<u64> logs() const {
    const auto all = log_files(dir, 'R');
    return {all.begin(), all.end()};
  }
  std::set<u64> snapshots() const {
    const auto all = snapshot::all(dir, 'R');
    return {all.begin(), all.end()};
  }
};
std::set<u64> from_to(u64 a, u64 b) {
  std::set<u64> all;
  for (; a <= b; a++) all.insert(a);
  return all;
}
// A copy that has just started with these records in its journal.
struct Started : World {
  pair::Pair node{0, {}};
  explicit Started(const std::vector<i64>& times) {
    pair::State s;
    s.whose = 0;
    std::string journal = pair::stored_form(pair::kState, pair::bytes_of(s));
    for (u64 i = 0; i < times.size(); i++) {
      Rec r{};
      r.len = 8, r.kind = Frame, r.t = times[i];
      const std::string data = std::string(bytes(r)) + "contents";
      journal += pair::stored_form(i + 1, std::string(pair::bytes_of(pair::EntryHead{1, i + 1, pair::kFirstClient, u32(data.size())})) + data);
    }
    node.start(*this, journal);
  }
  i64 now() override { return 1; }
  void send(NodeId, std::string_view) override {}
  void wake_at(i64) override {}
  void append(std::string_view) override {}
  void flush() override {}
};
// Waits until that is so, but not for ever.
template <class F>
bool soon(F so) {
  for (int i = 0; i < 10'000 && !so(); i++) usleep(1000);
  return so();
}
int bad = 0;
void expect(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  bad += !ok;
}

// The tail of a journal that is not synced (src/pair_tail.hpp). A program of our own writes numbered records to it, begins a
// new part now and then and drops old ones, and is killed at any moment. `told` is the last number that it called safe.
void tail_of_the_journal() {
  constexpr u64 kTail = 1 << 16;  // Small, so that it goes round all the time and is often full.
  const auto told = static_cast<std::atomic<u64>*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0));
  const auto record = [](u64 n) { return pair::stored_form(n, std::string(pair::bytes_of(pair::EntryHead{1, n, 9, 0})) + std::string(n * 37 % 300, 'r')); };
  const auto part = [](u64 n) {
    pair::Part p{};
    p.seq = n;
    return pair::stored_form(pair::kPart, pair::bytes_of(p));
  };
  // The numbers in it, which must have no hole. A part repeats the last one before it.
  const auto last_in = [](const std::string& stored) {
    u64 last = 0;
    const size_t good = pair::each_stored(stored, [&](u64 what, std::string_view body) {
      const u64 n = what == pair::kPart ? pair::take<pair::Part>(body).seq : what;
      if (last && n != last + (what != pair::kPart)) last = ~u64(0) / 2;
      else last = n;
    });
    return good == stored.size() ? last : 0;
  };
  Folder d;
  const std::string path = d.dir + "/journal";
  // Runs `f` in a program that ends with kill -9, by itself or by us after so many microseconds.
  const auto killed = [](auto f, useconds_t after = 0) {
    const pid_t child = fork();
    if (!child) f(), kill(getpid(), SIGKILL);
    if (after) usleep(after), kill(child, SIGKILL);
    int how = 0;
    waitpid(child, &how, 0);
    return WIFSIGNALED(how) && WTERMSIG(how) == SIGKILL;
  };

  // The disk takes nothing at all. What was added is safe at once all the same, and there after a kill.
  *told = 0;
  const bool ended = killed([&] {
    pair::Journal j(path, true, false, kTail);
    j.add(record(1)), j.flush();
    stuck = true;
    const i64 began = now_ns();
    for (u64 n = 2; n <= 100; n++) j.add(record(n)), j.write_out();
    j.add_part(part(100)), j.add(record(101)), j.flush(), j.keep_parts(1);
    if (now_ns() - began < 500'000'000) *told = 101;
    kill(getpid(), SIGKILL);  // Now, because an ordinary end waits for the disk.
  });
  expect(ended && *told == 101, "nobody waits for a disk that takes nothing");
  {
    const pair::Journal j(path, false, false, kTail);
    expect(last_in(j.stored) == 101, "what waited for the disk is there after a kill");
    expect(std::filesystem::exists(path + "-2"), "and the new part has begun");
  }

  // Killed at any moment, also in a start that does what the one before did not get to.
  u64 last = 101;
  int holes = 0, lost = 0;
  for (int i = 0; i < 60; i++) {
    *told = last;
    killed([&] {
      pair::Journal j(path, false, false, kTail);
      for (u64 n = last + 1;; n++) {
        j.add(record(n));
        if (n % 7 == 0) j.flush(), *told = n;
        if (n % 1000 == 0) j.add_part(part(n)), j.flush(), j.keep_parts(2);
      }
    }, useconds_t(3000 + i * 1103 % 40'000));
    if (i % 3 == 0) killed([&] { pair::Journal(path, false, false, kTail).flush(); }, useconds_t(300 + i * 211 % 5000));
    const pair::Journal j(path, false, false, kTail);
    const u64 now = last_in(j.stored);
    lost += now < *told, holes += now > ~u64(0) / 4, last = now;
  }
  expect(last > 50'000, "the program that is killed got something done");
  expect(!holes && !lost, "what it had called safe is there after each kill, in order and once");
  expect(pair::journal_parts(path).size() < 6, "old parts go");

  // With syncs there is no tail, and an old one must not come back later.
  {
    pair::Journal j(path, false, true);
    expect(!std::filesystem::exists(path + "-tail") && last_in(j.stored) == last, "a journal that is synced has no tail");
  }

  // A tail that is full waits for the disk, so it never takes more than its size.
  const bool full = killed([&] {
    pair::Journal j(path, false, false, kTail);
    stuck = true;
    *told = 0;
    std::thread other([&] { usleep(100'000), *told = 1, stuck = false; });
    for (u64 n = last + 1; n <= last + 2000; n++) j.add(record(n)), j.flush();
    *told += 1;
    other.join();
  });
  expect(full && *told == 2 && last_in(pair::Journal(path, false, false, kTail).stored) == last + 2000, "more than the tail holds waits for the disk, and nothing is lost");

  // A large tail is full, and then the disk takes a part of it. There is room for as much at once, and not only when all is written.
  constexpr u64 kLarge = 8 << 20;
  Folder e;
  const std::string large = e.dir + "/journal";
  {
    std::atomic<u64> added{0};
    u64 n = 1;
    pair::Journal j(large, true, false, kLarge);
    stuck = true;
    j.add(record(1)), j.write_out();
    soon([] { return waiting > 0; });  // Its thread has only that one in hand.
    std::thread trades([&] {
      while (added < kLarge + kLarge / 8) {
        const std::string some = record(++n);
        j.add(some), j.write_out(), added += some.size();
      }
    });
    const bool filled = soon([&] { return added > kLarge - 1000; });
    takes = 3 << 20, stuck = false;
    const bool goes_on = soon([&] { return added >= kLarge + kLarge / 8; });
    takes = -1;
    trades.join();
    expect(filled && goes_on, "when the disk has taken a part of a full tail, there is room for as much");
    last = n;
  }
  // Killed while it writes much that waited, or while the next start does.
  holes = lost = 0;
  for (int i = 0; i < 20; i++) {
    *told = last;
    killed([&] {
      pair::Journal j(large, false, false, kLarge);
      stuck = true;
      for (u64 n = last + 1; n <= last + 20'000; n++) {
        j.add(record(n));
        if (n % 3000 == 0) j.add_part(part(n)), j.flush(), j.keep_parts(2);
      }
      j.flush(), *told = last + 20'000;
      stuck = false;
      usleep(useconds_t(i * 397 % 4000 + 1));
      kill(getpid(), SIGKILL);  // Here, because an ordinary end writes all of it.
    });
    if (i % 2) killed([&] { pair::Journal(large, false, false, kLarge).flush(); }, useconds_t(1000 + i * 433 % 6000));
    const u64 now = last_in(pair::Journal(large, false, false, kLarge).stored);
    lost += now < *told, holes += now > ~u64(0) / 4, last = now;
  }
  expect(!holes && !lost && last > 400'000, "nor is anything lost when a program is killed with much still to write");
}

// The released log of a program without syncs may be behind the disk, by as much as it was told and not more.
void released_log_behind_the_disk() {
  constexpr u64 kFile = 1 << 16, kBehind = 1 << 20, kSpare = 17;
  const std::string text(1000, 't');
  Rec r{};
  r.len = 1000, r.kind = Frame;
  const u64 one = record_size(r.len), in_file = (kFile - 8) / one;
  // Writes that many records while the disk is as `hold` says. How many it had written when it could not go on, and all it wrote.
  const auto held = [&](const std::string& dir, u64 behind, u64 count, std::atomic<bool>& hold, u64 least) {
    std::atomic<u64> wrote{0};
    LogWriter log(dir, 'R', kFile, {}, behind);
    const size_t files = log_files(dir, 'R').size() + (behind ? kSpare : 3) - 1;
    soon([&] { return log.tidy(), log_files(dir, 'R').size() >= files; });
    usleep(20'000), log.tidy();
    hold = true;
    std::thread trades([&] {
      for (u64 n = 0; n < count; n++) log.add(r, text.data()), log.tidy(), wrote++;
    });
    const bool enough = soon([&] { return wrote >= least; });
    usleep(200'000);
    const u64 then = wrote;
    hold = false;
    trades.join();
    return enough ? then : 0;
  };
  const auto read_all = [&](const std::string& dir) {
    LogReader all(dir, 'R');
    const char* p;
    for (Rec x; all.next(x, p);) {}
    all.check_end();
    return all.seq();
  };
  const u64 count = 40 * in_file;
  forced = false;
  {
    Folder d;
    const u64 n = held(d.dir, kBehind, count, stuck, kBehind / one);
    expect(n >= kBehind / one, "a released log goes on from file to file while the disk takes nothing");
    expect(n <= (kSpare + 1) * in_file, "but not for ever");
    expect(read_all(d.dir) == count, "and all of it is there");
    // Whoever starts next saves what the one before left, before anybody waits for it.
    std::atomic<bool> works{false};
    saves_none = true;
    std::thread disk([&] { usleep(200'000), works = true, saves_none = false; });
    const LogWriter again(d.dir, 'R', kFile, {}, kBehind);
    const bool waited = works;
    disk.join();
    expect(waited, "a start saves what was not on the disk yet");
  }
  {  // Killed right after a file said that it goes on in the next one: that one is in use, and empty.
    Folder d;
    held(d.dir, kBehind, 3 * in_file, stuck, 1);
    const u64 last = last_in_use(d.dir, 'R'), before = log_files(d.dir, 'R').size();
    {
      Map m = map_log(log_path(d.dir, 'R', last), true);
      const bool begins = LogReader(d.dir, 'R').seq() == 0 && last == 3;
      expect(begins && before > last + 10, "a log that may be behind has many spare files");
    }
    LogWriter(d.dir, 'R', kFile).add(r, text.data());
    Map m = map_log(log_path(d.dir, 'R', 4), true);
    memset(m.data(), 0, m.size());
    drop_spares(d.dir, 'R');
    const auto left = log_files(d.dir, 'R');
    expect(last_in_use(d.dir, 'R') == 3 && std::vector<u64>(left.begin(), left.end()) == std::vector<u64>{1, 2, 3, 4}, "the spare files go, but not the one where the log goes on");
    expect(read_all(d.dir) == 3 * in_file && LogWriter(d.dir, 'R', kFile).seq() == 3 * in_file, "and nothing else is lost");
  }
  {
    Folder d;
    const u64 n = held(d.dir, kBehind, count, saves_none, kBehind / one);
    expect(n >= kBehind / one && n <= (kSpare + 2) * in_file, "what is written and not on the disk has a limit too, also while there are new files");
  }
  {
    Folder d;
    const u64 n = held(d.dir, 0, count, saves_none, in_file);
    expect(n >= in_file && n <= 2 * in_file, "a log that is not told so never has more than the last two files that are not on the disk");
  }
  forced = true;
}
}  // namespace

int main() try {
  for (u64 keep : {0, 3}) {
    Folder f;
    for (u64 n = 1; n <= 12; n++) f.log(n);
    Shelf shelf(f.dir, keep * kSize);
    shelf.reads = 12;
    for (u64 seq : {200, 500, 800, 1000}) shelf.keep(seq, f.snapshot(seq, seq / 100));
    expect(shelf.kept(500, 0, 1 << 20) == f.snapshot(500, 5) && shelf.kept(500, 3, 4) == f.snapshot(500, 5).substr(3, 4) && shelf.kept(501, 0, 9).empty(), "what was kept can be read again");
    shelf.keep_only({0, 500, 800});
    expect(f.snapshots() == std::set<u64>{500, 800, 1000}, "old snapshots go, and a newer one that the pair has not heard of stays");
    expect(f.logs() == from_to(5 - keep, 12), keep ? "so much of the log stays for other readers" : "the log goes up to where the older snapshot needs it");
    shelf.reads = 6;
    shelf.keep_only({800, 1000});
    expect(f.logs() == from_to(6 - keep, 12), "what our own repair service still reads stays");
    shelf.reads = 12;
    {
      const Lock reader(f.dir, "", "", LOCK_SH);
      shelf.keep_only({800, 1000});
      expect(f.logs() == from_to(6 - keep, 12), "nothing goes while a new reader looks for its place");
    }
    shelf.keep_only({800, 1000});
    expect(f.logs() == from_to(8 - keep, 12), "and it goes after that");
  }
  Folder f;
  f.log(1), f.log(2);
  Shelf shelf(f.dir, 0);
  shelf.reads = 2;
  shelf.keep_only({0});
  expect(f.logs() == from_to(1, 2), "without a snapshot the whole log stays");

  // The first snapshot was bad, so the start looked at it and did without. Then it is taken again.
  Folder h;
  Shelf again(h.dir, 0);
  again.keep(500, std::string(300, 'b'));
  again.kept(500, 0, 1 << 20);
  const std::string good = h.snapshot(500, 5);
  h.write(snapshot::path_of(h.dir, 'R', 0) + ".new", good);
  put_in_place(snapshot::path_of(h.dir, 'R', 0) + ".new", snapshot::path_of(h.dir, 'R', 500));
  expect(again.kept(500, 0, 1 << 20) == good, "a snapshot that was taken again is read, and not the one before under that name");

  // Killed while it stored one from the other machine, each time another one.
  for (u64 seq : {600, 700, 800}) h.write(snapshot::path_of(h.dir, 'R', seq) + ".new", "half");
  const Shelf after(h.dir, 0);
  int halves = 0;
  for (auto& e : std::filesystem::directory_iterator(h.dir)) halves += e.path().extension() == ".new";
  expect(!halves, "half a snapshot does not stay after a start");

  // Another thread deletes, but the name is free at once. So a new file under it must not go with the old one.
  Folder b;
  auto left = [&] {
    std::set<std::string> all;
    for (auto& e : std::filesystem::directory_iterator(b.dir)) all.insert(e.path().filename().string());
    return all;
  };
  b.write(b.dir + "/R-gone-1", "a killed program left this");
  bool stays = left().size() == 1;
  {
    Bin bin(b.dir + "/R-gone-");
    stays &= left().empty();
    for (int i = 0; i < 300; i++) {
      b.write(b.dir + "/same", std::to_string(i));
      bin.take(b.dir + "/same");
      stays &= !left().contains("same");
    }
    b.write(b.dir + "/same", "new");
    bin.take(b.dir + "/not there");
  }
  expect(stays && left() == std::set<std::string>{"same"}, "what is deleted is gone at once, all of it in the end, and nothing else");

  // A machine that comes back again and again, and each time its released log is another one.
  Folder old;
  for (int n = 1; n <= 40; n++) {
    const Started now({n * 1000 + 1, n * 1000 + 2});
    pair::mend_released_log(old.dir, now.node, 1 << 16);
    LogWriter log(old.dir, 'R', 1 << 16);
    while (log.seq() < 2) pair::add_released(log, now.node);
  }
  int stay = 0;
  for (auto& e : std::filesystem::directory_iterator(old.dir)) stay += e.path().filename().string().starts_with("R.old-");
  expect(stay == 2 && std::filesystem::exists(old.dir + "/R.old-1"), "of the old released logs only the first and the last stay");

  // The power went, and a page behind the snapshot never reached the disk. nasdaq_gate saved its state before that
  // snapshot, and all it still needs is in R and good. So it has to be there after R was written again.
  Folder p;
  std::vector<i64> records;
  for (i64 n = 1; n <= 60; n++) records.push_back(n * 1000);
  const Started long_one(records);
  {
    LogWriter log(p.dir, 'R', 1 << 11);
    while (log.seq() < 60) pair::add_released(log, long_one.node);
  }
  std::vector<Place> places{{}};
  Rec r;
  const char* data;
  for (LogReader all(p.dir, 'R'); places.size() <= 60 && all.next(r, data);) places.push_back(all.place());
  const Place saved = places.at(20), snapshot = places.at(40), lost = places.at(50);
  std::string last;
  {
    const Map m = map_log(log_path(p.dir, 'R', snapshot.file));
    if (!good_head(m, snapshot.offset, r)) fail("find the record of the snapshot");
    last.assign(m.data() + snapshot.offset, record_size(r.len));
    const File hole(log_path(p.dir, 'R', lost.file), O_RDWR);
    if (pwrite(hole.fd, std::string(sizeof(Rec), 0).data(), sizeof(Rec), off_t(lost.offset)) != sizeof(Rec)) fail("make a hole");
  }
  pair::mend_released_log(p.dir, long_one.node, 1 << 11, snapshot, last);
  auto reads_from = [&](const Place& from) {
    try {
      LogReader reader(p.dir, 'R', from);
      while (reader.next(r, data)) {}
      return reader.seq();
    } catch (const std::exception& e) {
      return printf("     %s\n", e.what()), u64(0);
    }
  };
  expect(saved.file < snapshot.file, "the state is in an older file of the log than the snapshot");
  expect(reads_from(snapshot) == 60, "a released log with a hole is whole again from the snapshot on");
  expect(reads_from(saved) == 60, "and a reader that was behind the snapshot can go on too");

  // The same, but the old files are those of another log, which has something else at the place of the snapshot. They do not
  // lead there. If they stayed, a reader would come to the zeros before the snapshot and take them for the end of the log.
  Folder q;
  {
    std::vector<i64> others;
    for (i64 n = 1; n <= 60; n++) others.push_back(n * 1000 + 1);
    const Started another(others);
    LogWriter log(q.dir, 'R', 1 << 11);
    while (log.seq() < 60) pair::add_released(log, another.node);
  }
  pair::mend_released_log(q.dir, long_one.node, 1 << 11, snapshot, last);
  const auto stayed = log_files(q.dir, 'R');
  expect(!stayed.empty() && stayed.front() == snapshot.file, "old files that do not lead to the snapshot go");

  // The end of a part was on the disk before the next part had a name. So a bad place in it is damage,
  // although no mark in the next one says so yet.
  Folder j;
  const std::string journal = j.dir + "/journal", piece = pair::stored_form(pair::kState, pair::bytes_of(pair::State{}));
  pair::Part begins{};
  {
    pair::Journal w(journal, true, true);
    w.add(piece), w.add(piece), w.add_part(pair::stored_form(pair::kPart, pair::bytes_of(begins))), w.write_out();
  }
  auto opens = [&] {
    try {
      return pair::Journal(journal, false, true).stored.size() > 2 * piece.size();
    } catch (const std::exception&) {
      return false;
    }
  };
  expect(opens(), "a journal in two parts is read");
  {
    const File open(journal, O_RDWR);
    if (pwrite(open.fd, "?", 1, off_t(piece.size() + 20)) != 1) fail("spoil it");
  }
  expect(!opens() && std::filesystem::exists(journal + "-2") && std::filesystem::file_size(journal) == 2 * piece.size(), "a bad place before the last part of a journal is damage, and nothing is cut");

  // What says that something is safe comes after it on the disk.
  auto in_order = [](const std::vector<Synced>& want) {
    size_t n = 0;
    for (auto& x : synced)
      if (n < want.size() && x.name == want[n].name && x.size == want[n].size) n++;
    return n == want.size();
  };
  Folder k;
  synced.clear();
  Shelf(k.dir, 0).keep(500, std::string(5000, 's'));
  const std::string unnamed = snapshot::path_of("", 'R', 500).substr(1) + ".new";
  expect(in_order({{unnamed, 5000}, {"folder", 0}}), "a snapshot is on the disk before it has its name, and then the name");
  {
    pair::Journal w(k.dir + "/journal", true, true);
    synced.clear();
    w.add("the end of a part"), w.add_part("next");
    const std::vector<Synced> end_of_part{{"journal", 17}};  // Has a name because gcc 15 thinks a list without one is used after its end.
    expect(in_order(end_of_part) && synced.size() == 1, "the end of a part of the journal is on the disk before the next one begins");
    w.flush();
    expect(in_order({{"journal", 17}, {"journal-2", 4}, {"folder", 0}}), "then the next part, and its name before anything is promised");
  }
  // A program that promises nothing about a power cut never asks the drive to empty its cache. And before it does promise, all of it is forced.
  Folder m;
  {
    forced = false;
    synced.clear();
    Shelf(m.dir, 0).keep(500, std::string(5000, 's'));
    LogWriter log(m.dir, 'R', 1 << 16);
    for (int i = 0; i < 3000; i++) log.add(Rec{}, nullptr), log.tidy();
    log.sync(true);
#if defined(__APPLE__)
    expect(synced.size() > 4 && std::none_of(synced.begin(), synced.end(), [](auto& s) { return s.full; }), "without a promise about a power cut the drive's cache is never emptied");
#endif
    forced = true;
  }
  synced.clear(), saved_maps.clear();
  sync_all(m.dir);
  std::vector<size_t> sizes;
  for (auto& e : std::filesystem::directory_iterator(m.dir))
    if (e.file_size()) sizes.push_back(e.file_size());
  std::sort(sizes.begin(), sizes.end()), std::sort(saved_maps.begin(), saved_maps.end());
  expect(sizes == saved_maps, "what was written through a mapping is saved too, all of each file");
  std::set<std::string> left_out;
  for (auto& e : std::filesystem::directory_iterator(m.dir))
    if (e.file_size() && std::none_of(synced.begin(), synced.end(), [&](auto& s) { return s.full && s.name == e.path().filename() && s.size == (long long)e.file_size(); })) left_out.insert(e.path().filename());
  expect(log_files(m.dir, 'R').size() > 3 && left_out.empty() && synced.back().name == "folder" && synced.back().full, "then all of it is forced, and the names last");
  tail_of_the_journal();
  released_log_behind_the_disk();
  return bad != 0;
} catch (const std::exception& e) {
  return printf("FAIL %s\n", e.what()), 1;
}
