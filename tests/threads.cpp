// What programs share, shared by threads instead, so that ThreadSanitizer can watch:
//
//   make tsan CXX=clang++
//
// It checks as much without, so `make check` runs it too. ThreadSanitizer knows nothing
// of fences, so it can say that the words of a Slot are atomic, and not that they are in
// order. The counting here checks the order, as far as this processor can get it wrong.
#include <atomic>
#include <functional>
#include <thread>

#include "shared.hpp"
using namespace flux;

#define CHECK(x) \
  do { \
    if (!(x)) return fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x), 1; \
  } while (0)

namespace {
struct Dir {
  std::string path = std::filesystem::temp_directory_path() / "flux-threads-XXXXXX";
  Dir() {
    if (!mkdtemp(path.data())) fail("mkdtemp");
  }
  ~Dir() { std::filesystem::remove_all(path); }
};

// Three readers of one answer. Each must be whole, and none older than the one before.
int answers() {
  struct Wide {
    std::array<u64, 10> w;  // As large as a Quote.
  };
  auto slot = std::make_unique<Slot<Wide>>();
  std::atomic<u64> mixed = 0, back = 0, seen = 0;
  std::atomic<int> reading = 3;
  std::vector<std::thread> readers;
  for (int i = 0; i < 3; i++)
    readers.emplace_back([&] {
      u64 last = 0;
      for (const i64 end = now_ns() + 1'000'000'000; now_ns() < end;) {
        Wide v;
        if (!slot->read(v)) continue;
        for (u64 w : v.w) mixed += w != v.w[0];
        back += v.w[0] < last;
        seen += v.w[0] != last;
        last = v.w[0];
      }
      reading--;
    });
  Wide v;
  for (u64 n = 1; reading; n++) v.w.fill(n), slot->write(v);
  for (auto& t : readers) t.join();
  printf("     (%llu different answers seen by 3 readers)\n", (unsigned long long)seen);
  CHECK(!mixed && !back && seen > 100);
  return 0;
}

// What the freeze catcher reads. The record it names must be the one worked on since then.
int freezes() {
  constexpr i64 kLast = 300'000;
  auto worker = std::make_unique<Worker>();
  std::atomic<u64> wrong = 0, seen = 0;
  std::thread watcher([&] {
    for (i64 since = 0; since != kLast;) {
      u64 seq, side;
      since = worker->look(seq, side);
      if (since) seen++, wrong += seq != u64(since) || side != seq % 2;
    }
  });
  for (i64 n = 1; n <= kLast; n++) {
    worker->begin(n, u64(n), u64(n) % 2);
    if (n < kLast) worker->end();
  }
  watcher.join();
  CHECK(!wrong && seen);
  return 0;
}

// A recorder that changes file all the time and is restarted, and three readers at its
// heels. Each must read every record, whole and in order.
int log_and_readers() {
  Dir d;
  constexpr u64 kEach = 20'000, kStarts = 3;
  auto length = [](u64 seq) { return size_t(seq * 7 % 300); };
  { LogWriter first(d.path, 'A', 64 << 10); }  // So that there is a log to open.
  std::atomic<u64> bad = 0;
  std::vector<std::thread> readers;
  for (int i = 0; i < 3; i++)
    readers.emplace_back([&] {
      try {
        LogReader log(d.path, 'A');
        Rec r;
        const char* p;
        while (log.seq() < kEach * kStarts) {
          if (!log.next(r, p)) continue;
          bad += r.len != length(r.seq) || r.src != r.seq;
          for (size_t k = 0; k < r.len; k++) bad += p[k] != char(r.seq);
        }
      } catch (const std::exception& e) {
        fprintf(stderr, "  %s\n", e.what());
        bad++;
      }
    });
  for (u64 start = 0; start < kStarts; start++) {
    LogWriter log(d.path, 'A', 64 << 10);
    for (u64 n = 1; n <= kEach; n++) {
      const u64 seq = start * kEach + n;
      const std::string text(length(seq), char(seq));
      Rec r{};
      r.len = u32(text.size()), r.kind = Frame, r.src = seq;
      log.add(r, text.data());
      if (n % 50 == 0) log.tidy();
      if (n % 5000 == 0) log.sync();
    }
  }
  for (auto& t : readers) t.join();
  CHECK(!bad);
  return 0;
}
}  // namespace

int main() {
  int bad = 0;
  for (auto& [name, test] : std::initializer_list<std::pair<const char*, std::function<int()>>>{
           {"answers are whole and never go back", answers},
           {"the freeze catcher names the right record", freezes},
           {"three readers follow a recorder", log_and_readers}}) {
    const int r = test();
    printf("%s %s\n", r ? "FAIL" : "ok  ", name);
    fflush(stdout);
    bad += r;
  }
  return bad != 0;
}
