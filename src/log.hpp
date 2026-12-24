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
//
// The header has a CRC of its own, because a reader uses the time, length and
// number of every record, even one whose payload it does not check.
#pragma once
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <deque>
#include <vector>

#include "disk.hpp"

namespace flux {
enum Kind : u8 { Frame = 1, Snapshot, Open, Close, Tick, End };
inline constexpr u16 kAll = 0xffff;  // Open and Close may apply to every stream.
inline constexpr u32 kMaxPayload = 64u << 20;
inline constexpr u64 kNextFile = ~u64(0);
inline constexpr u32 kSeed = 0x58554C46;  // Payload CRCs start here, so even an empty one is not zero.

struct Rec {
  u32 len, crc;  // The payload's length and CRC.
  u64 seq;     // Position in this log, from 1, with no holes.
  i64 t;       // When the recorder received it.
  i64 sent;    // When the sender meant to send it (fake exchange only). In a mark: which start of the machine.
  u64 src;     // The fake exchange's own number for this market's message.
  u16 stream;  // venue * 12 + asset
  Kind kind;
  u8 fmt;  // Which exchange's format the payload uses.
  u32 head;  // CRC of the 44 bytes above.
};
static_assert(sizeof(Rec) == 48);
inline size_t record_size(u32 len) { return sizeof(Rec) + ((size_t(len) + 7) & ~size_t(7)); }
inline u32 head_crc(const Rec& r) { return crc32(&r, offsetof(Rec, head)); }
inline std::string log_path(const std::string& dir, char name, u64 index) {
  char b[32];
  snprintf(b, sizeof b, "/%c-%08llu.log", name, (unsigned long long)index);
  return dir + b;
}
// The numbers of the files a log has, in order.
inline std::vector<u64> log_files(const std::string& dir, char name) {
  std::vector<u64> all;
  for (auto& e : std::filesystem::directory_iterator(dir)) {
    auto f = e.path().filename().string();
    if (f.size() == 14 && f[0] == name && f[1] == '-' && f.ends_with(".log")) all.push_back(std::stoull(f.substr(2, 8)));
  }
  std::sort(all.begin(), all.end());
  return all;
}
// A log file for reading, or nothing if it is not there yet.
inline Map map_log(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return {};
  struct stat s;
  if (fstat(fd, &s) || s.st_size < 8) return close(fd), Map();
  return Map(fd, size_t(s.st_size), false);
}
// Reads a header, if a whole and undamaged one is there.
inline bool good_head(const Map& m, size_t at, Rec& r) {
  if (at + sizeof r > m.size()) return false;
  memcpy(&r, m.data() + at, sizeof r);
  return head_crc(r) == r.head && r.len <= kMaxPayload;
}
// Is there a finished record anywhere from here on? A writer that was killed
// never leaves one after an empty place. A power cut can: pages reach the disk in
// any order, and one that never did reads as zeros, just like the end of the log.
inline bool more_after(const Map& m, size_t at, u64 seq) {
  Rec r;
  for (; at + sizeof r <= m.size(); at += 8)
    if (m.word(at) && good_head(m, at, r) && r.seq > seq) return true;
  return false;
}

// How far a reader has got: the last record it read, and that record's header
// CRC as proof of which one it was. A log is only ever added to, or cut, so if
// that record is still there then so is everything before it.
struct Place {
  u64 file = 1, offset = 0;
  u64 seq = 0;  // Zero means nothing was read yet.
  u64 head = 0;
};

class LogReader {
 public:
  LogReader(std::string dir, char name, Place from = {}) : dir_(std::move(dir)), name_(name), last_(from) {}
  u64 seq() const { return last_.seq; }
  const Place& place() const { return last_; }

