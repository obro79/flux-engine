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

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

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
  if (const int why = posix_fallocate(fd, 0, off_t(bytes))) {
    if (!ftruncate(fd, off_t(have))) errno = why;  // Gives back what it did get, or the disk stays full for everyone.
    fail("no room on the disk for a new file");
  }
#endif
  if (ftruncate(fd, off_t(bytes))) fail("size a new file");
}

// Puts a file on the disk itself. On macOS fsync stops at the drive's own cache,
// which a power cut empties. The full version empties that cache too. It takes
// about 5 ms, so never call it on the live path.
//
// `forced` is false in a program that promises nothing about a power cut (safe.cpp). It says so once, at its
// start. Then macOS hands the data to the drive and the drive may keep it in its cache. To empty that cache holds
// up every other write on the drive. With full books two copies asked for it all the time, and their journals waited.
// To hand over nothing was tried too. Then gigabytes pile up, and now and then everything stood still for seconds.
inline bool forced = true;
inline void sync_disk(int fd) {
#if defined(__APPLE__)
  if (forced && !fcntl(fd, F_FULLFSYNC)) return;  // Not every disk can. Then do what it can.
#endif
  if (fsync(fd)) fail("sync to disk");
}
inline void write_all(int fd, std::string_view text, const std::string& path) {
  while (!text.empty()) {
    const ssize_t n = write(fd, text.data(), std::min<size_t>(text.size(), 1 << 30));  // macOS takes less than 2 GB at once.
    if (n < 0 && errno != EINTR) fail("write " + path);
    text.remove_prefix(size_t(std::max<ssize_t>(n, 0)));
  }
}
// An open file, closed however we leave. Makes its folder too, if it may make the file.
struct File {
  int fd;
  File(const std::string& path, int how) {
    if (how & O_CREAT) std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    if ((fd = ::open(path.c_str(), how | O_CLOEXEC, 0644)) < 0) fail("open " + path);
  }
  File(const File&) = delete;
  ~File() { close(fd); }
};
// Gives a finished file its real name, over an old one if there is one. A name
// belongs to the folder, so the folder has to reach the disk too.
inline void put_in_place(const std::string& from, const std::string& to) {
  if (rename(from.c_str(), to.c_str())) fail("rename " + from);
  sync_disk(File(to.substr(0, to.rfind('/')), O_RDONLY).fd);
}

// Deletes files on a thread of its own, so that no slow disk holds up the exchange here: one that is silent for
// long loses the lead. That is caution. Five runs in turns with a plain unlink instead showed no clear difference.
// The name is free at once: the file first gets another one, that begins with `prefix`. What a program that was
// killed left of those goes at the start.
class Bin {
  const std::string prefix_;
  u64 count_ = 0;
  std::mutex m_;
  std::condition_variable more_;
  std::vector<std::string> full_;
  bool over_ = false;
  std::thread thread_;

  void empty() {
    for (std::unique_lock l(m_);;) {
      more_.wait(l, [&] { return over_ || !full_.empty(); });
      if (full_.empty()) return;
      const auto some = std::exchange(full_, {});
      l.unlock();
      for (auto& path : some) unlink(path.c_str());  // If it stays, the next start tries again.
      l.lock();
    }
  }

 public:
  explicit Bin(const std::string& prefix) : prefix_(prefix) {
    std::vector<std::string> left;
    for (auto& e : std::filesystem::directory_iterator(std::filesystem::path(prefix).parent_path()))
      if (e.path().string().starts_with(prefix)) left.push_back(e.path().string());
    for (auto& path : left) unlink(path.c_str());
    thread_ = std::thread([this] { empty(); });
  }
  Bin(const Bin&) = delete;
  ~Bin() {
    {
      const std::lock_guard l(m_);
      over_ = true;
    }
    more_.notify_one();
    thread_.join();
  }
  // Nothing happens if there is no such file.
  void take(const std::string& path) {
    const std::string to = prefix_ + std::to_string(++count_);
    if (rename(path.c_str(), to.c_str())) {
      if (errno == ENOENT || !unlink(path.c_str())) return;  // Perhaps a full disk has no room for a new name.
      fail("delete " + path);
    }
    const std::lock_guard l(m_);
    full_.push_back(to);
    more_.notify_one();
  }
};

// Only one program at a time may do some jobs. Holds a lock for life. The system
// lets go of it however the program ends. Without a name it locks the folder
// itself, which needs no new file and so works on a full disk. Everyone who reads
// old log files shares that one. Whoever deletes them must have it alone.
class Lock {
  File file_;

