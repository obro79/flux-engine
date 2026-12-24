// What one node of a pair keeps on disk, in two files.
//
//   journal  The node's own memory: every record, vote and note, synced before it
//            says anything about them.
//   R        A numbered log like a recorder's. It gets a record only once that is
//            final. Both copies write it, so anything that can read a recorder's
//            log can follow the pair on either machine. It is not synced, because
//            it can always be made again from the journal.
#pragma once
#include "log.hpp"
#include "pair.hpp"

namespace flux::pair {
// This node's own memory: one file, only ever added to.
class Journal {
 public:
  Journal(const std::string& path, bool blank_ok, bool disk) : disk_(disk) {
    fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd_ < 0 || flock(fd_, LOCK_EX | LOCK_NB)) fail("open " + path);
    char chunk[1 << 16];
    for (ssize_t n; (n = read(fd_, chunk, sizeof chunk)) != 0;) {
      if (n < 0) fail("read " + path);
      stored.append(chunk, size_t(n));
    }
    errno = 0;
    if (damaged(stored)) fail(path + " is damaged at byte " + std::to_string(whole(stored)) + ", in a part that was safely stored before");
    if (size_t good = whole(stored); good < stored.size()) {
      fprintf(stderr, "pair: cut a bad end of %zu bytes. Either the disk had not confirmed them yet, or what it stored last was damaged since\n", stored.size() - good);
      stored.resize(good);
      if (ftruncate(fd_, off_t(good)) || lseek(fd_, 0, SEEK_END) < 0) fail("cut " + path);
    }
    // Losing this file means forgetting votes and records. Starting blank by
    // accident could hand the lead to a machine that knows nothing.
    if (stored.empty() && !blank_ok) fail(path + " is missing or empty. Use --new yes for a new pair, --rejoin yes for a replaced disk");
    if (!stored.empty() && blank_ok) fail(path + " already holds a log. Leave out --new and --rejoin");
    if (stored.empty()) {  // Make the new file's name survive a power cut too.
      int dir = ::open(std::filesystem::path(path).parent_path().c_str(), O_RDONLY | O_CLOEXEC);
      if (dir < 0 || fsync(dir)) fail("sync directory");
      close(dir);
    }
  }
  std::string stored;
  void add(std::string_view r) { waiting_ += r; }
  // After this the bytes survive the death of this program.
  void write_out() {
    for (size_t at = 0; at < waiting_.size();) {
      ssize_t n = write(fd_, waiting_.data() + at, waiting_.size() - at);
      if (n < 0 && errno != EINTR) fail("write journal");
      at += size_t(std::max<ssize_t>(n, 0));
    }
    waiting_.clear();
  }
  // After this they survive a power cut. If it fails nothing may be promised, so the program ends.
  void flush() {
    write_out();
    if (!disk_) return;
#if defined(__APPLE__)
    if (fcntl(fd_, F_FULLFSYNC)) fail("sync journal");  // Plain fsync stops at the drive's own cache.
#else
    if (fdatasync(fd_)) fail("sync journal");
#endif
  }

 private:
  bool disk_;
  int fd_;
  std::string waiting_;
};

// Record `seq` as it stands in R: what the client sent, under the pair's own number.
inline Rec in_released_log(const Pair& node, u64 seq) {
  const std::string& data = node.entry(seq).data;
  Rec r;
  memcpy(&r, data.data(), sizeof r);
  r.seq = seq;
  r.crc = crc32(data.data() + sizeof r, r.len, kSeed);
  r.head = head_crc(r);
  return r;
}
inline void add_released(LogWriter& log, const Pair& node) {
  const u64 seq = log.seq() + 1;
  log.add(in_released_log(node, seq), node.entry(seq).data.data() + sizeof(Rec));
}
inline bool in_journal(const Pair& node, const Rec& r) {
  Rec want{};
  if (r.seq && r.seq <= node.last()) want = in_released_log(node, r.seq);
  return !memcmp(&want, &r, sizeof r);
}
// Compares R with the journal, record by record. Says what is wrong, if anything.
inline std::string check_released_log(const std::string& dir, const Pair& node) {
  LogReader reader(dir, 'R');
  Rec r;
  try {
    for (const char* payload; reader.next(r, payload);)
      if (!in_journal(node, r)) return "record " + std::to_string(r.seq) + " is not the one in the journal";
    reader.check_end();
  } catch (const std::exception& e) {
    return e.what();
  }
  for (u64 file : log_files(dir, 'R'))
    if (Map m = map_log(log_path(dir, 'R', file)); m && m.word(0) && file > reader.place().file) return "a hole after record " + std::to_string(reader.seq());
  return "";
}
// The newest record anywhere in R that the journal has too. It was released, so
// everything before it was as well.
inline u64 newest_released(const std::string& dir, const Pair& node) {
  u64 newest = 0;
  for (u64 file : log_files(dir, 'R')) {
    Map m = map_log(log_path(dir, 'R', file));
    Rec r;
    for (size_t at = 0; at + sizeof r <= m.size();) {
      bool good = m.word(at) && good_head(m, at, r) && in_journal(node, r);
      if (good) newest = std::max(newest, r.seq);
      at += good ? record_size(r.len) : 8;
    }
  }
  return newest;
}
// R must hold the journal's records and no others. Damage, files left by an older
// pair and a replaced disk all show as a difference, and then R is written again.
// Not in the old files, because somebody may be reading them. New ones are made
// in a folder of their own, and each takes the place of an old one in one step.
// The same records land in the same places, so LogReader finds its last one again
// in the new file and goes on. If it cannot, it stops and says so.
inline void mend_released_log(const std::string& dir, const Pair& node, u64 file_bytes) {
  const std::string wrong = check_released_log(dir, node), made = dir + "/R.new";
  if (wrong.empty()) return;
  std::filesystem::remove_all(made);  // From a start that was killed here.
  {
    LogWriter log(made, 'R', file_bytes);
    for (u64 end = newest_released(dir, node); log.seq() < end;) add_released(log, node);
  }
  std::string old;  // The old files are kept. An older pair's R may be the only copy left.
  for (int n = 1; old.empty() || std::filesystem::exists(old); n++) old = dir + "/R.old-" + std::to_string(n);
  std::filesystem::create_directory(old);
  for (u64 file : log_files(dir, 'R')) std::filesystem::create_hard_link(log_path(dir, 'R', file), log_path(old, 'R', file));
  for (u64 file : log_files(made, 'R')) std::filesystem::rename(log_path(made, 'R', file), log_path(dir, 'R', file));
  for (u64 file : log_files(old, 'R'))
    if (std::filesystem::equivalent(log_path(old, 'R', file), log_path(dir, 'R', file))) std::filesystem::remove(log_path(dir, 'R', file));
  std::filesystem::remove_all(made);
  fprintf(stderr, "pair: the released log R was wrong: %s. Wrote it again from the journal. The old files are in %s\n", wrong.c_str(), old.c_str());
}
}  // namespace flux::pair
