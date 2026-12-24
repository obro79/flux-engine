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
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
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
    if (w == 0) return false;
    if (w == kNextFile) {
      // A file that grew after we mapped it looks full too. Look again.
      if (at_ + 8 > map_.size() && grew()) return next(r, payload, mine);
      if (!open(index_ + 1)) return false;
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
  bool open(u64 index) {
    int fd = ::open(log_path(dir_, name_, index).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat s;
    if (fstat(fd, &s) || s.st_size < 8) return close(fd), false;
    map_ = Map(fd, size_t(s.st_size), false);
    return true;
  }
  bool grew() {
    size_t before = map_.size();
    return open(index_) && map_.size() > before;
  }
  std::string dir_;
  char name_;
  Map map_;
  u64 index_, at_, seq_;
};

class LogWriter {
 public:
  LogWriter(std::string dir, char name, u64 file_bytes) : dir_(std::move(dir)), name_(name), bytes_(file_bytes & ~u64(7)) {
    std::filesystem::create_directories(dir_);
    // Two writers on one log would destroy it, so hold a lock for life.
    lock_ = ::open((dir_ + "/" + name_ + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_ < 0 || flock(lock_, LOCK_EX | LOCK_NB)) fail("another recorder owns this log");
    recover();
    next_ = std::async(std::launch::async, prepare, log_path(dir_, name_, index_ + 1), bytes_);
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
  // Forces what is written so far onto the disk, on another thread.
  void sync() {
    if (syncing_.valid() && syncing_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    if (syncing_.valid()) syncing_.get();
    int fd = dup(map_.fd());
    syncing_ = std::async(std::launch::async, [fd] {
      int bad = fsync(fd);
      close(fd);
      if (bad) fail("sync log");
    });
  }

 private:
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
    if (retiring_.valid()) retiring_.get();
    retiring_ = std::async(std::launch::async, [old = std::move(map_)] {
      if (fsync(old.fd())) fail("sync log");
    });
    index_++;
    map_ = next_.get();
    if (need > map_.size()) map_ = prepare(log_path(dir_, name_, index_), need);  // One huge message. Rare.
    at_ = 0;
    next_ = std::async(std::launch::async, prepare, log_path(dir_, name_, index_ + 1), bytes_);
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
  int lock_ = -1;
  Map map_;
  std::future<Map> next_;
  std::future<void> retiring_, syncing_;
};
}  // namespace flux
