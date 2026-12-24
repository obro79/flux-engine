// Memory shared between processes. Readers can only look, so a slow or dead
// reader has no way to hold up the engine.
#pragma once
#include <sys/mman.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include <atomic>
#include <bit>
#include <type_traits>

#include "restart.hpp"

namespace flux {
// Numbers the starts of the machine, because the clock begins again at each one.
// The first program to ask after a start writes down the next number, and all
// the others read it. Usually it is the time of day, so it still goes up if the
// file is lost, and it also goes up if the time of day is wrong. If the file is
// lost without a restart, programs already running have a lower number and look
// dead to the others. Only starting them again helps, so that is said out loud.
inline i64 boot_number(const std::string& dir) {
  char machine[64]{}, text[128]{}, id[64]{};
#if defined(__APPLE__)
  size_t n = sizeof machine;
  if (sysctlbyname("kern.bootsessionuuid", machine, &n, nullptr, 0)) fail("ask which start of the machine this is");
#else
  FILE* f = fopen("/proc/sys/kernel/random/boot_id", "r");
  if (!f || fscanf(f, "%63s", machine) != 1) fail("ask which start of the machine this is");
  fclose(f);
#endif
  const File file(dir + "/boot", O_RDWR | O_CREAT);
  const int fd = file.fd;
  if (flock(fd, LOCK_EX) || pread(fd, text, sizeof text - 1, 0) < 0) fail("read the boot number");
  long long number = 0;
  const bool old = sscanf(text, "%63s %lld", id, &number) == 2;
  if (!old && (!log_files(dir, 'A').empty() || !log_files(dir, 'B').empty()))
    fprintf(stderr, "%s/boot was lost. If a recorder is running, restart it, or its prices are not used\n", dir.c_str());
  if (!old || strcmp(id, machine)) {
    number = std::max<long long>(number + 1, time(nullptr));
    int size = snprintf(text, sizeof text, "%s %lld\n", machine, number);
    if (pwrite(fd, text, size_t(size), 0) != size) fail("write the boot number");
    sync_disk(fd);
  }
  return number;
}

template <class T>
class Shared {
 public:
  Shared(const std::string& path, bool write) {
    const File file(path, write ? O_RDWR | O_CREAT : O_RDONLY);
    struct stat s;
    if (fstat(file.fd, &s)) fail("stat " + path);
    if (write) reserve(file.fd, u64(s.st_size), sizeof(T));
    if (!write && size_t(s.st_size) < sizeof(T)) errno = 0, fail(path + " is too small");
    void* p = mmap(nullptr, sizeof(T), write ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, file.fd, 0);
    if (p == MAP_FAILED) fail("map " + path);
    at_ = static_cast<T*>(p);
  }
  Shared(const Shared&) = delete;
  ~Shared() { munmap(static_cast<void*>(at_), sizeof(T)); }
  T* operator->() const { return at_; }
  T& operator*() const { return *at_; }

 private:
  T* at_;
};

// One writer, any number of readers. The version is odd while a write is in
// progress. A reader that saw it change simply tries again. The payload is
// copied as atomic words, because plain bytes shared this way would be a data
// race even though the version check discards the bad copies.
template <class T>
class alignas(128) Slot {
  static constexpr size_t kWords = sizeof(T) / 8;
  static_assert(sizeof(T) % 8 == 0 && std::is_trivially_copyable_v<T>);
  using Words = std::array<u64, kWords>;
  std::atomic<u64> version_;
  std::atomic<u64> word_[kWords];