  // The next record, or false if there is nothing finished yet. The payload
  // points into the log and stays valid until the next call. `mine` has one bit
  // per asset. A payload for any other asset is stepped over unchecked, and
  // comes back as null so that nobody can use it. The header is always checked.
  bool next(Rec& r, const char*& payload, u32 mine = ~0u) {
    if (!map_ && !resume()) return false;
    u64 w;
    while ((w = fits(at_ + 8) ? map_.word(at_) : kNextFile) == kNextFile)
      if (!change_file()) return false;
    if (!w) return wait(), false;
    bool good = fits(at_ + sizeof r) && good_head(map_, at_, r) && fits(at_ + record_size(r.len));
    bool ours = r.stream >= kStreams || (mine >> (r.stream % kAssets) & 1);
    payload = good && ours ? map_.data() + at_ + sizeof r : nullptr;
    if (payload) good = crc32(payload, r.len, kSeed) == r.crc;
    if (!good) return damaged(), next(r, payload, mine);
    if (r.seq != last_.seq + 1) wrong("numbers are not continuous");
    last_ = {index_, at_, r.seq, r.head};
    at_ += record_size(r.len);
    return true;
  }
  // Goes to the record after the last one read. False if there is no log yet.
  bool resume() {
    Map m = map_log(log_path(dir_, name_, last_.file));
    if (!m) missing(last_.file);
    if (!m && !last_.seq) return false;
    Rec r{};
    if (last_.seq && (!m || !good_head(m, last_.offset, r) || r.head != last_.head)) wrong("was cut or replaced. The last record read is gone");
    map_ = std::move(m);
    index_ = last_.file;
    at_ = last_.seq ? last_.offset + record_size(r.len) : 0;
    return true;
  }
  // Is the end of the log really the end? Too slow to ask while following it.
  void check_end() const {
    if (map_ && more_after(map_, at_, seq()) && !map_.word(at_)) wrong("finished records follow an empty place");
  }

 private:
  [[noreturn]] void wrong(const std::string& what) const {
    throw std::runtime_error(std::string("log ") + name_ + ": " + what + " (record " + std::to_string(seq()) + ")");
  }
  // Only finished records are ever visible, so a bad one is never "still on
  // its way". Stop rather than step over it, unless the log was repaired since.
  void damaged() {
    if (!replaced()) wrong("damaged after here");
    resume();
  }
  // Files are made in order, so if a later one is there this one was lost.
  void missing(u64 index) const {
    auto all = log_files(dir_, name_);
    if (!all.empty() && all.back() > index && !std::binary_search(all.begin(), all.end(), index))
      wrong("file " + std::to_string(index) + " is missing, but later ones exist");
  }
  // A file can grow after we mapped it. If the end looks too near, look again.
  bool fits(size_t end) {
    if (end > map_.size())
      if (Map m = map_log(log_path(dir_, name_, index_)); m && inode(m) == inode(map_)) map_ = std::move(m);
    return end <= map_.size();
  }
  static ino_t inode(const Map& m) {
    struct stat s;
    return m && !fstat(m.fd(), &s) ? s.st_ino : 0;
  }
  ino_t inode(u64 index) const {
    struct stat s;
    return stat(log_path(dir_, name_, index).c_str(), &s) ? 0 : s.st_ino;
  }
  // Repairing a log puts a new file in the place of the damaged one. A reader
  // of the old one must prove that what it has read is still in the new one.
  bool replaced() const { return inode(index_) && inode(index_) != inode(map_); }

  // Nothing is finished here, which nearly always means "not yet".
  void wait() {
    // Changing file means mapping one and unmapping another, about 150 us. With
    // nothing to read there is time to do both now, before anyone is waiting.
    if (old_) closing_ = aside([old = std::move(old_)] {});
    if (!ahead_ && tried_ != seq()) tried_ = seq(), ahead_ = map_log(log_path(dir_, name_, index_ + 1));
    // A writer closes a file before it uses the next one. If the next one is in
    // use and this place is still empty, a page was lost here.
    if (ahead_ && ahead_.word(0) && !map_.word(at_)) damaged();
    if (i64 now = now_ns(); now - looked_ > 100'000'000) {
      looked_ = now;
      if (replaced()) map_ = Map(), ahead_ = Map();
    }
  }
  bool change_file() {
    if (replaced()) return resume();
    Map m = inode(ahead_) == inode(index_ + 1) ? std::move(ahead_) : map_log(log_path(dir_, name_, index_ + 1));
    ahead_ = Map();
    if (!m) return missing(index_ + 1), false;
    old_ = std::exchange(map_, std::move(m));
    index_++, at_ = 0, tried_ = ~u64(0);
    return true;
  }
  std::string dir_;
  char name_;
  Place last_;
  u64 index_ = 1, at_ = 0, tried_ = ~u64(0);
  i64 looked_ = 0;
  Map map_, ahead_, old_;
  std::future<void> closing_;
};

class LogWriter {
 public:
  LogWriter(std::string dir, char name, u64 file_bytes)
      : dir_(std::move(dir)), name_(name), bytes_(file_bytes & ~u64(7)), lock_(dir_, {name}, "another recorder owns this log") {
    recover();
    tidy();
  }
  u64 seq() const { return seq_; }
  const std::string& damage() const { return damage_; }  // Where a damaged file was kept, if one was.

