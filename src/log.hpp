// The numbered log. A recorder appends records; any number of readers follow.
//
// Each file is created, sized and touched ahead of time, then mapped into
// memory. Writing is a copy into that memory, so the live path makes no file
// calls. The operating system owns the pages, so they survive the death of any
// program. Surviving a power cut also needs an occasional sync.
//
// A record is a 48-byte header, the payload, and padding to 8 bytes. Its first
// eight bytes (length and CRC) are written last, in one step. Zero there means
// "not finished yet". All ones means "carry on in the next file".
#pragma once
#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <future>
#include <utility>
#include <vector>

#include "common.hpp"

namespace flux {
enum Kind : u8 { Frame = 1, Snapshot, Open, Close, Tick, End };
inline constexpr u16 kAll = 0xffff;  // Open and Close may apply to every stream.
inline constexpr u32 kMaxPayload = 64u << 20;
inline constexpr u64 kNextFile = ~u64(0);

struct Rec {
  u32 len, crc;
  u64 seq;     // Position in this log, from 1, with no holes.
  i64 t;       // When the recorder received it.
  i64 sent;    // When the sender meant to send it (fake exchange only).
  u64 src;     // The fake exchange's own number for this market's message.
  u16 stream;  // venue * 12 + asset
  Kind kind;
  u8 fmt;  // Which exchange's format the payload uses.
  u32 pad;
};
static_assert(sizeof(Rec) == 48);
inline size_t record_size(u32 len) { return sizeof(Rec) + ((size_t(len) + 7) & ~size_t(7)); }
inline u32 record_crc(const Rec& r, const char* payload) {
  return crc32(payload, r.len, crc32(reinterpret_cast<const char*>(&r) + 8, sizeof(Rec) - 8, crc32(&r.len, 4)));
}
inline std::string log_path(const std::string& dir, char name, u64 index) {
  char b[32];
  snprintf(b, sizeof b, "/%c-%08llu.log", name, (unsigned long long)index);
  return dir + b;
}
[[noreturn]] inline void fail(const std::string& what) {
  throw std::runtime_error(what + (errno ? std::string(": ") + strerror(errno) : ""));
}

// Makes this thread the owner of a core: it will spin instead of sleeping.
// Waking a sleeping thread costs tens of microseconds, sometimes milliseconds.
// Linux: pin to `cpu`, which should be one kept free for us (isolcpus).
// macOS cannot pin. Its scheduler lowers the priority of any thread that never
// sleeps, then pauses it for 10 ms or more at a time. A fixed priority stops
// nearly all of that. Only worth it with a fast core free for every program that
// does this: on a crowded machine two of them take turns, and lose to sleeping.
inline void own_core([[maybe_unused]] int cpu) {
#if defined(__APPLE__)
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
  return std::async(std::launch::async, [f = std::move(f)]() mutable {
#if !defined(__APPLE__)
    cpu_set_t any;
    memset(&any, 0xff, sizeof any);
    sched_setaffinity(0, sizeof any, &any);
#endif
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

class LogReader {
 public:
  // Starts after record `after`, at a position a checkpoint remembered.
  LogReader(std::string dir, char name, u64 index = 1, u64 offset = 0, u64 after = 0)
      : dir_(std::move(dir)), name_(name), index_(index), at_(offset), seq_(after) {}
  u64 seq() const { return seq_; }
  u64 index() const { return index_; }
  u64 offset() const { return at_; }

  // The next record, or false if there is nothing finished yet. The payload
  // points into the log and stays valid until the next call. `mine` has one bit
  // per asset. A payload for any other asset is stepped over unchecked, and
  // comes back as null so that nobody can use it.
  bool next(Rec& r, const char*& payload, u32 mine = ~0u) {
    if (!map_ && !open(index_)) return false;
    u64 w = at_ + 8 <= map_.size() ? map_.word(at_) : kNextFile;
    if (w == 0) return get_ready(), false;
    if (w == kNextFile) {
      // A file that grew after we mapped it looks full too. Look again.
      if (at_ + 8 > map_.size() && grew()) return next(r, payload, mine);
      if (!change_file()) return false;
      index_++;
      at_ = 0;
      return next(r, payload, mine);
    }
    if (at_ + sizeof r > map_.size() && !grew()) damaged();
    memcpy(&r, map_.data() + at_, sizeof r);
    size_t size = record_size(r.len);
    if (r.len > kMaxPayload) damaged();
    if (at_ + size > map_.size() && !grew()) damaged();
    bool ours = r.stream >= kStreams || (mine >> (r.stream % kAssets) & 1);
    payload = ours ? map_.data() + at_ + sizeof r : nullptr;
    if (at_ + size > map_.size() || (ours && record_crc(r, payload) != r.crc)) damaged();
    if (r.seq != seq_ + 1) throw std::runtime_error("log numbers are not continuous");
    seq_ = r.seq;
    at_ += size;
    return true;
  }

 private:
  // Only finished records are ever visible, so a bad one is never "still on
  // its way". Stop rather than step over it.
  [[noreturn]] void damaged() { throw std::runtime_error("damaged record after " + std::to_string(seq_)); }
  Map map_file(u64 index) const {
    int fd = ::open(log_path(dir_, name_, index).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat s;
    if (fstat(fd, &s) || s.st_size < 8) return close(fd), Map();
    return Map(fd, size_t(s.st_size), false);
  }
  bool open(u64 index) {
    Map m = map_file(index);
    return m ? map_ = std::move(m), true : false;
  }
  // Changing file means mapping one and unmapping another, about 150 us. With
  // nothing to read there is time to do both now, before anyone is waiting.
  void get_ready() {
    if (old_) closing_ = aside([old = std::move(old_)] {});
    if (!ahead_ && tried_ != seq_) tried_ = seq_, ahead_ = map_file(index_ + 1);
  }
  bool change_file() {
    // A repair may have moved the file we mapped early out of the way.
    struct stat mine, now;
    bool same = ahead_ && !fstat(ahead_.fd(), &mine) && !stat(log_path(dir_, name_, index_ + 1).c_str(), &now) &&
                mine.st_ino == now.st_ino;
    Map m = same ? std::move(ahead_) : map_file(index_ + 1);
    ahead_ = Map();
    if (!m) return false;
    old_ = std::exchange(map_, std::move(m));
    return true;
  }
  bool grew() {
    size_t before = map_.size();
    return open(index_) && map_.size() > before;
  }
  std::string dir_;
  char name_;
  Map map_, ahead_, old_;
  std::future<void> closing_;
  u64 index_, at_, seq_, tried_ = ~u64(0);
};

class LogWriter {
 public:
  LogWriter(std::string dir, char name, u64 file_bytes) : dir_(std::move(dir)), name_(name), bytes_(file_bytes & ~u64(7)) {
    std::filesystem::create_directories(dir_);
    // Two writers on one log would destroy it, so hold a lock for life.
    lock_ = ::open((dir_ + "/" + name_ + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_ < 0 || flock(lock_, LOCK_EX | LOCK_NB)) fail("another recorder owns this log");
    recover();
    tidy();
  }
  LogWriter(const LogWriter&) = delete;
  ~LogWriter() {
    if (lock_ >= 0) close(lock_);
  }
  u64 seq() const { return seq_; }
  const std::string& damage() const { return damage_; }  // Where a damaged file was copied, if one was.

  void add(Rec r, const char* payload) {
    size_t size = record_size(r.len);
    if (at_ + size > map_.size()) roll(size);
    r.seq = ++seq_;
    r.pad = 0;
    r.crc = record_crc(r, payload);
    if (!r.len && !r.crc) r.pad = 1, r.crc = record_crc(r, payload);  // A finished record's first word is never zero.
    u64 word;
    memcpy(&word, &r, 8);
    char* p = map_.data() + at_;
    memcpy(p + 8, reinterpret_cast<const char*>(&r) + 8, sizeof r - 8);
    if (r.len) memcpy(p + sizeof r, payload, r.len);
    map_.commit(at_, word);
    at_ += size;
  }
  // The slow part of changing file: about 90 us. The recorder calls this when it
  // has nothing to do. If it never has, roll() does it before it is needed.
  void tidy() {
    if (old_) {
      std::erase_if(retiring_, [](auto& f) { return ready(f) && (f.get(), true); });  // get() throws if it failed.
      retiring_.push_back(aside([old = std::move(old_)] {
        if (fsync(old.fd())) fail("sync log");
      }));
    }
    while (next_.size() < kAhead) {
      auto path = log_path(dir_, name_, index_ + 1 + next_.size());
      next_.push_back(aside([path, bytes = bytes_] { return prepare(path, bytes); }));
    }
  }
  // Forces what is written so far onto the disk, on another thread. A page
  // being saved cannot be written to, so the page in use is left for next time:
  // saving it would freeze the live path for about a millisecond. `all` saves it
  // too, and waits. So does a log too quiet to have finished a page since.
  void sync(bool all = false) {
    if (all) tidy();  // A file just finished may still be waiting its turn.
    if (syncing_.valid() && !all && !ready(syncing_)) return;
    if (syncing_.valid()) syncing_.get();
    size_t from = synced_, page = size_t(getpagesize()), end = at_ / page * page;
    if (all || end == from) end = at_;
    if (end == from) return;
    synced_ = end / page * page;
    syncing_ = aside([fd = dup(map_.fd()), size = map_.size(), from, end] {
      Map map(fd, size, false);  // Its own, because the live one may be closed meanwhile.
      if (msync(map.data() + from, end - from, MS_SYNC)) fail("sync log");
    });
    if (all) syncing_.get();
  }

 private:
  // One new file usually takes 2 ms to prepare, but 180 ms has been seen when
  // the disk is busy. Having several ready means the live path never waits.
  static constexpr size_t kAhead = 3;
  template <class T>
  static bool ready(const std::future<T>& f) {
    return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  }

  // Creates a file with its space really reserved and its pages in memory, so
  // neither a full disk nor a slow one can surprise the live path later.
  static Map prepare(const std::string& path, u64 bytes) {
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) fail("create log");
    struct stat s;
    if (fstat(fd, &s)) fail("create log");
    bytes = std::max(bytes, u64(s.st_size) & ~u64(7));
#if defined(__APPLE__)
    fstore_t want{F_ALLOCATEALL, F_PEOFPOSMODE, 0, off_t(bytes) - s.st_size, 0};
    if (want.fst_length > 0 && fcntl(fd, F_PREALLOCATE, &want)) fail("reserve log space");
#else
    if ((errno = posix_fallocate(fd, 0, off_t(bytes)))) fail("reserve log space");
#endif
    if (ftruncate(fd, off_t(bytes))) fail("size log");
    Map m(fd, bytes, true);
    for (size_t at = 0; at < bytes; at += 4096) {
      auto p = reinterpret_cast<u64*>(m.data() + at);
      __atomic_fetch_or(p, 0, __ATOMIC_RELAXED);  // Touch the page for writing without changing it.
    }
    return m;
  }
  void roll(size_t need) {
    if (at_ + 8 <= map_.size()) map_.commit(at_, kNextFile);
    // Old files reach the disk in their own time. Never wait for one here: a
    // slow disk would hold up the feed.
    if (old_) tidy();
    index_++;
    old_ = std::exchange(map_, next_.front().get());
    next_.pop_front();
    if (need > map_.size()) map_ = prepare(log_path(dir_, name_, index_), need);  // One huge message. Rare.
    at_ = synced_ = 0;
  }
  // Finds the end of the log, reading only the newest file in use. A killed
  // recorder leaves an unfinished record, which is wiped. A finished record with
  // a bad CRC means something worse, such as a power cut: keep a copy of the
  // file, cut there, and say so.
  void recover() {
    auto used = [&](u64 i) {
      auto path = log_path(dir_, name_, i);
      int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
      u64 w = 0;
      bool yes = fd >= 0 && pread(fd, &w, 8, 0) == 8 && w;
      if (fd >= 0) close(fd);
      return yes;
    };
    index_ = 1;
    for (auto& e : std::filesystem::directory_iterator(dir_)) {
      auto f = e.path().filename().string();
      if (f.size() == 14 && f[0] == name_ && f[1] == '-' && f.ends_with(".log")) index_ = std::max<u64>(index_, std::stoull(f.substr(2, 8)));
    }
    while (index_ > 1 && !used(index_)) index_--;
    map_ = prepare(log_path(dir_, name_, index_), used(index_) ? 0 : bytes_);
    bool full = false, first = true;
    while (!full) {
      u64 w = at_ + 8 <= map_.size() ? map_.word(at_) : kNextFile;
      if (w == 0) break;
      if ((full = w == kNextFile)) break;
      Rec r{};
      if (at_ + sizeof r <= map_.size()) memcpy(&r, map_.data() + at_, sizeof r);
      size_t size = record_size(r.len);
      if (first) seq_ = r.seq - 1;
      first = false;
      if (r.seq != seq_ + 1 || r.len > kMaxPayload || at_ + size > map_.size() || record_crc(r, map_.data() + at_ + sizeof r) != r.crc) {
        set_aside();
        break;
      }
      seq_ = r.seq;
      at_ += size;
    }
    if (full) {
      map_ = prepare(log_path(dir_, name_, ++index_), bytes_);
      at_ = 0;
    }
    memset(map_.data() + at_, 0, map_.size() - at_);
  }
  void set_aside() {
    auto path = log_path(dir_, name_, index_);
    damage_ = path + ".damaged";
    std::filesystem::copy_file(path, damage_, std::filesystem::copy_options::overwrite_existing);
    for (u64 i = index_ + 1; std::filesystem::exists(log_path(dir_, name_, i)); i++) {
      auto later = log_path(dir_, name_, i);
      std::filesystem::rename(later, later + ".damaged");
    }
    std::filesystem::remove(dir_ + "/checkpoint");  // It may describe records that are now cut.
    // If the very first record is bad its number is unknown, and guessing could
    // reuse one. Someone has to look.
    if (at_ == 0 && index_ > 1) throw std::runtime_error("log file " + path + " is damaged from its first byte");
    if (at_ == 0) seq_ = 0;
  }
  std::string dir_, damage_;
  char name_;
  u64 bytes_, index_ = 1, at_ = 0, seq_ = 0;
  size_t synced_ = 0;  // Every page before this one has been sent to the disk.
  int lock_ = -1;
  Map map_, old_;
  std::deque<std::future<Map>> next_;
  std::vector<std::future<void>> retiring_;
  std::future<void> syncing_;
};
}  // namespace flux
