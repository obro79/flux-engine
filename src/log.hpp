// The numbered log. A recorder appends records; any number of readers follow.
//
// Each file is made ahead of time and mapped into memory. Writing is a copy into
// that memory, so the live path makes no file calls. The operating system owns
// the pages, so they survive the death of any program. Surviving a power cut
// also needs an occasional sync.
//
// A new file is written full of zeros and forced onto the disk before it gets its
// name. So a file is in use exactly when it is not all zeros, and a page lost in a
// power cut reads as zeros, never as something that was deleted.
//
// A record is a 48-byte header, the payload, and padding to 8 bytes. Its first
// eight bytes (length and CRC) are written last, in one step. Zero there means
// "not finished yet". All ones means "carry on in the next file". There is always
// room for that mark, and the next file is there before it is written.
//
// Damage is never stepped over: a wrong CRC, a number that is not the next one, or
// a finished record or a used file beyond an empty place.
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
    const auto file = "/" + e.path().filename().string();
    unsigned long long index = 0;
    sscanf(file.c_str(), "/%*c-%llu", &index);
    if (file == log_path("", name, index)) all.push_back(index);
  }
  std::sort(all.begin(), all.end());
  return all;
}
// A free name to keep a damaged file under, or the one it already has.
inline std::string damaged_name(const std::string& path) {
  std::string name = path + ".damaged";
  for (int n = 2; std::filesystem::exists(name) && !std::filesystem::equivalent(name, path); n++) name = path + ".damaged-" + std::to_string(n);
  return name;
}
// A log file, or nothing if it is missing, empty or cannot be opened. Those three
// always mean the same, because a file never has a name before it is whole.
inline Map map_log(const std::string& path, bool write = false) {
  int fd = ::open(path.c_str(), (write ? O_RDWR : O_RDONLY) | O_CLOEXEC);
  if (fd < 0) return {};
  struct stat s;
  if (fstat(fd, &s) || s.st_size < 8) return close(fd), Map();
  return Map(fd, size_t(s.st_size), write);
}
// Reads a header, if it is undamaged and the whole record fits in the file.
inline bool good_head(const Map& m, size_t at, Rec& r) {
  if (m.size() < sizeof r || at > m.size() - sizeof r) return false;  // `at + sizeof r` could wrap: a checkpoint names the place.
  memcpy(&r, m.data() + at, sizeof r);
  return head_crc(r) == r.head && r.len <= kMaxPayload && at + record_size(r.len) <= m.size();
}
// A file made ahead, which nothing was written to yet, is all zeros.
inline bool blank(const Map& m) { return !m.word(0) && !memcmp(m.data(), m.data() + 8, m.size() - 8); }
// The last file in use, or zero if there are no files. One that cannot be read, or
// is missing before a later one, is in use.
inline u64 last_in_use(const std::string& dir, char name) {
  const auto files = log_files(dir, name);
  if (files.empty()) return 0;
  for (u64 file = files.back();; file--) {
    const Map m = map_log(log_path(dir, name, file));
    if (file == files.front() || !m || !blank(m)) return file;
  }
}
// Removes the files made ahead, as each start of a LogWriter does, for who is about to keep the log as it is (safe.cpp).
// One stays: the last file in use may say that it goes on there. The last goes first, so a kill leaves no gap.
inline void drop_spares(const std::string& dir, char name) {
  const Lock reading(dir, "", "", LOCK_SH);  // Prune may not delete any meanwhile.
  const auto files = log_files(dir, name);
  // A power cut may leave a file without any bytes, because nothing forced it yet. That counts as damaged, but nothing is
  // lost with it either. One that cannot be read stays, and all before it.
  const auto nothing_in = [&](u64 file) {
    const std::string path = log_path(dir, name, file);
    const Map m = map_log(path);
    return m ? blank(m) : !std::filesystem::file_size(path);
  };
  size_t used = files.size();
  while (used > 1 && nothing_in(files[used - 1])) used--;
  for (size_t i = files.size(); i-- > 0 && used && files[i] > files[used - 1] + 1;) std::filesystem::remove(log_path(dir, name, files[i]));
}
// Is there a finished record anywhere after this empty place? A writer that was
// killed never leaves one, unless a message is itself a piece of a log. A power
// cut can: pages reach the disk in any order, and one that never did reads as
// zeros, just like the end of the log. If the place was filled while this looked,
// the log is only growing.
inline bool more_after(const Map& m, size_t empty, u64 next) {
  Rec r;
  for (size_t at = empty; at + sizeof r <= m.size(); at += 8)
    if (m.word(at) && good_head(m, at, r) && r.seq >= next) return !m.word(empty);
  return false;
}