 public:
  void write(const T& value) {
    Words w;
    memcpy(w.data(), &value, sizeof value);
    // A writer killed half way leaves an odd version. Start from the next even one.
    u64 v = (version_.load(std::memory_order_relaxed) + 1) & ~u64(1);
    version_.store(v + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    for (size_t i = 0; i < kWords; i++) word_[i].store(w[i], std::memory_order_relaxed);
    version_.store(v + 2, std::memory_order_release);
  }
  // False if the writer was killed half way, or never pauses.
  bool read(T& out) const {
    for (int tries = 0; tries < 1000; tries++) {
      u64 v = version_.load(std::memory_order_acquire);
      if (v & 1) continue;
      Words w;
      for (size_t i = 0; i < kWords; i++) w[i] = word_[i].load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      if (version_.load(std::memory_order_relaxed) == v) {
        memcpy(&out, w.data(), sizeof out);
        return true;  // All zeros if nothing was ever written.
      }
    }
    return false;
  }
};

// What one worker has done. Each sees every record, so `seq` and `last` cover the
// whole log, while the counts are for its own assets only.
struct Status {
  u64 seq[2], updates[2], bad[2];
  i64 last[2];
  u64 published, merged;  // `merged` counts changes folded into a later answer.
  i64 at;                 // This worker's own heartbeat.
  u64 ready;              // Caught up, and records are still arriving. A dead engine cannot take this back, so look at `at` too.
  u64 gone[2];            // This log is damaged. Answers use only the other.
  u64 unsaved;            // Answers the audit file has no room for, all workers together.
  u64 file[2];            // The oldest file of each log this worker still reads. Zero while it is starting: it may need them all.
};
struct Worker {
  Slot<Status> status;
  // For the freeze catcher: what this worker is working on, and since when.
  alignas(128) std::atomic<i64> busy;
  std::atomic<u64> busy_seq;
  std::atomic<u64> busy_side;

  // All release, all acquire. Whoever sees the next record's number then also sees the
  // zero that end() stored before it, and so cannot find the old time a second time.
  void begin(i64 now, u64 seq, u64 side) {
    busy_seq.store(seq, std::memory_order_release);
    busy_side.store(side, std::memory_order_release);
    busy.store(now, std::memory_order_release);
  }
  void end() { busy.store(0, std::memory_order_release); }
  // Since when, and what. Zero if nothing, or if it moved on during this look.
  i64 look(u64& seq, u64& side) const {
    const i64 since = busy.load(std::memory_order_acquire);
    seq = busy_seq.load(std::memory_order_acquire), side = busy_side.load(std::memory_order_acquire);
    return busy.load(std::memory_order_acquire) == since ? since : 0;
  }
};
// Every quote has one writer, the worker that owns its asset.
struct Board {
  Slot<Quote> quote[kAssets];
  Worker worker[kAssets];  // Only the first `workers` are in use.
  std::atomic<u64> workers;
  std::atomic<i64> boot;  // Which start of the machine this is from. The file outlives one, and means nothing after it.
};
// The engine asks a recorder for a fresh snapshot by raising a counter.
struct Requests {
  std::atomic<u32> want[kStreams];
};
static_assert(std::atomic<u64>::is_always_lock_free);

// Delay counts in buckets about 3% wide, from 1 ns to minutes.
class Histogram {
  std::array<u64, 64 * 32> n_{};
  u64 total_ = 0;
  i64 max_ = 0;

 public:
  void add(i64 v) {
    v = std::max<i64>(v, 1);
    int e = std::max(0, 63 - std::countl_zero(u64(v)) - 5);
    n_[size_t(e) * 32 + size_t(v >> e)]++;
    total_++;
    max_ = std::max(max_, v);
  }
  void add(const Histogram& o) {
    for (size_t i = 0; i < n_.size(); i++) n_[i] += o.n_[i];
    total_ += o.total_;
    max_ = std::max(max_, o.max_);
  }
  i64 at(double q) const {
    u64 left = u64(double(total_) * q);
    for (size_t i = 0; i < n_.size(); i++) {
      if (left < n_[i]) {
        size_t e = i < 64 ? 0 : i / 32 - 1;
        return std::min(max_, i64((i - e * 32 + 1) << e) - 1);
      }
      left -= n_[i];
    }
    return max_;
  }
  std::string json() const {
    char b[256];
    snprintf(b, sizeof b, "{\"count\":%llu,\"p50\":%lld,\"p99\":%lld,\"p999\":%lld,\"max\":%lld}", (unsigned long long)total_,
             (long long)at(.5), (long long)at(.99), (long long)at(.999), (long long)max_);
    return b;
  }
};
}  // namespace flux
