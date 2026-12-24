// Memory shared between processes. Readers can only look, so a slow or dead
// reader has no way to hold up the engine.
#pragma once
#include <sys/mman.h>

#include <atomic>
#include <bit>
#include <type_traits>

#include "engine.hpp"

namespace flux {
template <class T>
class Shared {
 public:
  Shared(const std::string& path, bool write) {
    int fd = ::open(path.c_str(), write ? O_RDWR | O_CREAT | O_CLOEXEC : O_RDONLY | O_CLOEXEC, 0644);
    if (fd < 0) fail("open " + path);
    struct stat s;
    if (fstat(fd, &s)) fail("stat " + path);
    if (size_t(s.st_size) < sizeof(T) && (!write || ftruncate(fd, sizeof(T)))) fail("size " + path);
    void* p = mmap(nullptr, sizeof(T), write ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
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
  bool read(T& out) const {
    for (int tries = 0; tries < 1000; tries++) {
      u64 v = version_.load(std::memory_order_acquire);
      if (v & 1) continue;
      Words w;
      for (size_t i = 0; i < kWords; i++) w[i] = word_[i].load(std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_acquire);
      if (version_.load(std::memory_order_relaxed) == v) {
        memcpy(&out, w.data(), sizeof out);
        return v != 0;  // Zero means nothing was ever written.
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
  u64 ready;
};
struct Worker {
  Slot<Status> status;
  // For the freeze catcher: what this worker is working on, and since when.
  alignas(128) std::atomic<i64> busy;
  std::atomic<u64> busy_seq;
  std::atomic<u64> busy_side;
};
// Every quote has one writer, the worker that owns its asset.
struct Board {
  Slot<Quote> quote[kAssets];
  Worker worker[kAssets];  // Only the first `workers` are in use.
  std::atomic<u64> workers;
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
