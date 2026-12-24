// Snapshots with real files, one life of the exchange after another. The program is
// killed or the machine loses power between any two steps of taking a snapshot and
// deleting old files, and snapshots get damaged. After each start the state must be
// what the whole log says.
//
//   build/snapshot_files [WORLDS] [FIRST SEED]
#include "disk_copy.h"
// What the program asks to save goes into the copy. The real disk is not waited for.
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
inline int noted_fsync(int fd) {
  return copied_whole(fd, [] { return 0; });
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
#include <set>

#include "snapshot_world.hpp"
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
    LogWriter log(dir, 'V', 64 << 10);  // 680 commands.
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
      Command in{0, 0, 0, i64(1000 + truth.size()), 0, 0, t, Act::Login, 0, kCommandMagic};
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
        // The log writer can mend its last two files, so no more than that may be unsaved.
        if (rnd.below(300) == 0 || n % 600 == 0) log.sync(n % 600 == 0);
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
  void lose_power() {
    cuts++;
    for (auto& f : fs::directory_iterator(dir)) {
      if (!f.path().string().ends_with(".log") && !f.path().string().ends_with(".snapshot")) continue;
      std::string now = read_file(f), safe = read_file(disk / std::to_string(inode(f)));
      safe.resize(now.size());
      for (size_t at = 0; at < now.size(); at += 4096)
        if (rnd.below(2)) now.replace(at, 4096, safe, at, 4096);
      after_cut[f.path().filename()] = now;
    }
  }
  void settle() {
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
      const Command c{which * 1'000'000 + n, n, 0, 0, 1000, n, 1, Act::Limit, 0, kCommandMagic};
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
}  // namespace

int main(int argc, char** argv) {
  const u64 worlds = argc > 1 ? strtoull(argv[1], nullptr, 10) : 20;
  seed = argc > 2 ? strtoull(argv[2], nullptr, 10) : 1;
  if (!freopen("/dev/null", "w", stderr)) return 1;  // Many complaints about damage, all of them expected.
  try {
    another_log();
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