  void add(Rec r, const char* payload) {
    size_t size = record_size(r.len);
    if (at_ + size > map_.size()) roll(size);
    r.seq = ++seq_;
    r.crc = crc32(payload, r.len, kSeed);
    r.head = head_crc(r);
    u64 word;
    memcpy(&word, &r, 8);
    char* p = map_.data() + at_;
    memcpy(p + 8, reinterpret_cast<const char*>(&r) + 8, sizeof r - 8);
    if (r.len) memcpy(p + sizeof r, payload, r.len);
    map_.commit(at_, word);
    at_ += size;
  }
  // Starts the slow work on other threads: saving the file just finished, and
  // making the next ones. Call it often. Errors are printed at once, and tried
  // again a second later: there are three files' worth of time to make room.
  void tidy() {
    std::erase_if(retiring_, [&](auto& f) { return ready(f) && (finish(f), true); });
    if (old_) retiring_.push_back(aside([old = std::move(old_)] { sync_disk(old.fd()); }));
    if (making_.valid() && ready(making_)) take_made();
    if (!making_.valid() && made_.size() < kAhead && now_ns() > retry_)
      making_ = aside([path = log_path(dir_, name_, index_ + 1 + made_.size()), bytes = bytes_] { return prepare(path, bytes); });
  }
  // Forces what is written so far onto the disk, on another thread. A page
  // being saved cannot be written to, so the page in use is left for next time:
  // saving it would freeze the live path for about a millisecond. `all` saves it
  // too, and waits. So does a log too quiet to have finished a page since.
  void sync(bool all = false) {
    if (all) tidy();  // A file just finished may still be waiting its turn.
    if (syncing_.valid() && !all && !ready(syncing_)) return;
    if (syncing_.valid() && !finish(syncing_)) synced_ = 0;  // Try the whole file again.
    size_t from = synced_, page = size_t(getpagesize()), end = at_ / page * page;
    if (all || end == from) end = at_;
    if (end != from) {
      synced_ = end / page * page;
      syncing_ = aside([fd = dup(map_.fd()), lock = lock_.fd(), size = map_.size(), from, end] {
        Map map(fd, size, false);  // Its own, because the live one may be closed meanwhile.
        if (msync(map.data() + from, end - from, MS_SYNC)) fail("sync log");
        sync_disk(lock);  // Empties the drive's cache through a file nobody writes. Through ours it would freeze the page in use.
      });
    }
    if (!all) return;
    if (syncing_.valid()) finish(syncing_);
    for (auto& f : retiring_) finish(f);
    retiring_.clear();
  }

 private:
  // One new file usually takes 2 ms to prepare, but 180 ms has been seen when
  // the disk is busy. Having several ready means the live path never waits.
  static constexpr size_t kAhead = 3;
  template <class T>
  static bool ready(const std::future<T>& f) {
    return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  }
  bool finish(std::future<void>& f) {
    try {
      return f.get(), true;
    } catch (const std::exception& e) {
      return complain(e.what()), false;
    }
  }
  void complain(const std::string& what) {
    if (what != said_) fprintf(stderr, "log %c: %s. Will keep trying\n", name_, what.c_str());
    said_ = what;
  }
  void take_made() {
    try {
      made_.push_back(making_.get());
      if (!said_.empty()) fprintf(stderr, "log %c: made the next file at last\n", name_);
      said_.clear();
    } catch (const std::exception& e) {
      complain(e.what());
      retry_ = now_ns() + 1'000'000'000;
    }
  }

