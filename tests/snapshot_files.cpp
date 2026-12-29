// Snapshots with real files, one life of the exchange after another. The program is
// killed or the machine loses power between any two steps of taking a snapshot and
// deleting old files, and snapshots get damaged. After each start the state must be
// what the whole log says.
//
//   build/snapshot_files [WORLDS] [FIRST SEED]
#include "disk_copy.h"
// What the program asks to save goes into the copy. The real disk is not waited for.
#include <dirent.h>

#include <set>
#undef msync
#undef fsync
#undef fcntl
inline int noted_msync(void* p, size_t n, int) {
  auto& d = DiskCopy::all();
  d.m.lock();
  const auto [start, file] = *std::prev(d.file_at.upper_bound(static_cast<char*>(p)));
  d.m.unlock();
  d.put(file, std::string(static_cast<char*>(p), n), size_t(static_cast<char*>(p) - start));
  return 0;
}
// A new name survives a power cut once its folder was saved.
inline std::set<std::string> named;
inline int noted_fsync(int fd) {
  struct stat s;
  if (fstat(fd, &s) || !S_ISDIR(s.st_mode)) return copied_whole(fd, [] { return 0; });
  std::lock_guard g(DiskCopy::all().m);
  named.clear();
  DIR* all = fdopendir(openat(fd, ".", O_RDONLY));
  while (const dirent* f = readdir(all)) named.insert(f->d_name);
  closedir(all);
  return 0;
}
template <class... Rest>
int noted_fcntl(int fd, int what, Rest... rest) {
#if defined(__APPLE__)
  if (what == F_FULLFSYNC) return noted_fsync(fd);
#endif
  return fcntl(fd, what, rest...);
}
#define msync noted_msync
#define fsync noted_fsync
#define fcntl noted_fcntl
#include <fstream>
#include <iterator>
#include <optional>

#include "snapshot_world.hpp"
// The largest piece of memory that anybody asked for. Never inlined: gcc would see free() for what came from new, and
// takes that for a mistake.
inline std::atomic<size_t> largest{0};
[[gnu::noinline]] void* operator new(size_t n) {
  if (n > largest) largest = n;
  if (void* p = malloc(n)) return p;
  throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* p) noexcept { free(p); }
[[gnu::noinline]] void operator delete(void* p, size_t) noexcept { free(p); }
using namespace flux;
namespace fs = std::filesystem;

namespace {
u64 lives = 0, cuts = 0, from_older = 0, from_start = 0, deleted = 0, back = 0;

std::string read_file(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}
void write_file(const fs::path& p, const std::string& text) { std::fstream(p, std::ios::binary | std::ios::in | std::ios::out).write(text.data(), std::streamsize(text.size())); }
ino_t inode(const fs::path& p) {
  struct stat s;
  CHECK(!stat(p.c_str(), &s));
  return s.st_ino;
}

struct Stop {};  // The program ends here.
struct Machine {
  Random rnd{seed * 0x9E3779B97F4A7C15u + 1};
  const fs::path base = fs::temp_directory_path() / ("flux-snapshot-" + std::to_string(getpid()));
  const std::string dir = base / "log";
  const fs::path disk = base / "disk", graves = base / "graves";  // See disk_copy.h. And files deleted since the last sync of the folder.
  const snapshot::Choice choice{1 + rnd.below(300), size_t(1 + rnd.below(3000)), 0, rnd.below(4) > 0, kRoom};
  std::vector<Command> truth;  // All that was ever logged and not lost.
  Traffic traffic{rnd, {}, {}};
  std::set<u64> bad;     // Snapshots that we damaged.
  bool damaged = false;  // One of them since the last good one was taken.

  Machine() {
    fs::remove_all(base);
    for (auto& d : {fs::path(dir), disk, graves}) fs::create_directories(d);
    setenv("DISK_COPY", disk.c_str(), 1);
  }
  ~Machine() { fs::remove_all(base); }

