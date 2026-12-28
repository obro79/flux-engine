// The files of whoever plays a tape: the tape itself, and notes that grow row by row. All
// are mapped into memory, so what was noted survives if the program is killed.
#pragma once
#include <atomic>
#include <memory>
#include <span>
#include <thread>

#include "../shared.hpp"
#include "tape.hpp"

namespace flux::day {
// A file of rows that grows, with its space really set aside. The first write to a page of it can wait
// for the disk, and while the exchange writes a lot that can be long. Meanwhile we would send nothing and
// hear nothing. So a thread does that first write, a little ahead of us.
template <class T>
class NoteRows {
  std::string path_;
  std::unique_ptr<File> file_;
  Map map_;
  size_t room_ = 0, used_ = 0;
  std::atomic<size_t> reached_{0};
  std::atomic<bool> over_{false};
  std::thread ahead_;

  void walk_ahead(const Map& own) const {
    for (size_t done = 0; !over_; usleep(1000))
      for (const size_t end = std::min(own.size() & ~size_t(7), reached_ * sizeof(T) + (32 << 20)); done < end && !over_; done += 4096)
        __atomic_fetch_or(reinterpret_cast<volatile u64*>(own.data() + done), 0, __ATOMIC_RELAXED);  // Changes nothing.
  }
  void stop() {
    over_ = true;
    if (ahead_.joinable()) ahead_.join();
  }

 public:
  NoteRows(const std::string& path, size_t room) : path_(path), file_(std::make_unique<File>(path, O_RDWR | O_CREAT | O_EXCL)) {
    grow(room);
    // It has a view of its own, because ours is replaced when the file grows. Then it has nothing more to do.
    ahead_ = std::thread(&NoteRows::walk_ahead, this, Map(dup(file_->fd), room * sizeof(T), true));  // Not a lambda that holds it: gcc 15 thinks part of that is not set.
  }
  ~NoteRows() { stop(); }
  T* at(size_t i) {
    if (i > reached_.load(std::memory_order_relaxed)) reached_.store(i, std::memory_order_relaxed);
    return reinterpret_cast<T*>(map_.data()) + i;
  }
  size_t used() const { return used_; }
  void grow(size_t room) {
    reserve(file_->fd, room_ * sizeof(T), room * sizeof(T));
    map_ = Map(dup(file_->fd), room * sizeof(T), true);
    room_ = room;
  }
  T* next(size_t n = 1) {  // The first of n in a row.
    if (used_ + n > room_) grow(room_ + std::max(room_ / 2, 1024 + n));
    used_ += n;
    return at(used_ - n);
  }
  // Gives back what was not needed.
  void end(size_t rows) {
    stop();
    map_ = Map();
    if (ftruncate(file_->fd, off_t(rows * sizeof(T)))) fail("shorten " + path_);
  }
};

struct Tape {
  Map map;
  TapeHead head;
  std::span<const TapeLine> lines;
  explicit Tape(const std::string& path) {
    const File file(path, O_RDONLY);
    struct stat s;
    if (fstat(file.fd, &s)) fail("look at " + path);
    if (size_t(s.st_size) < sizeof head) errno = 0, fail(path + " is not a tape");
    map = Map(dup(file.fd), size_t(s.st_size), false);
    memcpy(&head, map.data(), sizeof head);
    const size_t body = map.size() - sizeof head;
    if (head.magic != kTapeMagic || head.lines > body / sizeof(TapeLine) || head.trades > body / sizeof(TapeTrade) || body != head.lines * sizeof(TapeLine) + head.trades * sizeof(TapeTrade))
      errno = 0, fail(path + " is not a tape, or not all of it");
    if (crc32(map.data() + sizeof head, body) != head.crc) errno = 0, fail(path + " is damaged");
    lines = {reinterpret_cast<const TapeLine*>(map.data() + sizeof head), head.lines};
  }
};

// Messages of Nasdaq's formats, each as it came. A row is this head, the message, and zeros up
// to a multiple of 8. The time is written last: a row without one was never finished.
struct Noted {
  i64 when;
  u32 number;  // In its stream, from 1.
  u16 who;     // The trader whose stream it is, or 0 for the public one.
  u16 size;    // Of the message.
};
static_assert(sizeof(Noted) == 16);
class Notebook {
  NoteRows<u64> rows_;
  u64 count_ = 0;

 public:
  Notebook(const std::string& path, size_t bytes) : rows_(path, bytes / 8) {}
  void note(i64 now, u64 number, u16 who, std::string_view m) {
    char* row = reinterpret_cast<char*>(rows_.next((sizeof(Noted) + m.size() + 7) / 8));
    const Noted head{0, u32(number), who, u16(m.size())};
    memcpy(row, &head, sizeof head), memcpy(row + sizeof head, m.data(), m.size());
    __atomic_store_n(reinterpret_cast<i64*>(row), now, __ATOMIC_RELEASE);
    count_++;
  }
  u64 count() const { return count_; }
  void end() { rows_.end(rows_.used()); }
};
}  // namespace flux::day
