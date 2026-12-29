// A machine that comes back can take several snapshots over from the other one before it has caught up. Each
// time it starts again inside the same program (safe.cpp). What it holds of a snapshot is let go of each time,
// but malloc on macOS keeps large blocks for itself, and one that is a little larger than the last one does not
// fit into any of them. 31 snapshots in one program took it from 0.5 to 2.4 GB.
//
// So here one program takes one after another, each larger than the last. Everything in it is real, but for the
// other machine and the lines. Two things must hold:
//   nobody asks malloc for a large block, but for the books, which are the same each time;
//   when all is let go of, the program is no larger than before the first one.
//
//   build/takeovers
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <new>

// Nothing here is about a power cut, so nobody waits for the disk.
inline int no_sync(int) { return 0; }
#define fsync no_sync

#include "memory.hpp"
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "safe.hpp"
#include "safe_files.hpp"

// Every large block that somebody asked for, by its size. Written down without a list that grows.
namespace {
constexpr size_t kLarge = 2 * flux::snapshot::kPiece;
std::atomic<size_t> asked[4096];
std::atomic<size_t> count{0};
}  // namespace
// Never inlined: gcc would see free() for what came from new, and takes that for a mistake.
[[gnu::noinline]] void* operator new(size_t n) {
  if (n > kLarge) asked[count++ % 4096] = n;
  if (void* p = malloc(n)) return p;
  throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* p) noexcept { free(p); }
[[gnu::noinline]] void operator delete(void* p, size_t) noexcept { free(p); }
using namespace flux;

