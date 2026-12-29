// The newest bytes of a journal, for a machine that promises only what outlives its program (--store memory).
//
// A write() waits when the disk is busy, also one that nobody syncs: with a large snapshot under way it took up to
// 0.3 seconds, in both copies at once, and all trading stood still. So the thread that trades copies its bytes into a
// mapped file of a fixed size, the tail. The system owns those pages, so a kill does not take them, just as it does
// not take what write() was given. Another thread moves them on into the parts of the journal.
//
// After a kill the next start does what that thread did not get to. To do some of it twice does no harm: the same
// bytes go to the same places. After a power cut the tail is as worthless as the journal, and goes with it (safe.cpp).
//
// If the disk is behind by more than the tail holds, the trading thread waits for it, as it always did.
#pragma once
#include <atomic>
#include <cstring>
#include <deque>
#include <exception>

#include "log.hpp"
#include "pair_msg.hpp"

namespace flux::pair {
inline std::string journal_path(const std::string& path, u64 part) { return part == 1 ? path : path + "-" + std::to_string(part); }
// Opens a file that only one program at a time may have. The system lets go of it however that one ends.
inline std::unique_ptr<File> held(const std::string& path, int how = 0) {
  auto file = std::make_unique<File>(path, O_RDWR | O_CREAT | how);
  if (!flock(file->fd, LOCK_EX | LOCK_NB)) return file;
  if (errno != EWOULDBLOCK) fail("lock " + path);  // Only that one means that somebody has it.
  errno = 0, fail("another program has " + path);
}
// Whoever has this one has the journal: all its parts, its tail, and the right to delete them. Its name stays the same while
// parts come and go, and it is never deleted.
inline std::unique_ptr<File> lock_of(const std::string& path) { return held(path + ".lock"); }

class Tail {
  // How far the bytes are in the files: up to byte `filed`, counted since this tail was made. That one is in part
  // `part`, after `size` bytes of it, and `left` more belong to the same piece.
  struct Spot {
    u64 filed = 0, part = 1, size = 0, left = 0;
  };
  struct Head {
    u64 magic;
    u64 end;    // All bytes before this one are here for good.
    u64 which;  // The spot that counts. The other one may be half written.
    Spot spot[2];
  };
  static constexpr u64 kMagic = 0x314c494154584c46;  // "FLXTAIL1"
  static constexpr size_t kFront = 4096;             // Then the bytes, round and round.
  // Written at once. After each time there is room again. All that waited went at once before, and a tail that was full
  // held up trading until the last byte of it was written.
  static constexpr u64 kAtOnce = 1 << 20;
  static_assert(sizeof(Head) <= kFront);

  const std::string path_;
  Map map_;
  const u64 room_;
  Spot spot_;
  std::unique_ptr<File> file_;  // That part.
  const bool holds_;            // An older program looks at the lock of the newest part and at no other. So while we run we hold that too.

  static std::string name(const std::string& path) { return path + "-tail"; }
  Head& head() const { return *reinterpret_cast<Head*>(map_.data()); }
  static u64 load(const u64& x) { return __atomic_load_n(&x, __ATOMIC_ACQUIRE); }
  static void store(u64& x, u64 v) { __atomic_store_n(&x, v, __ATOMIC_RELEASE); }

  // f(where, how many) for the one or two stretches in which these bytes lie.
  template <class F>
  void stretches(u64 from, u64 size, F&& f) const {
    const u64 at = from % room_, first = std::min(size, room_ - at);
    f(map_.data() + kFront + at, first);
    if (size > first) f(map_.data() + kFront, size - first);
  }
  StoredHead piece_at(u64 from) const {
    StoredHead h;
    char* to = reinterpret_cast<char*>(&h);
    stretches(from, sizeof h, [&](const char* p, u64 n) { memcpy(to, p, n), to += n; });
    return h;
  }
  void open_part(int how) {
    const std::string part = journal_path(path_, spot_.part);
    file_ = holds_ ? held(part, how) : std::make_unique<File>(part, O_RDWR | how);
    const off_t size = lseek(file_->fd, 0, SEEK_END);
    if (size < off_t(spot_.size)) fail(part + " is shorter than it was");
    if (lseek(file_->fd, off_t(spot_.size), SEEK_SET) < 0) fail("find a place in the journal");
  }
  // Moves all up to `end` into the files. Each part begins with a piece that says so.
  void file_away(u64 end) {
    while (spot_.filed < end) {
      Spot s = spot_;
      u64 to = s.filed;
      do {  // Until the part ends, or what there is, or it is enough for once.
        if (!s.left) {
          if (end - to < sizeof(StoredHead)) break;
          const StoredHead h = piece_at(to);
          if (h.what == kPart) {
            if (to != s.filed) break;
            s.part++, s.size = 0;
          }
          s.left = sizeof h + h.size;
        }
        const u64 some = std::min({s.left, end - to, kAtOnce - (to - s.filed)});
        to += some, s.left -= some;
      } while (to < end && to - s.filed < kAtOnce);
      if (to == s.filed) return;
      if (s.part != spot_.part) spot_.part = s.part, spot_.size = 0, open_part(O_CREAT | O_TRUNC);
      stretches(s.filed, to - s.filed, [&](const char* p, u64 n) { write_all(file_->fd, {p, n}, "journal"); });
      s.size += to - s.filed, s.filed = to;
      // Not in one step, so not in the place that counts.
      const u64 other = 1 - head().which;
      head().spot[other] = spot_ = s;
      store(head().which, other);
      store(filed_, s.filed);
    }
  }