  // Creates a file with its space really reserved and its pages in memory, so
  // neither a full disk nor a slow one can surprise the live path later.
  static Map prepare(const std::string& path, u64 bytes) {
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    struct stat s;
    if (fd < 0 || fstat(fd, &s)) fail("create log");
    bytes = std::max(bytes, u64(s.st_size) & ~u64(7));
    try {
      reserve(fd, u64(s.st_size), bytes);
    } catch (...) {
      close(fd);
      throw;
    }
    Map m(fd, bytes, true);
    for (size_t at = 0; at < bytes; at += 4096) {
      auto p = reinterpret_cast<u64*>(m.data() + at);
      __atomic_fetch_or(p, 0, __ATOMIC_RELAXED);  // Touch the page for writing without changing it.
    }
    return m;
  }
  // Gets the next file before it closes this one, so a failure changes nothing.
  void roll(size_t need) {
    if (at_) {
      if (made_.empty() && making_.valid()) take_made();
      Map next;
      if (made_.empty())
        next = prepare(log_path(dir_, name_, index_ + 1), bytes_);  // Old errors do not matter. Can it be done now?
      else
        next = std::move(made_.front()), made_.pop_front();
      if (at_ + 8 <= map_.size()) map_.commit(at_, kNextFile);
      index_++;
      // Old files reach the disk in their own time. Never wait for one here: a
      // slow disk would hold up the feed.
      if (old_) tidy();
      old_ = std::exchange(map_, std::move(next));
      at_ = synced_ = 0;
    }
    if (need > map_.size()) map_ = prepare(log_path(dir_, name_, index_), need);  // One huge message. Rare.
  }
  // Finds the end of the log by reading its last two files in use. A killed
  // recorder leaves an unfinished record, which is wiped. Anything else wrong
  // means something worse, such as a power cut. Then the log is cut there, and
  // says so. Older files were on the disk long ago. Readers check those.
  void recover() {
    auto files = log_files(dir_, name_);
    const u64 oldest = files.empty() ? 1 : files.front();
    u64 newest = files.empty() ? 1 : files.back();
    while (newest > oldest && !more_after(map_log(log_path(dir_, name_, newest)), 0, 0)) newest--;
    index_ = newest > oldest && std::binary_search(files.begin(), files.end(), newest - 1) ? newest - 1 : newest;
    bool known = index_ == 1, good = true;  // Do we know which number comes next?
    for (u64 w = kNextFile; good && w == kNextFile;) {
      auto path = log_path(dir_, name_, index_);
      map_ = prepare(path, index_ <= newest && std::filesystem::exists(path) && std::filesystem::file_size(path) ? 0 : bytes_);
      at_ = 0;
      while (good && (w = at_ + 8 <= map_.size() ? map_.word(at_) : kNextFile) && w != kNextFile) {
        Rec r;
        good = good_head(map_, at_, r) && at_ + record_size(r.len) <= map_.size() && (!known || r.seq == seq_ + 1) &&
               crc32(map_.data() + at_ + sizeof r, r.len, kSeed) == r.crc;
        if (good) seq_ = r.seq, at_ += record_size(r.len), known = true;
      }
      if (!w) good = index_ >= newest && !more_after(map_, at_, seq_);  // An empty place, then finished records.
      if (good && w == kNextFile) old_ = std::move(map_), index_++;  // It may not be on the disk yet. tidy() sees to it.
    }
    // Guessing the number could use one twice. Someone has to look.
    if (!known) throw std::runtime_error("log file " + log_path(dir_, name_, index_) + " is damaged from its first byte");
    if (!good) cut();
    memset(map_.data() + at_, 0, map_.size() - at_);
  }
  // Nothing is thrown away: the damaged file and all after it are renamed. What
  // was good goes on in a new file, which is how a reader of the old one can tell.
  void cut() {
    auto path = log_path(dir_, name_, index_);
    damage_ = path + ".damaged";
    for (auto files = log_files(dir_, name_); files.back() > index_; files.pop_back())
      std::filesystem::rename(log_path(dir_, name_, files.back()), log_path(dir_, name_, files.back()) + ".damaged");
    std::filesystem::remove(damage_);
    std::filesystem::create_hard_link(path, damage_);
    Map repaired = prepare(path + ".new", map_.size());
    memcpy(repaired.data(), map_.data(), at_);
    sync_disk(repaired.fd());
    std::filesystem::rename(path + ".new", path);
    map_ = std::move(repaired);
  }
  std::string dir_, damage_, said_;
  char name_;
  u64 bytes_, index_ = 1, at_ = 0, seq_ = 0;
  size_t synced_ = 0;  // Every page before this one has been sent to the disk.
  i64 retry_ = 0;
  Lock lock_;
  Map map_, old_;
  std::deque<Map> made_;     // The next files, ready to use.
  std::future<Map> making_;  // One more, on its way.
  std::vector<std::future<void>> retiring_;
  std::future<void> syncing_;
};
}  // namespace flux