  bool all_logs() const {  // From the first one on.
    const auto files = log_files(dir, 'V');  // Once: the log writer makes new ones meanwhile.
    return files.size() == files.back();
  }
  std::string whole_state() {
    Both all(choice);
    for (auto& c : truth) all.take(c);
    return all.state();
  }
  // What venue.cpp does to start.
  std::shared_ptr<const snapshot::Saved> start(Both& nodes, u64 end) {
    auto from = snapshot::newest(dir, 'V');
    if (from) snapshot::put_into(nodes.venue, from->venue), snapshot::put_into(nodes.repair, from->repair);
    LogReader log(dir, 'V', from ? from->at : Place{});
    Rec r;
    const char* p;
    while (log.next(r, p)) nodes.take(command_in(r, p));
    CHECK(log.seq() == end);
    return from;
  }
  void life() {
    const auto known = snapshot::newest(dir, 'V');
    LogWriter log(dir, 'V', 64 << 10, known ? known->at : Place{});  // 682 commands.
    CHECK(log.seq() <= truth.size());
    truth.resize(log.seq());
    Both nodes(choice);
    auto from = start(nodes, log.seq());
    // The newest one that we did not damage. Every other one belongs to the log, whatever was lost.
    const auto there = snapshot::all(dir, 'V');
    const auto good = std::find_if(there.rbegin(), there.rend(), [&](u64 seq) { return !bad.contains(seq); });
    CHECK(from ? good != there.rend() && from->at.seq == *good : good == there.rend());
    if (!there.empty()) from_older += from && *good != there.back(), from_start += !from;
    CHECK(nodes.state() == whole_state());
    // Once files are gone there must be a second way to start.
    if (!all_logs() && !damaged) {
      back++;
      const std::string best = snapshot::path_of(dir, 'V', *good);
      fs::rename(best, best + "-away");
      Both second(choice);
      CHECK(start(second, log.seq()) && second.state() == nodes.state());
      fs::rename(best + "-away", best);
    }

    Outside w;
    w.clock = i64(rnd.below(1'000'000'000));
    traffic.id = {};
    nodes.venue.start(w, "");
    for (u16 t = 1; t < Traffic::kWho; t++) {  // Everyone logs in and learns the last command number.
      Command in{0, 0, 0, i64(1000 + truth.size()), 0, 0, t, Act::Login, 0, 0, kCommandMagic};
      traffic.program[t] = in.program;
      in.id = nodes.venue.reports(t).size(), in.target = u64(nodes.venue.reports(t).session_of(in.id));
      w.out.clear(), nodes.venue.receive(w, 16 + t, bytes(in));
      Report hello;
      memcpy(&hello, w.out.back().second.data(), sizeof hello);
      CHECK(hello.what == What::Welcome);
      traffic.id[t] = hello.order;
    }
    u64 steps = rnd.below(3) ? rnd.below(12) : ~u64(0);  // It ends after so many steps of the work with files.
    const auto old = log_files(dir, 'V');
    const u64 first = old.front(), repair = rnd.below(2) ? ~u64(0) : old[rnd.below(std::min<size_t>(old.size(), 4))];
    std::optional<Lock> reader;
    ino_t made = 0;
    if (rnd.below(5) == 0) reader.emplace(dir, "", "", LOCK_SH);
    snapshot::Taker taker(dir, 'V', std::move(from), choice, [&](const char* step) {
      if (step == std::string_view("saved")) {  // Everything deleted so far is gone for good.
        fs::remove_all(graves), fs::create_directory(graves);
        made = inode(snapshot::path_of(dir, 'V', 0) + ".new");
        for (auto& f : fs::directory_iterator(dir))
          if (!f.path().string().ends_with(".new")) fs::create_hard_link(f, graves / f.path().filename());
      }
      if (step == std::string_view("named")) damaged = false, std::erase_if(bad, [&](u64 seq) { return fs::exists(snapshot::path_of(dir, 'V', seq)) && inode(snapshot::path_of(dir, 'V', seq)) == made; });
      const bool log_deleted = step == std::string_view("log-deleted");
      deleted += log_deleted;
      CHECK(choice.delete_logs || !log_deleted);
      // Never while another program reads the files, and never one that our repair service still has to read.
      CHECK(!reader || !std::string_view(step).ends_with("deleted"));
      CHECK(log_files(dir, 'V').front() <= std::max(first, repair));
      if (!steps--) throw Stop{};
    });
    size_t used = 0;
    log.sync(true);  // As the exchange does when it starts.
    try {
      for (u64 n = rnd.below(8000); n; n--) {
        w.clock += 100, traffic.give(nodes.venue, w), nodes.venue.wake(w), w.out.clear();
        each_command(std::string_view(w.log).substr(used), [&](const Command& c) {
          Rec r{};
          r.len = sizeof c, r.kind = Frame, r.t = c.t;
          log.add(r, reinterpret_cast<const char*>(&c));
          truth.push_back(c);
        });
        used = w.log.size();
        // Without a snapshot the log writer mends only its last two files, so no more than that may be unsaved.
        const bool all = n % 600 == 0 && snapshot::all(dir, 'V').empty();
        if (rnd.below(300) == 0 || all) log.sync(all);
        for (u64 k = rnd.below(100) ? rnd.below(2) : ~u64(0); k && taker.next(repair); k--) {}  // It is mostly behind.
      }
      while (rnd.below(2) && taker.next(repair)) {}
    } catch (Stop) {
    }
    lives++;
    if (rnd.below(2)) lose_power();
  }
  // What the disk holds of each file now is known, and of the rest any part. What was
  // deleted just now may be back. (The log writer above still runs, and may save more
  // before it ends. So this comes first and is put in place after it has gone.)
  std::map<std::string, std::string> after_cut;
  std::vector<fs::path> nameless;  // These never got their names.
  void lose_power() {
    cuts++;
    DiskCopy::all().m.lock();
    const auto safe_names = named;
    DiskCopy::all().m.unlock();
    for (auto& f : fs::directory_iterator(dir)) {
      if (!f.path().string().ends_with(".log") && !f.path().string().ends_with(".snapshot")) continue;
      if (!safe_names.contains(f.path().filename()) && rnd.below(2)) {
        nameless.push_back(f.path());
        continue;
      }
      std::string now = read_file(f), safe = read_file(disk / std::to_string(inode(f)));
      safe.resize(now.size());
      for (size_t at = 0; at < now.size(); at += 4096)
        if (rnd.below(2)) now.replace(at, 4096, safe, at, 4096);
      after_cut[f.path().filename()] = now;
    }
  }
  void settle() {
    for (auto& f : std::exchange(nameless, {})) fs::remove(f);
    if (after_cut.empty()) return;
    for (auto& f : fs::directory_iterator(graves))
      if (!fs::exists(fs::path(dir) / f.path().filename()) && rnd.below(2)) fs::create_hard_link(f, fs::path(dir) / f.path().filename());
    for (auto& [name, text] : after_cut) {
      if (!fs::exists(fs::path(dir) / name)) continue;
      write_file(fs::path(dir) / name, text);
      DiskCopy::all().put(inode(fs::path(dir) / name), text, 0);
    }
    after_cut.clear();
  }
  // One bad bit in the newest snapshot, or its end is missing. If no log file is gone, then in all of them.
  void damage() {
    auto there = snapshot::all(dir, 'V');
    if (there.empty()) return;
    if (!all_logs()) there.erase(there.begin(), there.end() - 1);
    for (u64 seq : there) {
      const std::string path = snapshot::path_of(dir, 'V', seq);
      std::string text = read_file(path);
      const size_t at = rnd.below(text.size());
      if (rnd.below(3) == 0) fs::resize_file(path, at);
      else text[at] ^= char(1 << rnd.below(8)), write_file(path, text), DiskCopy::all().put(inode(path), text, 0);
      bad.insert(seq);
    }
    damaged = true;
  }
};
void files() {
  Machine m;
  for (int i = 0; i < 12; i++) {
    m.life(), m.settle();
    if (m.rnd.below(6) == 0 && !m.damaged) m.damage();
  }
  m.life();
}
// The log was replaced by another one, with other records in the same places. No
// snapshot of the old one may be used.
void another_log() {
  Machine m;
  for (i64 which : {1, 2}) {
    for (auto& f : fs::directory_iterator(m.dir))
      if (f.path().string().ends_with(".log")) fs::remove(f);
    LogWriter log(m.dir, 'V', 64 << 10);
    m.truth.clear();
    for (u32 n = 1; n <= 2000; n++) {
      const Command c{which * 1'000'000 + n, n, 0, 0, 1000, n, 1, Act::Limit, 0, u16(1 + n % 10'000), kCommandMagic};
      Rec r{};
      r.len = sizeof c, r.kind = Frame, r.t = c.t;
      log.add(r, reinterpret_cast<const char*>(&c));
      m.truth.push_back(c);
    }
    Both nodes(m.choice);
    CHECK(!m.start(nodes, 2000) && nodes.state() == m.whole_state());
    if (which == 2) return;
    // For as long as a snapshot can not be written, there is none, and nothing is lost.
    snapshot::Taker taker(m.dir, 'V', nullptr, {10, 10, 0, true, kRoom}, [](const char*) {});
    const std::string in_the_way = snapshot::path_of(m.dir, 'V', 0) + ".new";
    fs::create_directory(in_the_way);
    for (int i = 0; i < 700; i++) CHECK(taker.next(9));
    CHECK(snapshot::all(m.dir, 'V').empty());
    fs::remove(in_the_way);
    while (taker.next(9)) {}
    CHECK(snapshot::all(m.dir, 'V').size() == 1 && log_files(m.dir, 'V').front() == 1);
  }
}
// The rest are aimed at one thing each. The log gets plain orders, up to number `end`.
constexpr u32 kFile = 682;  // So many fill a file.
void add(Machine& m, LogWriter& log, u32 end) {
  for (u32 n = u32(log.seq()) + 1; n <= end; n++) {
    const Command c{n, n, 0, 0, 1000, n, 1, Act::Limit, 0, u16(1 + n % 10'000), kCommandMagic};
    Rec r{};
    r.len = sizeof c, r.kind = Frame, r.t = c.t;
    log.add(r, reinterpret_cast<const char*>(&c));
    m.truth.push_back(c);
  }
}
const snapshot::Choice kEach{10, 10, 0, true, kRoom};
auto quiet = [](const char*) {};
using Numbers = std::vector<u64>;

// One page of a finished log file never got to the disk. Before the newest snapshot
// that costs nothing. After it the log is cut there, however many files ago that was,
// and the exchange starts.
void lost_page(u64 file, u32 snapshots, u64 left) {
  Machine m;
  snapshot::Taker taker(m.dir, 'V', nullptr, kEach, quiet);
  {
    LogWriter log(m.dir, 'V', 64 << 10);
    add(m, log, snapshots * kFile + 1);
    while (taker.next(9)) {}
    add(m, log, 5 * kFile + 500);
  }
  write_file(log_path(m.dir, 'V', file), read_file(log_path(m.dir, 'V', file)).replace(8192, 4096, 4096, 0));
  const auto known = snapshot::newest(m.dir, 'V');
  LogWriter log(m.dir, 'V', 64 << 10, known->at);
  CHECK(known->at.seq == snapshots * kFile && log.seq() == left && log.damage().empty() == (left == m.truth.size()));
  m.truth.resize(left);
  Both nodes(kEach);
  CHECK(m.start(nodes, left));
}
// Somebody read the old files each time they should have gone. When they fill the disk, no
// snapshot can be written any more. They still have to go, also after a restart.
void leftovers(bool restart) {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  std::optional<snapshot::Taker> taker(std::in_place, m.dir, 'V', nullptr, kEach, quiet);
  {
    const Lock reader(m.dir, "", "", LOCK_SH);
    add(m, log, 4 * kFile + 1);
    while (taker->next(99)) {}
  }
  CHECK(snapshot::all(m.dir, 'V').size() == 4 && log_files(m.dir, 'V').front() == 1);
  if (restart) taker.emplace(m.dir, 'V', snapshot::newest(m.dir, 'V'), kEach, quiet);
  fs::create_directories(snapshot::path_of(m.dir, 'V', 0) + ".new/x");  // In the way.
  add(m, log, 5 * kFile + 1);
  while (taker->next(99)) {}
  CHECK((snapshot::all(m.dir, 'V') == Numbers{3 * kFile, 4 * kFile}) && log_files(m.dir, 'V').front() == 3);
}
// The third snapshot fails half way. It leaves nothing behind and does not count: the
// last two good ones stay.
void failed_snapshot() {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  int saves = 0;
  snapshot::Taker taker(m.dir, 'V', nullptr, kEach, [&](const char* step) {
    if (step == std::string_view("written") && ++saves == 3) throw std::runtime_error("the disk is full");
  });
  auto after = [&](u32 files, const Numbers& left, u64 first) {
    add(m, log, files * kFile + 1);
    while (taker.next(99)) {}
    CHECK(snapshot::all(m.dir, 'V') == left && log_files(m.dir, 'V').front() == first && !fs::exists(snapshot::path_of(m.dir, 'V', 0) + ".new"));
  };
  after(2, {1 * kFile, 2 * kFile}, 1);
  after(3, {1 * kFile, 2 * kFile}, 1);
  after(4, {2 * kFile, 4 * kFile}, 2);
}
// Saving takes longer than the log needs to fill a file. Then not every file gets a
// snapshot, or the log would grow ahead of us for ever. And never two within `every`.
// `saving` and `filling`: how many us each of them takes at least.
void pause_between(i64 every, u32 saving, u32 filling, size_t most) {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  add(m, log, 30 * kFile + 1);
  size_t saves = 0;
  snapshot::Taker taker(m.dir, 'V', nullptr, {10, 10, every, false, kRoom}, [&](const char* step) {
    if (step == std::string_view("named")) saves++, usleep(saving);
  });
  for (u32 n = 1; taker.next(99); n++)
    if (n % kFile == 0) usleep(filling);
  CHECK(saves && saves <= most);
}
// Memory is getting full, and the log file is not. A snapshot comes all the same, once everything is read,
// and only one as long as nothing new comes. A start from the middle of a file gives the same as ever.
void hurry() {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  std::atomic<bool> full{false};
  snapshot::Choice choice = m.choice;
  choice.every = 1, choice.delete_logs = false, choice.hurry = &full;
  const auto read_all = [&](snapshot::Taker& taker) {
    while (taker.next(99)) {}
    usleep(1000);
    taker.next(99);
  };
  std::optional<snapshot::Taker> taker(std::in_place, m.dir, 'V', nullptr, choice, quiet);
  add(m, log, 100);
  read_all(*taker);
  CHECK(snapshot::all(m.dir, 'V').empty());
  full = true;
  read_all(*taker), read_all(*taker);
  CHECK(snapshot::all(m.dir, 'V') == Numbers{100});
  add(m, log, kFile + 50);
  taker.emplace(m.dir, 'V', snapshot::newest(m.dir, 'V'), choice, quiet);
  read_all(*taker);
  CHECK(snapshot::newest(m.dir, 'V')->at.seq == kFile + 50);
  Both nodes(choice);
  CHECK(m.start(nodes, kFile + 50) && nodes.state() == m.whole_state());
  // The pause between two of them counts here as well.
  choice.every = 3'600'000'000'000;
  taker.emplace(m.dir, 'V', snapshot::newest(m.dir, 'V'), choice, quiet);
  add(m, log, kFile + 60), read_all(*taker);
  add(m, log, kFile + 70), read_all(*taker);
  CHECK(snapshot::newest(m.dir, 'V')->at.seq == kFile + 60);
}
// In a hurry, and much is left to read. The ends of files on the way there are passed by, but not all of
// them: whoever reads too slowly to get to the end would never take one.
void hurry_on_the_way() {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  std::atomic<bool> full{true};
  std::vector<u64> places;
  snapshot::Choice choice = m.choice;
  choice.every = 1, choice.delete_logs = false, choice.hurry = &full, choice.log_most = (64 << 10) / 2;
  choice.hand_over = [&](const snapshot::Written& w) { places.push_back(w.at.seq); };
  snapshot::Taker taker(m.dir, 'V', nullptr, choice, quiet);
  add(m, log, 6 * kFile + 5);
  for (u32 n = 0; n < 6 * kFile + 5; n++) CHECK(taker.next(99));
  CHECK(places == Numbers{4 * kFile});
  for (int i = 0; i < 3; i++) usleep(1000), taker.next(99);  // One, and not the same again.
  CHECK((places == Numbers{4 * kFile, 6 * kFile + 5}));
}
// The book is large and grows, so each snapshot is larger than the log files since the last one. All but the
// last together must weigh no more than the log, also when the program starts again in between. But if
// that would let the log grow too far, one is taken after `most` files.
void no_heavier_than_the_log(bool restart, u64 most) {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  add(m, log, 60 * kFile + 1);
  std::vector<u64> weights, places;
  const snapshot::Choice choice{10, 10, 1, false, 100'000, 0, [&](const snapshot::Written& w) { weights.push_back(w.size), places.push_back(w.at.file); }, most * (64 << 10)};
  std::optional<snapshot::Taker> taker(std::in_place, m.dir, 'V', nullptr, choice, quiet);
  i64 before = now_ns();
  for (size_t known = 0; taker->next(99); before = now_ns())
    if (known != weights.size()) {
      usleep(u32((now_ns() - before) / 1000 + 1000));  // It reads on for as long as saving took, and here that is over at once.
      known = weights.size();
      if (restart) taker.emplace(m.dir, 'V', snapshot::newest(m.dir, 'V'), choice, quiet);
    }
  u64 all = 0;
  for (size_t i = 0; i + 1 < weights.size(); i++) all += weights[i];
  CHECK(weights.size() >= 3 && weights.back() > 64 << 10);
  if (most > 60) CHECK(all <= 60 * (64 << 10));
  for (size_t i = 1; i < places.size(); i++) CHECK(places[i] - places[i - 1] <= most);
  if (most < 60) CHECK(places.back() + most > 60);
}
// Written by a version of this program that means something else by the same bytes.
void another_version() {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  add(m, log, kFile + 1);
  snapshot::Taker taker(m.dir, 'V', nullptr, kEach, quiet);
  while (taker.next(99)) {}
  CHECK(snapshot::newest(m.dir, 'V'));
  const std::string path = snapshot::path_of(m.dir, 'V', kFile);
  std::string text = read_file(path);
  const u32 size = 4;  // The checksum is in front, and then the version.
  text[size + 1]++;
  const u32 sum = crc32(text.data() + size, text.size() - size);
  write_file(path, text.replace(0, size, bytes(sum)));
  CHECK(!snapshot::newest(m.dir, 'V'));
}
// A snapshot goes into its file a piece at a time. The file must have the bytes that pack() makes of it all in
// memory, and what is said of it must be true: the other machine checks what it gets against that.
void in_pieces() {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  constexpr u32 kEnd = 60 * kFile;  // Three pieces and a bit.
  add(m, log, kEnd + 1);
  std::vector<snapshot::Written> said;
  size_t most = 0;
  snapshot::Taker taker(m.dir, 'V', nullptr, {10'000, 10'000, 0, false, 100'000, 0, [&](const snapshot::Written& w) { said.push_back(w); }}, [&](const std::string& what) {
    if (what == "log-saved") largest = 0;
    if (what == "written") most = std::max<size_t>(most, largest);  // Before our copy of the disk takes the whole file.
  });
  while (taker.next(99)) {}
  CHECK(most > 0 && most < 3 * snapshot::kPiece);
  Both whole({10'000, 10'000, 0, false, 100'000});
  for (u32 n = 0; n < kEnd; n++) whole.take(m.truth[n]);
  const std::string text = read_file(snapshot::path_of(m.dir, 'V', kEnd));
  const snapshot::Saved s = snapshot::unpack(Bytes(text));
  CHECK(text.size() > 3 * snapshot::kPiece && s.at.seq == kEnd && s.venue == snapshot::state_of(whole.venue) && s.repair == snapshot::state_of(whole.repair));
  CHECK(text == snapshot::pack(s) && said.back().size == text.size() && said.back().sum == crc32(text.data(), text.size()));
  CHECK(said.back().at == s.at && snapshot::newest(m.dir, 'V')->last == s.last && s.last.size() == record_size(sizeof(Command)));
}
// The size of a snapshot is held against the log file that is full now. If somebody has deleted just that one by hand,
// this ended the exchange.
void file_is_gone() {
  Machine m;
  LogWriter log(m.dir, 'V', 64 << 10);
  add(m, log, 3 * kFile);
  snapshot::Taker taker(m.dir, 'V', nullptr, {10, 10, 1, false, kRoom}, quiet);
  for (u32 n = 0; n < kFile; n++) CHECK(taker.next(99));
  fs::remove(log_path(m.dir, 'V', 1));
  for (u32 n = kFile; n < 3 * kFile; n++) CHECK(taker.next(99));
  CHECK(!taker.next(99) && snapshot::newest(m.dir, 'V')->at.seq == 2 * kFile);  // After the next file it has one.
}
}  // namespace

int main(int argc, char** argv) {
  const u64 worlds = argc > 1 ? strtoull(argv[1], nullptr, 10) : 20;
  seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1;
  if (!freopen("/dev/null", "w", stderr)) return 1;  // Many complaints about damage, all of them expected.
  try {
    another_log(), another_version();
    lost_page(5, 5, 5 * kFile + 500), lost_page(3, 2, 2 * kFile + 85);
    leftovers(false), leftovers(true);
    failed_snapshot(), file_is_gone(), in_pieces();
    hurry(), hurry_on_the_way();
    pause_between(1, 100'000, 0, 6), pause_between(3'600'000'000'000, 0, 10'000, 1);
    for (bool restart : {false, true})
      for (u64 most : {1000, 3}) no_heavier_than_the_log(restart, most);
    for (u64 i = 0; i < worlds; i++, seed++) files();
  } catch (const std::exception& e) {
    return printf("seed %llu: %s\n", (unsigned long long)seed, e.what()), 1;
  }
  printf("ok   %llu worlds, %llu lives, %llu of them ended by a power cut, %llu log files deleted,\n     %llu starts from an older snapshot, %llu from the start of the log, %llu checks of the second way\n",
         (unsigned long long)worlds, (unsigned long long)lives, (unsigned long long)cuts, (unsigned long long)deleted, (unsigned long long)from_older, (unsigned long long)from_start,
         (unsigned long long)back);
  if (worlds >= 20 && (!cuts || !deleted || !from_older || !from_start || !back)) return printf("some paths were never walked\n"), 1;
  return 0;
}