namespace {
constexpr u32 kRoom = 1 << 20, kInFile = (3 << 20) / 96;  // Orders in the books, and in a file of the log.
constexpr int kLives = 16;
constexpr u64 kReports = 100;
constexpr size_t kChanges = 1024;

int bad = 0;
void expect(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  bad += !ok;
}
struct Folder {
  std::string dir;
  Folder() {
    char name[] = "/tmp/flux-takeovers-XXXXXX";
    if (!mkdtemp(name)) fail("make a folder");
    dir = name;
  }
  ~Folder() { std::filesystem::remove_all(dir); }
};
Command order(u32 n) { return {n + 1, n, 0, 0, 1 + n % 1000, 1, 1, Act::Limit, 0, u16(1 + n % 7), kCommandMagic}; }
// Snapshots of books that get fuller, as the thread of the other machine takes them.
std::vector<snapshot::Written> make_snapshots(const std::string& dir) {
  std::vector<snapshot::Written> made;
  LogWriter log(dir, 'R', kInFile * 96 + 8);
  const auto add = [&](const Command& c) {
    Rec r{};
    r.len = sizeof c, r.kind = Frame, r.t = c.t;
    log.add(r, bytes(c).data());
  };
  add(session_mark(1));
  for (u32 n = 1; n <= kLives * kInFile; n++) add(order(n));
  snapshot::Choice choice{kReports, kChanges, 0, false, kRoom};
  choice.hand_over = [&](const snapshot::Written& w) { made.push_back(w); };
  snapshot::Taker taker(dir, 'R', nullptr, choice, [](const char*) {});
  while (taker.next(1)) {}
  return made;
}
struct Disk : World {
  Shelf shelf;
  std::deque<std::string> parts{""};
  explicit Disk(const std::string& dir) : shelf(dir, 0) {}
  i64 now() override { return now_ns(); }
  void send(NodeId, std::string_view) override {}
  void wake_at(i64) override {}
  void append(std::string_view r) override { parts.back() += r; }
  void flush() override {}
  void append_part(std::string_view first) override { parts.emplace_back(first); }
  void keep_parts(size_t n) override {
    while (parts.size() > n) parts.pop_front();
  }
  void keep(u64 seq, std::string_view whole) override { shelf.keep(seq, whole); }
  std::string kept(u64 seq, size_t from, size_t most) override { return shelf.kept(seq, from, most); }
  void keep_only(const std::vector<u64>& needed) override { shelf.keep_only(needed); }
};
// The four copies of the books that a machine has, filled as safe.cpp and venue_io.hpp do it.
struct Machine {
  SafeVenue venue{1, {}, kRoom, 10'000, kReports};
  RepairNode repair{kChanges, kRoom};
  VenueNode taker{kRoom, kReports};
  RepairNode taker_repair{kChanges, kRoom};

  explicit Machine(Disk& disk) {
    std::string journal;
    for (auto& p : disk.parts) journal += p;
    venue.start(disk, journal);
    const auto saved = venue.take_saved();
    if (!saved) return;
    snapshot::put_into(repair, saved->repair);
    snapshot::put_into(taker, saved->venue), snapshot::put_into(taker_repair, saved->repair);
  }
  // The leader sends one, a piece at a time. True if that made us start again.
  bool take(Disk& disk, const std::string& from, const snapshot::Written& w) try {
    const File file(snapshot::path_of(from, 'R', w.at.seq), O_RDONLY);
    const pair::Reign reign{1, 1, 0, 0};
    const pair::Seal seal{w.at.seq, 1, w.size, w.sum, 7, 0, 1};
    pair::Msg m{};
    m.kind = pair::Say::Snapshot, m.term = 1, m.seq = seal.seq, m.seq_term = seal.term;
    for (u64 at = 0; at < w.size; at += pair::kBatch) {
      std::string text(pair::bytes_of(m));
      text.append(pair::bytes_of(pair::Piece{seal, at})).append(pair::bytes_of(reign));
      const size_t front = text.size(), n = std::min<u64>(pair::kBatch, w.size - at);
      text.resize(front + n);
      if (pread(file.fd, text.data() + front, n, off_t(at)) != ssize_t(n)) fail("read a snapshot");
      venue.receive(disk, kExchange, text);
    }
    return false;
  } catch (const StartAgain&) {
    return true;
  }
};
}  // namespace

int main() try {
  forced = false;
#if defined(__GLIBC__)
  // By itself it raises this with each large block that was freed, up to 32 MB, and then keeps some of the books that
  // are gone. How much follows their size and not how often we start: 40 more snapshots of one size add nothing.
  mallopt(M_MMAP_THRESHOLD, 1 << 17);
#endif
  const Folder theirs, ours;
  const auto all = make_snapshots(theirs.dir);
  expect(all.size() == kLives && all.back().size > 10 * all.front().size, "the snapshots grow");
  Disk disk(ours.dir);
  // The memory of the books follows the fullest that they have been. So that is what they are first.
  count = 0;
  {
    Machine full(disk);
    for (u32 n = 1; n <= kLives * kInFile; n++) full.venue.restore(order(n)), full.taker.restore(order(n)), full.repair.follow(order(n), true), full.taker_repair.follow(order(n), true);
  }
  const size_t books = count;  // All that is large in a machine without a snapshot.
  const i64 before = memory_used() >> 20;
  std::vector<i64> used;
  bool good = true;
  size_t odd = 0;
  i64 took = 0;
  for (size_t n = 0; n <= all.size(); n++) {
    count = books;
    const i64 began = now_ns();
    {
      Machine m(disk);
      good &= m.venue.applied() == (n ? all[n - 1].at.seq : 0) && m.venue.book().resting() == n * kInFile - (n > 0) && m.taker.book().resting() == m.venue.book().resting();
      if (n < all.size()) good &= m.take(disk, theirs.dir, all[n]);
    }
    took += now_ns() - began;
    for (size_t i = books; i < std::min<size_t>(count, 4096); i++)
      if (std::find(asked, asked + books, asked[i]) == asked + books) odd = std::max<size_t>(odd, asked[i]);
    used.push_back(memory_used() >> 20);
  }
  expect(good, "a machine begins with each snapshot that it got");
  printf("     snapshots of %llu to %llu MB, all in %lld ms. MB of memory after each life: %lld, then", (unsigned long long)all.front().size >> 20, (unsigned long long)all.back().size >> 20, (long long)took / 1'000'000, (long long)before);
  for (i64 mb : used) printf(" %lld", (long long)mb);
  printf("\n     the largest block from malloc that is not a book: %zu MB\n", odd >> 20);
  expect(!odd, "nothing that is as large as a snapshot comes from malloc");
  expect(*std::max_element(used.begin(), used.end()) < before + 16, "memory does not grow with each snapshot that is taken over");
  return bad != 0;
} catch (const std::exception& e) {
  return printf("FAIL %s\n", e.what()), 1;
}
