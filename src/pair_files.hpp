// What one node of a pair keeps on disk.
//
//   journal    The node's own memory: every record, vote and note, synced before it
//              says anything about them. With snapshots it goes on in journal-2,
//              journal-3 and so on, and the old ones are deleted.
//   R          A numbered log like a recorder's. It gets a record only once that is
//              final. Both copies write it, so anything that can read a recorder's
//              log can follow the pair on either machine. It is not synced, because
//              it can always be made again from a snapshot and the journal.
//   snapshots  See Shelf.
#pragma once
#include <atomic>
#include <set>

#include "log.hpp"
#include "pair.hpp"
#include "pair_tail.hpp"

namespace flux::pair {
// The parts of a journal in this folder, oldest first.
inline std::vector<u64> journal_parts(const std::string& path) {
  std::vector<u64> all;
  const std::string name = std::filesystem::path(path).filename().string() + "-";
  if (std::filesystem::exists(path)) all.push_back(1);
  for (auto& e : std::filesystem::directory_iterator(std::filesystem::path(path).parent_path())) {
    const std::string f = e.path().filename().string();
    if (f.starts_with(name) && f.find_first_not_of("0123456789", name.size()) == f.npos && f.size() > name.size()) all.push_back(std::stoull(f.substr(name.size())));
  }
  std::sort(all.begin(), all.end());
  return all;
}

// This node's own memory: only ever added to, except that whole old parts of it go.
class Journal {
 public:
  // `tail`: so many bytes may wait for the disk while the program goes on (pair_tail.hpp). 0: none.
  Journal(const std::string& path, bool blank_ok, bool disk, u64 tail = 0) : lock_(lock_of(path)), path_(path), disk_(disk), bin_(path + "-gone-") {
    if (disk) tail = 0;
    u64 bytes = 0;
    for (u64 n : journal_parts(path)) parts_.push_back(n), bytes += std::filesystem::file_size(journal_path(path, n));
    // Losing this file means forgetting votes and records. Starting blank by
    // accident could hand the lead to a machine that knows nothing.
    auto missing = [&] { errno = 0, fail(path + " is missing or empty. Use --new yes for a new pair, --rejoin yes for a replaced disk"); };
    // Its tail alone is no journal, unless the program was killed before anything got from there into the files.
    const bool lost = !bytes && (parts_.empty() || !Tail::has_all(path));
    if (lost && !blank_ok) missing();  // Before a file is made, so that the next start finds the same.
    if (parts_.empty()) parts_.push_back(1);
    open(parts_.back(), 0);  // An older program has only the newest part.
    if (!lost) Tail::finish(path);
    else if (Tail::remove(path)) fprintf(stderr, "pair: %s is gone, so the end of it that was still in its tail goes too\n", path.c_str());
    for (u64 n : journal_parts(path))
      if (n > parts_.back()) parts_.push_back(n), open(n, 0);
    std::vector<size_t> ends;
    for (u64 n : parts_) {
      const File part(journal_path(path, n), O_RDONLY);
      char chunk[1 << 16];
      for (ssize_t got; (got = read(part.fd, chunk, sizeof chunk)) != 0;) {
        if (got < 0) fail("read " + journal_path(path, n));
        stored.append(chunk, size_t(got));
      }
      ends.push_back(stored.size());
    }
    errno = 0;
    // A part was all on the disk before the next one had a name. So before the last one nothing can be torn.
    if (damaged(stored) || (ends.size() > 1 && whole(stored) < ends[ends.size() - 2])) fail(path + " is damaged at byte " + std::to_string(whole(stored)) + ", in a part that was safely stored before");
    if (size_t good = whole(stored); good < stored.size()) {
      fprintf(stderr, "pair: cut a bad end of %zu bytes. Either the disk had not confirmed them yet, or what it stored last was damaged since\n", stored.size() - good);
      stored.resize(good);
    }
    // A part of which nothing is left goes. It was begun just before the power went. The pair does not know of it.
    for (; ends.size() > 1 && ends[ends.size() - 2] >= stored.size(); ends.pop_back()) std::filesystem::remove(journal_path(path, parts_.back())), parts_.pop_back(), open(parts_.back(), 0);
    if (stored.size() < ends.back() && ftruncate(file_->fd, off_t(stored.size() - (ends.size() > 1 ? ends[ends.size() - 2] : 0)))) fail("cut " + path);
    const off_t end = lseek(file_->fd, 0, SEEK_END);
    if (end < 0) fail("find the end of " + path);
    if (stored.empty() && !blank_ok) missing();
    if (!stored.empty() && blank_ok) fail(path + " already holds a log. Leave out --new and --rejoin");
    // What an old tail has must not count any more once anything is added, or its bytes would come again over newer ones. All
    // of them are in the files by now. So it goes, or serves again from where it ended.
    const bool gone = !tail && Tail::remove(path);
    if (tail) tail_ = std::make_unique<Tail>(path, tail, parts_.back(), u64(end), std::move(file_), bin_);
    if (stored.empty() || gone) sync_folder();  // Make the new file's name survive a power cut too.
  }
  Journal(const Journal&) = delete;
  std::string stored;
  void add(std::string_view r) { waiting_ += r; }
  // The old part is safe before the new one has a name. So a bad place in the middle is damage.
  void add_part(std::string_view first) {
    flush();
    parts_.push_back(parts_.back() + 1);
    if (tail_) return add(first);  // Its thread makes the file when it gets there.
    open(parts_.back(), O_TRUNC);
    unnamed_ = true;
    add(first);
  }
  void keep_parts(size_t n) {
    if (tail_) write_out();
    for (; parts_.size() > std::max<size_t>(n, 1); parts_.pop_front()) {
      const std::string old = journal_path(path_, parts_.front());
      tail_ ? tail_->take(old) : bin_.take(old);
    }
  }
  // After this the bytes survive the death of this program.
  void write_out() { tail_ ? tail_->add(waiting_) : write_all(file_->fd, waiting_, "journal"), waiting_.clear(); }
  // After this they survive a power cut. If it fails nothing may be promised, so the program ends.
  void flush() {
    write_out();
    if (!disk_) return;
#if defined(__APPLE__)
    if (fcntl(file_->fd, F_FULLFSYNC)) fail("sync journal");  // Plain fsync stops at the drive's own cache.
#else
    if (fdatasync(file_->fd)) fail("sync journal");
#endif
    if (std::exchange(unnamed_, false)) sync_folder();
  }