 public:
  Lock(const std::string& dir, const std::string& name, const std::string& busy, int how = LOCK_EX | LOCK_NB)
      : file_(name.empty() ? dir : dir + "/" + name + ".lock", name.empty() ? O_RDONLY : O_RDWR | O_CREAT) {
    if (!flock(file_.fd, how)) return;
    if (errno != EWOULDBLOCK) fail("lock " + dir + " " + name);  // Only that one means that somebody has it.
    errno = 0, fail(busy);
  }
  int fd() const { return file_.fd; }
};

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
  // Shared, because a thread that could not be started takes what it was given with it.
  auto run = [held = std::make_shared<F>(std::move(f))] {
    // The future keeps `held` until somebody asks for the result. Move it out, so
    // that what it owns, perhaps a 64 MB mapping, is let go of here and not there.
    auto work = std::move(*held);
    return work();
  };
  try {
    return std::async(std::launch::async, [run] {
#if !defined(__APPLE__)
      cpu_set_t any;
      memset(&any, 0xff, sizeof any);
      CPU_CLR(size_t(sched_getcpu()), &any);  // Linux only moves a thread that may not stay. With one core this fails, and it stays.
      sched_setaffinity(0, sizeof any, &any);
#endif
      return run();
    });
  } catch (const std::system_error&) {  // No thread to be had. Doing it here is slow, and better than to stop.
    std::packaged_task<decltype(run())()> here(run);
    here();
    return here.get_future();
  }
}

// One mapped file.
class Map {
 public:
  Map() = default;
  Map(int fd, size_t size, bool write) : fd_(fd), size_(size) {
    void* p = mmap(nullptr, size, write ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) close(fd), fail("map log");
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
  // Past the end there is nothing, the same as an empty place.
  u64 word(size_t at) const { return at + 8 <= size_ ? __atomic_load_n(reinterpret_cast<const u64*>(at_ + at), __ATOMIC_ACQUIRE) : 0; }
  void commit(size_t at, u64 w) { __atomic_store_n(reinterpret_cast<u64*>(at_ + at), w, __ATOMIC_RELEASE); }
  // Forces part of it onto the disk. `through` is a file nobody writes to: asking
  // through this one would freeze whoever is writing to it.
  void save(size_t from, size_t end, int through) const {
    if (msync(at_ + from, end - from, MS_SYNC)) fail("sync file");
    sync_disk(through);
  }

 private:
  int fd_ = -1;
  size_t size_ = 0;
  char* at_ = nullptr;
};

// Forces all that a folder holds onto the disk: what was written there while nobody asked for that. Mapped first,
// because a sync alone need not see what somebody wrote through a mapping.
inline void sync_all(const std::string& dir) {
  std::vector<std::string> files;
  for (auto& e : std::filesystem::directory_iterator(dir))
    if (e.is_regular_file() && e.file_size()) files.push_back(e.path().string());
  for (auto& f : files) {
    const int fd = ::open(f.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat s;
    if (fd < 0 || fstat(fd, &s)) fail("open " + f);
    Map(fd, size_t(s.st_size), false).save(0, size_t(s.st_size), fd);
  }
  sync_disk(File(dir, O_RDONLY).fd);
}

// Makes a whole new file: `start`, then zeros. Its space is really reserved, so a
// full disk is an error here and not a crash later. It gets its name last, when
// all of it is on the disk. Takes about 50 ms for 64 MB.
inline Map make_file(const std::string& path, u64 bytes, std::string_view start = {}) {
  const std::string unnamed = path + ".new";
  File file(unnamed, O_RDWR | O_CREAT | O_TRUNC);
  reserve(file.fd, 0, bytes);
  Map m(dup(file.fd), bytes, true);
  memset(std::copy(start.begin(), start.end(), m.data()), 0, bytes - start.size());
  m.save(0, bytes, file.fd);
  put_in_place(unnamed, path);
  // Saving a page takes away the right to write to it. The first write to it then
  // costs 2 us, and 1 ms on a bad day. Pay for that here, not on the live path.
  // Linux saves such pages again after about 30 s, so there it only helps a busy log.
  // Volatile, or the compiler sees that nothing changes and leaves the write out.
  for (size_t at = 0; at < bytes; at += 4096) __atomic_fetch_or(reinterpret_cast<volatile u64*>(m.data() + at), 0, __ATOMIC_RELAXED);
  return m;
}
}  // namespace flux