// Reads one file from its first record on: to its end, to the mark that says go
// on in the next one, or to the first thing wrong with it. `next` is the number
// the next record must have. Zero means not known yet, so any will do.
enum class Stop { End, NextFile, Damage };
template <class F = void (*)(const Rec&, size_t)>
Stop walk(const Map& m, size_t& at, u64& next, F each = [](const Rec&, size_t) {}) {
  for (Rec r;; next = r.seq + 1, at += record_size(r.len)) {
    const u64 w = m.word(at);
    if (w == kNextFile) return Stop::NextFile;
    if (!w) return more_after(m, at, next) ? Stop::Damage : Stop::End;
    if (!good_head(m, at, r) || (next && r.seq != next)) return Stop::Damage;
    next = r.seq;
    if (crc32(m.data() + at + sizeof r, r.len, kSeed) != r.crc) return Stop::Damage;
    each(r, at);
  }
}

// How far a reader has got: the last record it read, and that record's header
// CRC as proof of which one it was. A log is only ever added to, or cut, so if
// that record is still there then so is everything before it.
struct Place {
  u64 file = 1, offset = 0;
  u64 seq = 0;  // Zero means nothing was read yet.
  u64 head = 0;
  bool operator==(const Place&) const = default;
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
    while ((w = map_.word(at_)) == kNextFile) next_file();
    if (!w) return wait(), false;
    bool good = good_head(map_, at_, r);
    bool ours = good && (r.stream >= kStreams || (mine >> (r.stream % kAssets) & 1));
    payload = ours ? map_.data() + at_ + sizeof r : nullptr;
    if (payload) good = crc32(payload, r.len, kSeed) == r.crc;
    if (!good) return damaged("damaged after here"), next(r, payload, mine);
    if (r.seq != last_.seq + 1) wrong("numbers are not continuous");
    last_ = {index_, at_, r.seq, r.head};
    at_ += record_size(r.len);
    return true;
  }
  // Goes to the record after the last one read. False if there is no log yet.
  // Only this throws away the files held open, so none is kept from before a repair.
  bool resume() {
    if (!last_.seq && log_files(dir_, name_).empty()) return false;
    Map m = map_log(log_path(dir_, name_, last_.file));
    if (!m) wrong("file " + std::to_string(last_.file) + " is missing or cannot be read");
    Rec r{};
    if (last_.seq && (!good_head(m, last_.offset, r) || r.head != last_.head)) wrong("was cut or replaced. The last record read is gone");
    map_ = std::move(m), ahead_ = Map();
    index_ = last_.file;
    at_ = last_.seq ? last_.offset + record_size(r.len) : 0;
    return true;
  }
  // Is the end of the log really the end? Too slow to ask while following it.
  void check_end() const {
    if (map_ && more_after(map_, at_, seq() + 1)) wrong("finished records follow an empty place");
    // A recorder that starts makes the spare files again, so one that was gone a moment
    // ago may be back. That is why this asks whether something is in it.
    const u64 last = last_in_use(dir_, name_);
    const Map later = map_log(log_path(dir_, name_, last));
    // This place is looked at once more at the very end, because the log may be growing.
    if (map_ && last > index_ && later && !blank(later) && !map_.word(at_)) wrong("a later file is in use");
  }

 private:
  [[noreturn]] void wrong(const std::string& what) const {
    throw std::runtime_error(std::string("log ") + name_ + ": " + what + " (record " + std::to_string(seq()) + ")");
  }
  // Only finished records are ever visible, so a bad one is never "still on
  // its way". Stop rather than step over it, unless the log was repaired since.
  void damaged(const std::string& what) {
    if (!replaced()) wrong(what);
    resume();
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
    if (ahead_ && ahead_.word(0) && !map_.word(at_)) return damaged("damaged after here");
    if (i64 now = now_ns(); now - looked_ > 100'000'000) {
      looked_ = now;
      if (replaced()) resume();
    }
  }
  void next_file() {
    Map m = inode(ahead_) == inode(index_ + 1) ? std::move(ahead_) : map_log(log_path(dir_, name_, index_ + 1));
    ahead_ = Map();
    if (replaced()) return void(resume());  // Asked last, or the next file could belong to another history.
    if (!m) return damaged("file " + std::to_string(index_ + 1) + " is missing or cannot be read");
    old_ = std::exchange(map_, std::move(m));
    index_++, at_ = 0, tried_ = ~u64(0);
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
  // `known` is the last record of a snapshot, if there is one. Nobody reads what is before it.
  // `behind`: about so many bytes may wait for the disk while the program goes on, for one that does not trust this
  // log after a power cut (safe.cpp). 0: when a file begins, all but the one before it are on the disk.
  LogWriter(std::string dir, char name, u64 file_bytes, const Place& known = {}, u64 behind = 0)
      : dir_(std::move(dir)), name_(name), bytes_(file_bytes & ~u64(7)), behind_(behind), lock_(dir_, {name}, "another recorder owns this log") {
    if (behind) ahead_ = size_t(std::clamp<u64>((behind - 1) / std::max<u64>(bytes_, 1) + 2, kAhead, kMostAhead));
    recover(known);
    tidy();
    if (behind) finish_all();  // What the program before left. Now nobody waits for us yet.
    more_from_ = now_ns() + 300'000'000;
  }
  u64 seq() const { return next_ - 1; }
  const std::string& damage() const { return damage_; }  // Where a damaged file was kept, if one was.

  void add(Rec r, const char* payload) {
    size_t size = record_size(r.len);
    if (at_ + size + 8 > map_.size()) roll(size + 8);  // The 8 are for the mark.
    r.seq = next_++;
    r.crc = crc32(payload, r.len, kSeed);
    r.head = head_crc(r);
    u64 word;
    memcpy(&word, &r, 8);
    char* p = map_.data() + at_;
    memcpy(p + 8, reinterpret_cast<const char*>(&r) + 8, sizeof r - 8);
    if (payload) memcpy(p + sizeof r, payload, r.len);  // A mark has none.
    map_.commit(at_, word);
    at_ += size;
  }
  // Starts the slow work on other threads: saving the file just finished, and
  // making the next ones. Call it often. Errors are printed at once. Making a file
  // is tried again a second later: there are at least three files' worth of time for it.
  void tidy() {
    asked_ = true;
    std::erase_if(retiring_, [&](auto& f) { return ready(f) && (finish(f), true); });
    retire();
    if (making_.valid() && ready(making_)) take_made();
    if (!making_.valid() && made_.size() < ahead_ && now_ns() > (made_.size() < kAhead ? retry_ : std::max(retry_, more_from_)))
      making_ = aside([path = path(index_ + 1 + made_.size()), bytes = bytes_] { return make_file(path, bytes); });
  }
  // Forces what is written so far onto the disk, on another thread. A page
  // being saved cannot be written to, so the page in use is left for next time:
  // saving it would freeze the live path for about a millisecond. `all` saves it
  // too, waits, and fails if anything was ever lost. A log too quiet to have
  // finished a page since saves it too.
  void sync(bool all = false) {
    tidy();
    if (syncing_.valid() && !all && !ready(syncing_)) return;
    if (syncing_.valid()) finish(syncing_);
    size_t from = synced_, page = size_t(getpagesize()), end = at_ / page * page;
    if (all || end == from) end = at_;
    if (end != from) {
      synced_ = end / page * page;
      syncing_ = aside([fd = dup(map_.fd()), through = lock_.fd(), size = map_.size(), from, end] {
        Map(fd, size, false).save(from, end, through);  // Its own, because the live one may be closed meanwhile.
      });
    }
    if (!all) return;
    if (syncing_.valid()) finish(syncing_);
    finish_all();
    if (lost_) throw std::runtime_error(std::string("log ") + name_ + " is not all on the disk");
  }

  // The most files that are ready or wait for the disk, each. All of them are open.
  static constexpr size_t kMostAhead = 33;

 private:
  // Making a 64 MB file takes about 50 ms, or more when the disk is busy. Having
  // several ready means the live path never waits for one. With `behind` there are enough for
  // that many bytes, and one more because the file in use may be nearly full. But small files
  // would be too many, so with one smaller than a 32nd of `behind` the disk may stand still for less.
  static constexpr size_t kAhead = 3;
  std::string path(u64 index) const { return log_path(dir_, name_, index); }
  template <class T>
  static bool ready(const std::future<T>& f) {
    return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  }
  // With `behind` one at a time. There are many after a disk stood still, and all at once
  // would keep it from everybody else.
  void retire() {
    if (old_) full_.push_back(std::move(old_));
    for (; !full_.empty() && (!behind_ || retiring_.empty()); full_.pop_front()) {
      saving_ = full_.front().size();
      retiring_.push_back(aside([old = std::move(full_.front())] { old.save(0, old.size(), old.fd()); }));
    }
  }
  void finish_all() {
    for (; !retiring_.empty(); retire())
      for (auto& f : std::exchange(retiring_, {})) finish(f);
  }
  // Waits until no more bytes than there are in the spare files are still to be saved, or memory would have no limit.
  void finish_some() {
    for (;; retire()) {
      u64 waiting = retiring_.empty() ? 0 : saving_;
      for (auto& f : full_) waiting += f.size();
      if (waiting <= ahead_ * bytes_) return;
      for (auto& f : std::exchange(retiring_, {})) finish(f);
    }
  }
  // Saving is not tried again. After a failure a system may forget what it could
  // not write, and then a second try that says "saved" proves nothing.
  void finish(std::future<void>& f) {
    try {
      f.get();
    } catch (const std::exception& e) {
      complain(e.what(), "Some of this log may not survive a power cut");
      lost_ = true;
    }
  }
  void complain(const std::string& what, const char* so) {
    if (what != said_) fprintf(stderr, "log %c: %s. %s\n", name_, what.c_str(), so);
    said_ = what;
  }
  void take_made() {
    try {
      made_.push_back(making_.get());
      if (retry_) fprintf(stderr, "log %c: made the next file at last\n", name_), said_.clear();
      retry_ = 0;
    } catch (const std::exception& e) {
      complain(e.what(), "Will keep trying");
      retry_ = now_ns() + 1'000'000'000;
    }
  }

  // Goes on in the next file. Gets it before closing this one, so a failure
  // loses no record. Add no more after one, though: a spare file may be missing.
  // An empty file is only left because one huge message does not fit in it. Then it
  // is made again, larger, and so is the next one.
  void roll(size_t need) {
    // Starting a thread takes 30 us or more, so this leaves that to tidy(). A program
    // that has not called it since the last change of file has to wait for it here.
    const bool alone = !std::exchange(asked_, false);
    if (alone) tidy();
    const u64 next = at_ ? index_ + 1 : index_;
    Map m;
    if (at_ && made_.empty() && making_.valid()) take_made();
    if (at_ && !made_.empty()) m = std::move(made_.front()), made_.pop_front();
    if (m.size() < need) m = make_file(path(next), std::max<u64>(bytes_, need));  // Old errors do not matter. Can it be done now?
    behind_ ? finish_some() : finish_all();  // So without `behind`, after a power cut only the last two files can have a hole.
    if (at_) {
      map_.commit(at_, kNextFile);
      old_ = std::move(map_);
    }
    map_ = std::move(m);
    index_ = next, at_ = synced_ = 0;
    if (alone) tidy(), asked_ = false;
  }

  // Finds where to go on after a crash. A killed recorder leaves an unfinished
  // record, which is wiped. Anything else wrong means something worse, such as a
  // power cut. Then the log is cut there, and says so. All after `known` is read, which
  // is what a restart reads too. Without it only the last two files in use are read.
  // Older ones were on the disk long ago, and readers check those.
  void recover(const Place& known) {
    const Lock reading(dir_, "", "", LOCK_SH);  // Prune may not delete them meanwhile.
    const auto files = log_files(dir_, name_);
    if (files.empty()) return void(map_ = make_file(path(1), bytes_));
    const u64 last = last_in_use(dir_, name_);
    u64 from = known.seq ? known.file : last > files.front() ? last - 1 : last;
    // Further back if that one does not say which number it begins with.
    for (Rec r; !known.seq && from > files.front() && !good_head(map_log(path(from)), 0, r);) from--;
    next_ = from == 1;  // Any other file may begin with any number.
    Stop stop = Stop::NextFile;
    for (u64 i = from; stop == Stop::NextFile; i++) {
      Map m = map_log(path(i), true);
      if (!m && map_log(path(i))) fail(path(i) + " can be read but not written");
      if (!m) break;
      retire();
      old_ = std::exchange(map_, std::move(m));  // It may not be on the disk yet. tidy() sees to it.
      index_ = i, at_ = 0;
      if (Rec r; known.seq && i == from && good_head(map_, known.offset, r)) at_ = known.offset, next_ = r.seq;
      stop = walk(map_, at_, next_);
    }
    // Guessing the number could use one twice. Someone has to look.
    if (!map_ || !next_) throw std::runtime_error("log file " + path(from) + " is damaged from its first byte. See flux-tool mend");
    if (at_ + 8 > map_.size()) throw std::runtime_error("log file " + path(index_) + " is an imported recording, with no room to go on. Use another folder");
    if (stop != Stop::End || index_ < last)
      cut();
    else  // The first word is zero already, and readers are looking at it.
      memset(map_.data() + at_ + 8, 0, map_.size() - at_ - 8);
    // Spare files are made again. Files in use after a cut are kept to one side.
    for (auto i = files.rbegin(); i != files.rend() && *i > index_; i++)
      *i > last ? void(std::filesystem::remove(path(*i))) : std::filesystem::rename(path(*i), damaged_name(path(*i)));
  }
  // The damaged file is kept. What was good goes on in a new one, so its readers can tell.
  void cut() {
    damage_ = damaged_name(path(index_));
    if (!std::filesystem::exists(damage_)) std::filesystem::create_hard_link(path(index_), damage_);
    // Said before it is done: killed after that, nobody would ever know.
    fprintf(stderr, "log %c: damaged after record %llu, so it is cut there. The whole file is kept at %s\n", name_, (unsigned long long)next_ - 1, damage_.c_str());
    map_ = make_file(path(index_), map_.size(), {map_.data(), at_});
  }
  std::string dir_, damage_, said_;
  char name_;
  u64 bytes_, behind_, index_ = 1;
  size_t ahead_ = kAhead;  // So many files are made ahead.
  // But only the first three before this. A copy that catches up may have to start many times in a second, and each start
  // makes the spare files again. With 33 small ones it took about ten times as long until it was back.
  i64 more_from_ = 0;
  size_t at_ = 0;
  u64 next_ = 1;       // The number of the next record.
  size_t synced_ = 0;  // Every page before this one has been sent to the disk.
  i64 retry_ = 0;
  bool lost_ = false;   // Did the disk ever refuse to save something?
  bool asked_ = false;  // Has tidy() been called since the last change of file?
  Lock lock_;
  Map map_, old_;
  std::deque<Map> made_;     // The next files, ready to use.
  std::future<Map> making_;  // One more, on its way.
  std::deque<Map> full_;     // Not on the disk yet, and nobody saves them yet.
  std::vector<std::future<void>> retiring_;
  u64 saving_ = 0;  // With `behind`: the bytes of the one in there.
  std::future<void> syncing_;
};
}  // namespace flux