 private:
  void open(u64 part, int how) { file_ = held(journal_path(path_, part), how); }
  void sync_folder() const {
    if (fsync(File(std::filesystem::path(path_).parent_path(), O_RDONLY).fd)) fail("sync directory");
  }
  const std::unique_ptr<File> lock_;  // First, so it is there before anything is touched, and until all the rest here is over.
  const std::string path_;
  const bool disk_;
  Bin bin_;
  std::unique_ptr<File> file_;  // The newest part. If there is a tail, that has it.
  std::deque<u64> parts_;
  bool unnamed_ = false;  // A power cut could still take the newest part with its name.
  std::string waiting_;
  std::unique_ptr<Tail> tail_;  // Last, because its thread uses the bin.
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
  if (r.seq > node.begin() && r.seq <= node.last()) want = in_released_log(node, r.seq);
  return !memcmp(&want, &r, sizeof r);
}
// Compares R with the journal, record by record, after the last one of the snapshot that we
// began with. Says what is wrong, if anything.
inline std::string check_released_log(const std::string& dir, const Pair& node, const Place& from = {}) {
  LogReader reader(dir, 'R', from);
  Rec r;
  try {
    if (from.seq) reader.resume();  // Throws if that record is not there.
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
  u64 newest = node.begin();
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
//
// The journal may begin at a snapshot: `from` is the place of the last record in it, and
// `last` is that record. If R lacks it, because the snapshot came from the other machine,
// the new R begins with it, at the same place. So the same records still land in the same places.
inline void mend_released_log(const std::string& dir, const Pair& node, u64 file_bytes, const Place& from = {}, std::string_view last = {}) {
  const std::string wrong = check_released_log(dir, node, from), made = dir + "/R.new";
  if (wrong.empty()) return;
  std::filesystem::remove_all(made);  // From a start that was killed here.
  // What R has before that record leads to it if R has it too, at its place. Then it stays: whoever reads from outside
  // may not be further. After a power cut that made a hole on both machines there was no gateway any more that could go on.
  bool leads = false;
  if (from.seq) {
    std::string front(from.offset, 0);
    if (Map m = map_log(log_path(dir, 'R', from.file)); m && m.size() >= from.offset + last.size() && std::string_view(m.data() + from.offset, last.size()) == last)
      leads = true, front.assign(m.data(), from.offset);
    std::filesystem::create_directory(made);
    make_file(log_path(made, 'R', from.file), std::max<u64>(file_bytes & ~u64(7), from.offset + last.size() + 8), front.append(last));
  }
  {
    LogWriter log(made, 'R', file_bytes, from);
    for (u64 end = newest_released(dir, node); log.seq() < end;) add_released(log, node);
  }
  // The old files are kept. An older pair's R may be the only copy left.
  std::set<u64> before;
  for (auto& e : std::filesystem::directory_iterator(dir))
    if (const std::string f = e.path().filename().string(); f.starts_with("R.old-") && f.size() > 6 && f.find_first_not_of("0123456789", 6) == f.npos) before.insert(std::stoull(f.substr(6)));
  const std::string old = dir + "/R.old-" + std::to_string(before.empty() ? 1 : *before.rbegin() + 1);
  std::filesystem::create_directory(old);
  for (u64 file : log_files(dir, 'R')) std::filesystem::create_hard_link(log_path(dir, 'R', file), log_path(old, 'R', file));
  for (u64 file : log_files(made, 'R')) std::filesystem::rename(log_path(made, 'R', file), log_path(dir, 'R', file));
  for (u64 file : log_files(old, 'R'))
    if (!(leads && file < from.file) && std::filesystem::equivalent(log_path(old, 'R', file), log_path(dir, 'R', file))) std::filesystem::remove(log_path(dir, 'R', file));
  std::filesystem::remove_all(made);
  // With snapshots this can happen again and again, so of the old ones only the first and the last stay.
  if (!before.empty()) before.erase(before.begin());
  for (u64 k : before) std::filesystem::remove_all(dir + "/R.old-" + std::to_string(k));
  fprintf(stderr, "pair: the released log R was wrong: %s. Wrote it again from the journal. The old files are in %s\n", wrong.c_str(), old.c_str());
}
}  // namespace flux::pair
