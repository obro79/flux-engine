// The parts that talk to the operating system: locks, files with their space
// set aside, forcing data onto the disk, mapped files, and slow work on another
// thread. Nothing here knows what a log is.
#pragma once
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <future>
#include <utility>

#include "common.hpp"

namespace flux {
[[noreturn]] inline void fail(const std::string& what) {
  throw std::runtime_error(what + (errno ? std::string(": ") + strerror(errno) : ""));
}

// Gives a file its size with the space really set aside. A file mapped into
// memory without that kills the program that writes to it when the disk is full.
inline void reserve(int fd, u64 have, u64 bytes) {
  if (have >= bytes) return;
#if defined(__APPLE__)
  fstore_t want{F_ALLOCATEALL, F_PEOFPOSMODE, 0, off_t(bytes - have), 0};
  if (fcntl(fd, F_PREALLOCATE, &want)) fail("no room on the disk for a new file");
#else
  if ((errno = posix_fallocate(fd, 0, off_t(bytes)))) fail("no room on the disk for a new file");
#endif
  if (ftruncate(fd, off_t(bytes))) fail("size a new file");
}

// Only one program at a time may do some jobs. Holds a lock for life. The
// system lets go of it however the program ends.
class Lock {
  int fd_;

 public:
  Lock(const std::string& dir, const std::string& name, const char* busy) {
    std::filesystem::create_directories(dir);
    fd_ = ::open((dir + "/" + name + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0 || flock(fd_, LOCK_EX | LOCK_NB)) fail(busy);
  }
  Lock(const Lock&) = delete;
  ~Lock() { close(fd_); }
  int fd() const { return fd_; }
};

// Puts a file on the disk itself. On macOS fsync stops at the drive's own cache,
// which a power cut empties. The full version empties that cache too. It takes
// about 5 ms, so never call it on the live path.
inline void sync_disk(int fd) {
#if defined(__APPLE__)
  if (!fcntl(fd, F_FULLFSYNC)) return;  // Not every disk can. Then do what it can.
#endif
  if (fsync(fd)) fail("sync to disk");
}

// Makes this thread the owner of a core: it will spin instead of sleeping.
// Waking a sleeping thread costs tens of microseconds, sometimes milliseconds.
// Linux: pin to `cpu`, which should be one kept free for us (isolcpus).
// macOS cannot pin. Its scheduler lowers the priority of any thread that never
// sleeps, then pauses it for 10 ms or more at a time. A fixed priority stops
// nearly all of that. Only worth it with a fast core free for every program that
// does this: on a crowded machine two of them take turns, and lose to sleeping.
inline void own_core(int cpu) {
#if defined(__APPLE__)
  if (cpu >= 0) fprintf(stderr, "--cpu does nothing on macOS, which cannot pin a program to a core\n");
  sched_param p{};
  p.sched_priority = sched_get_priority_max(SCHED_RR);
  if (pthread_setschedparam(pthread_self(), SCHED_RR, &p)) fprintf(stderr, "could not fix the priority\n");
#else
  if (cpu < 0) return;
  cpu_set_t one;
  CPU_ZERO(&one);
  CPU_SET(size_t(cpu), &one);
  if (sched_setaffinity(0, sizeof one, &one)) fail("pin to core");
#endif
}
// Slow work on another thread. On Linux a new thread inherits its parent's pin,
// so without this it would fight the live path for the very core we reserved.
template <class F>
auto aside(F f) {
  return std::async(std::launch::async, [held = std::move(f)]() mutable {
#if !defined(__APPLE__)
    cpu_set_t any;
    memset(&any, 0xff, sizeof any);
    sched_setaffinity(0, sizeof any, &any);
#endif
    // The future keeps `held` until somebody asks for the result. Move it out, so
    // that what it owns, perhaps a 64 MB mapping, is let go of here and not there.
    auto f = std::move(held);
    return f();
  });
}

// One mapped file.
class Map {
 public:
  Map() = default;
  Map(int fd, size_t size, bool write) : fd_(fd), size_(size) {
    void* p = mmap(nullptr, size, write ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) fail("map log");
    at_ = static_cast<char*>(p);
  }
  Map(Map&& o) noexcept { swap(o); }
  Map& operator=(Map&& o) noexcept {
    swap(o);
    return *this;
  }
  ~Map() {
    if (at_) munmap(at_, size_);
    if (fd_ >= 0) close(fd_);
  }
  void swap(Map& o) {
    std::swap(fd_, o.fd_);
    std::swap(size_, o.size_);
    std::swap(at_, o.at_);
  }
  explicit operator bool() const { return at_; }
  char* data() const { return at_; }
  size_t size() const { return size_; }
  int fd() const { return fd_; }
  // The commit word at a position. Seeing it means seeing everything before it.
  u64 word(size_t at) const { return __atomic_load_n(reinterpret_cast<const u64*>(at_ + at), __ATOMIC_ACQUIRE); }
  void commit(size_t at, u64 w) { __atomic_store_n(reinterpret_cast<u64*>(at_ + at), w, __ATOMIC_RELEASE); }

 private:
  int fd_ = -1;
  size_t size_ = 0;
  char* at_ = nullptr;
};
}  // namespace flux