  // ---- The other thread.
  u64 filed_ = 0;  // For the trading thread: so far there is room again.
  std::atomic<bool> over_{false}, failed_{false};
  std::exception_ptr why_;
  std::mutex m_;
  std::deque<std::pair<u64, std::string>> old_;  // Files that go once all before that byte is filed.
  std::thread thread_;

  void run(Bin& bin) try {
    for (bool last = false; !last;) {
      last = over_;  // Asked first, so that nothing stays behind.
      file_away(load(head().end));
      for (;;) {
        std::unique_lock l(m_);
        if (old_.empty() || old_.front().first > spot_.filed) break;
        const std::string path = std::move(old_.front().second);
        old_.pop_front();
        l.unlock();
        bin.take(path);
      }
      // It looks by itself, because to wake it would cost the trading thread more than all the rest here.
      if (!last) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  } catch (...) {
    why_ = std::current_exception();
    failed_ = true;
  }
  // Nothing may be promised any more once the journal cannot be written, so the program ends.
  void look() const {
    if (failed_) std::rethrow_exception(why_);
  }

  explicit Tail(const std::string& path) : path_(path), map_(map_log(name(path), true)), room_(map_.size() - kFront), holds_(false) {
    if (map_.size() <= kFront || head().magic != kMagic || head().which > 1) fail(name(path) + " is not the end of a journal");
    spot_ = head().spot[head().which];
  }

  // From here on it counts from where the last one ended. That is said in one step, so a kill leaves either the one before,
  // which is finished, or this one, which has nothing yet.
  bool use_again(u64 part, u64 size) {
    std::filesystem::remove(name(path_) + ".new");  // Of a start that was killed.
    std::error_code none;
    if (std::filesystem::file_size(name(path_), none) != kFront + room_ || none) return false;
    map_ = map_log(name(path_), true);
    if (head().magic != kMagic || head().which > 1) return false;
    spot_ = {head().end, part, size, 0};
    filed_ = spot_.filed;
    const u64 other = 1 - head().which;
    head().spot[other] = spot_;
    store(head().which, other);
    // So that each page is there before trading begins. Only looked at, or all of it would go to the disk again.
    for (size_t at = 0; at < map_.size(); at += kFront) (void)*static_cast<const volatile char*>(map_.data() + at);
    return true;
  }
  void make(u64 part, u64 size) {
    remove(path_);  // Its room may be needed.
    spot_ = {0, part, size, 0};
    const std::string unnamed = name(path_) + ".new";
    {
      const File f(unnamed, O_RDWR | O_CREAT | O_TRUNC);
      reserve(f.fd, 0, kFront + room_);
      map_ = Map(dup(f.fd), kFront + room_, true);
    }
    memset(map_.data(), 0, map_.size());  // So that each page is there before trading begins.
    head().magic = kMagic, head().spot[0] = spot_;
    // Not forced: nothing here counts after a power cut.
    if (rename(unnamed.c_str(), name(path_).c_str())) fail("rename " + unnamed);
  }

 public:
  // Does what a program that was killed did not get to. After this the journal has all of it, and of the tail nothing is needed any more.
  static void finish(const std::string& path) {
    if (!std::filesystem::exists(name(path))) return;
    Tail t(path);
    const u64 end = t.head().end;
    if (t.spot_.filed == end) return;
    t.open_part(0);
    try {
      t.file_away(end);
    } catch (const std::exception& e) {
      throw std::runtime_error(std::string(e.what()) + ". The newest " + std::to_string(end - t.spot_.filed) + " bytes of the journal are only in " + name(path) + ". The disk needs room for them in " + journal_path(path, t.spot_.part) + " too. They stay until a start gets them there");
    }
  }
  // Did nothing of it ever get into the files? Then a journal without a byte lacks nothing: all of it is still here.
  static bool has_all(const std::string& path) {
    if (!std::filesystem::exists(name(path))) return false;
    const Tail t(path);
    return t.spot_.part == 1 && !t.spot_.size;
  }
  // Was there one? What a start left that was killed before it had given the name goes too.
  static bool remove(const std::string& path) { return std::filesystem::remove(name(path) + ".new"), std::filesystem::remove(name(path)); }

  // For a journal whose last part has that number and size, and is this file. A tail that is there is finished, and serves
  // again if it is as large as it should be: to make 128 MB took 0.1 seconds and at worst 2.6, each time that a machine
  // began again with a snapshot, and meanwhile the other one went on trading and forgot what came after that snapshot.
  Tail(const std::string& path, u64 bytes, u64 part, u64 size, std::unique_ptr<File> file, Bin& bin) : path_(path), room_(std::max<u64>(bytes, 1 << 16)), file_(std::move(file)), holds_(true) {
    if (!use_again(part, size)) make(part, size);
    thread_ = std::thread([this, &bin] { run(bin); });
  }
  Tail(const Tail&) = delete;
  ~Tail() {
    over_ = true;
    if (thread_.joinable()) thread_.join();
  }
  // After this the bytes survive the death of this program.
  void add(std::string_view text) {
    look();
    for (u64 end = head().end; !text.empty();) {
      const u64 some = std::min<u64>(text.size(), room_ - (end - load(filed_)));
      if (!some) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1)), look();
        continue;
      }
      stretches(end, some, [&](char* p, u64 n) { memcpy(p, text.data(), n), text.remove_prefix(n); });
      store(head().end, end += some);
    }
  }
  // Deletes a file, but not before all that was added so far is in the files. Until then a start could need it.
  void take(const std::string& path) {
    const std::lock_guard l(m_);
    old_.push_back({head().end, path});
  }
};
}  // namespace flux::pair
