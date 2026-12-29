// Snapshots of the exchange, so that a restart reads the end of the log and not all
// of it, and old log files can go.
//
// A snapshot is what the two nodes of venue.hpp have worked out from the log up to
// one record, and the place of that record. Whoever takes one follows the log like
// any other reader. The thread that takes orders knows nothing of it.
//
// It is taken when a log file is full, not in the middle of one. The full file is
// written to no more, so it can be forced onto the disk without holding up anyone.
// Except on two machines when the log fills their memory: see Choice::hurry.
//
//   1  the full log file goes to the disk
//   2  the snapshot is written under another name and goes to the disk
//   3  it gets its real name, and that goes to the disk
//   4  snapshots are deleted, all but this one and the one before
//   5  log files are deleted that the one BEFORE this does not need
//
// If 4 or 5 could not be done they are done before the next 1.
//
// A kill or a power cut between any two steps leaves enough to start from. After 1 the
// log goes on where the snapshot ends, also on the disk. Because of 5 there are always
// two ways to start: if the newest snapshot turns out to be damaged, the one before
// it and the rest of the log give the same.
//
// What the disk lost of the log before a good snapshot costs nothing: a restart does not
// read it. Nor does it find out. Only a replay of the whole log does (--audit).
#pragma once
#include <atomic>
#include <functional>
#include <memory>

#include "log.hpp"
#include "mapped.hpp"
#include "venue.hpp"

namespace flux {
inline Command command_in(const Rec& r, const char* payload) {
  Command c;
  if (r.len < sizeof c) throw std::runtime_error("this log does not hold exchange commands");
  memcpy(&c, payload, sizeof c);
  if (!good_tails(known(c), {payload + sizeof c, r.len - sizeof c})) throw std::runtime_error("this log does not hold exchange commands");
  return c;
}
}  // namespace flux

namespace flux::snapshot {
inline constexpr u64 kMagic = 0x34305356584c4600;  // Change it when anything in a snapshot changes, or what the exchange does with a command.

inline constexpr size_t kPiece = 1 << 20;  // How much of a snapshot is in memory while it is written.

// The two ways through carry(). Only types without hidden gaps go in, so the same
// state always gives the same bytes. The tests compare states that way.
struct Writer {
  static constexpr bool kReads = false;
  std::string out;
  int file = -1;  // If there is one, all goes there, a piece at a time.
  u64 filed = 0;
  template <class T>
  void operator()(const T& x) {
    static_assert(std::has_unique_object_representations_v<T>);
    out.append(bytes(x));
    if (file >= 0 && out.size() >= kPiece) write_out();
  }
  void write_out() { write_all(file, out, "a snapshot"), filed += out.size(), out.clear(); }
  template <class List>
  void list(const List& all) {
    (*this)(u64(all.size()));
    for (auto& x : all) (*this)(x);
  }
  void text(const std::string& s) { (*this)(u64(s.size())), out += s; }
};
struct Reader {
  static constexpr bool kReads = true;
  std::string_view in;
  template <class T>
  void operator()(T& x) {
    if (in.size() < sizeof x) throw std::runtime_error("a snapshot is shorter than it should be");
    if constexpr (std::is_same_v<T, bool>)
      if (u8(in[0]) > 1) throw std::runtime_error("a snapshot with something between yes and no");
    memcpy(&x, in.data(), sizeof x);
    in.remove_prefix(sizeof x);
  }
  template <class List>
  void list(List& all) {
    u64 n;
    for ((*this)(n); n; n--) {
      typename List::value_type x;
      (*this)(x), all.insert(all.end(), x);
    }
  }
  void text(std::string& s) {
    u64 n;
    (*this)(n);
    if (in.size() < n) throw std::runtime_error("a snapshot is shorter than it should be");
    s = in.substr(0, n), in.remove_prefix(n);
  }
};
template <class N>
std::string state_of(N& node) {
  Writer w;
  node.carry(w);
  return std::move(w.out);
}
template <class N>
void put_into(N& node, std::string_view state) {
  Reader r{state};
  node.carry(r);
  if (!r.in.empty()) throw std::runtime_error("a snapshot is longer than it should be");
}

// One snapshot in memory. The two large parts are not copied out of its file. They lie in `whole`.
struct Saved {
  Place at;  // The last record it includes.
  std::string_view venue, repair;
  std::string last;  // That record as it stands in the log. A machine that gets this from another one goes on after it.
  std::unique_ptr<const Bytes> whole = nullptr;  // Stays where it is when this is moved. And nobody can copy this.
};
// Which file it is: any other one, or a damaged one, has another sum.
struct Written {
  Place at;
  u64 size;
  u32 sum;
};
// A test may stop everything after any step.
using Step = std::function<void(const char*)>;

inline std::string path_of(const std::string& dir, char name, u64 seq) {
  char b[48];
  snprintf(b, sizeof b, "/%c-%020llu.snapshot", name, (unsigned long long)seq);
  return dir + b;
}
// The record numbers of the snapshots there are, oldest first.
inline std::vector<u64> all(const std::string& dir, char name) {
  std::vector<u64> found;
  for (auto& e : std::filesystem::directory_iterator(dir)) {
    const std::string f = e.path().filename().string();
    if (f.size() == 31 && f[0] == name && f.ends_with(".snapshot")) found.push_back(std::stoull(f.substr(2, 20)));
  }
  std::sort(found.begin(), found.end());
  return found;
}

// The bytes of its file. The checksum comes first: at the end it would make the checksum of
// the whole file the same for all files.
inline std::string pack(const Saved& s) {
  Writer w;
  w(u32(0)), w(kMagic), w(s.at);
  const std::array<std::string_view, 3> parts{s.venue, s.repair, s.last};
  for (auto part : parts) w(u64(part.size()));
  for (auto part : parts) w.out += part;
  const u32 sum = crc32(w.out.data() + sizeof sum, w.out.size() - sizeof sum);
  memcpy(w.out.data(), &sum, sizeof sum);
  return std::move(w.out);
}
// The checksum of a file from this byte on.
inline u32 sum_of(int fd, size_t from) {
  std::string some(kPiece, 0);
  u32 sum = 0;
  for (ssize_t n; (n = pread(fd, some.data(), some.size(), off_t(from))) != 0; from += size_t(n)) {
    if (n < 0) fail("read a snapshot again");
    sum = crc32(some.data(), size_t(n), sum);
  }
  return sum;
}
// The same bytes as pack() makes, but they are never in memory all at once. A snapshot of full books has hundreds
// of MB. It was put together there from two parts in strings that grew, and the system kept what was freed for the
// next one. A copy took up to ten times what it takes now.
inline Written save(const std::string& dir, char name, const Place& at, VenueNode& venue, RepairNode& repair, const Step& step) {
  const Map full = map_log(log_path(dir, name, at.file));
  if (!full) fail("open a log file to save it");
  full.save(0, full.size(), full.fd());
  step("log-saved");
  Rec r;
  if (!good_head(full, at.offset, r)) throw std::runtime_error("its last record is not in the log");
  const std::string path = path_of(dir, name, at.seq), unnamed = path_of(dir, name, 0) + ".new";
  Written made{at, 0, 0};
  {
    const File file(unnamed, O_RDWR | O_CREAT | O_TRUNC);
    std::array<u64, 3> sizes{0, 0, record_size(r.len)};
    auto front = [&](u32 sum) {
      Writer w;
      w(sum), w(kMagic), w(at), w(sizes);
      return w.out;
    };
    Writer w;
    w.file = file.fd;
    w.out = front(0);  // The sizes and the sum are only known at the end.
    const u64 begin = w.out.size();
    venue.carry(w), sizes[0] = w.filed + w.out.size() - begin;
    repair.carry(w), sizes[1] = w.filed + w.out.size() - begin - sizes[0];
    w.out.append(full.data() + at.offset, sizes[2]);
    w.write_out();
    made.size = w.filed;
    auto put_front = [&](u32 sum) {
      if (pwrite(file.fd, front(sum).data(), begin, 0) != ssize_t(begin)) fail("write " + unnamed);
    };
    put_front(0);
    put_front(sum_of(file.fd, sizeof(u32)));
    made.sum = sum_of(file.fd, 0);
    step("written");
    sync_disk(file.fd);
  }
  step("saved");
  put_in_place(unnamed, path);
  step("named");
  return made;
}

// Reads one from the bytes of its file. Throws if it is not whole.
inline Saved unpack(Bytes all) {
  Saved s;
  s.whole = std::make_unique<const Bytes>(std::move(all));
  Reader r{*s.whole};
  u32 sum;
  if (r.in.size() < sizeof sum) throw std::runtime_error("it is damaged");
  r(sum);
  if (crc32(r.in.data(), r.in.size()) != sum) throw std::runtime_error("it is damaged");
  u64 magic, venue, repair, last;
  r(magic);
  if (magic != kMagic) throw std::runtime_error("another version of this program wrote it");
  r(s.at), r(venue), r(repair), r(last);
  s.venue = r.in.substr(0, venue), s.repair = r.in.substr(venue, repair), s.last = r.in.substr(venue + repair, last);
  return s;
}
// Reads one from its file, and checks that it belongs to this log. A log is only
// ever added to or cut, so if the last record that the snapshot includes is still
// there, then so is everything before it.
inline Saved load(const std::string& dir, char name, u64 seq) {
  const std::string path = path_of(dir, name, seq);
  // Not mapped into memory. A page that the disk can not read would kill us there. Here
  // it is only an error, and then the snapshot before this one is used.
  const File file(path, O_RDONLY);
  Bytes all(size_t(std::filesystem::file_size(path)), 0);
  for (size_t at = 0; at < all.size();) {
    const ssize_t n = read(file.fd, all.data() + at, std::min<size_t>(all.size() - at, 1 << 30));
    if (n <= 0) fail("read it");
    at += size_t(n);
  }
  Saved s = unpack(std::move(all));
  LogReader(dir, name, s.at).resume();  // Throws if its record is not there.
  return s;
}
// The newest good one, or nothing. The rest are complained about. `before`: only those
// older than that record count.
inline std::shared_ptr<const Saved> newest(const std::string& dir, char name, u64 before = ~u64(0)) {
  const auto found = all(dir, name);
  for (auto seq = found.rbegin(); seq != found.rend(); ++seq) {
    if (*seq >= before) continue;
    const std::string path = path_of(dir, name, *seq);
    try {
      return std::make_shared<Saved>(load(dir, name, *seq));
    } catch (const std::exception& e) {
      fprintf(stderr, "snapshot %s is not used: %s\n", path.c_str(), e.what());
    }
  }
  return nullptr;
}

// Deletes log files before this one, oldest first. The last `keep` bytes of them stay for programs
// that read the log from outside, such as nasdaq_gate. One that died can not fill the disk.
inline void delete_logs(const std::string& dir, char name, u64 before, u64 keep, const std::function<void(const std::string& path)>& remove) {
  std::vector<std::pair<u64, u64>> old;
  u64 bytes = 0;
  for (u64 file : log_files(dir, name))
    if (file < before) old.push_back({file, std::filesystem::file_size(log_path(dir, name, file))}), bytes += old.back().second;
  for (auto [file, size] : old) {
    if (bytes <= keep) return;
    remove(log_path(dir, name, file)), bytes -= size;
  }
}
// Steps 4 and 5. `kept` are the places of the last two, older first. An older one
// that does not exist is the start of the log, and then no log file can go. Nor can
// one that somebody still reads: our repair service is in file `read` now, and
// other programs hold the lock that the whole folder has.
inline void delete_old(const std::string& dir, char name, const std::array<Place, 2>& kept, u64 read, bool logs, u64 keep, const Step& step) {
  std::unique_ptr<Lock> alone;
  try {
    alone = std::make_unique<Lock>(dir, "", "somebody reads the old files");
  } catch (const std::exception&) {
    return;  // Next time.
  }
  for (u64 seq : all(dir, name))
    if (seq != kept[0].seq && seq != kept[1].seq) std::filesystem::remove(path_of(dir, name, seq)), step("snapshot-deleted");
  if (logs) delete_logs(dir, name, std::min(kept[0].file, read), keep, [&](const std::string& path) { std::filesystem::remove(path), step("log-deleted"); });
}

struct Choice {
  u64 reports;     // How many of its reports each trader can ask for.
  size_t changes;  // How many price changes followers can ask for.
  i64 every;       // No two snapshots begin within this many ns. 0: one for each log file, for tests.
  bool delete_logs;
  u32 orders = kMaxOrders;  // Room in the book. The tests need less.
  u64 keep_bytes = 0;       // Of the log files that could go.
  // On two machines the pair decides when an old one may go, and so it has to know of each new
  // one. Then nothing is deleted here.
  std::function<void(const Written&)> hand_over = {};
  u64 log_most = ~u64(0);  // After so many bytes of log one is taken in any case.
  // Only a snapshot makes room in the memory of two machines, and it is getting full. Then one is taken
  // as soon as the log is read to its end, wherever that is. Once memory is full no order is taken, so the
  // log file never gets full, and to wait for that would be to wait for ever.
  // One takes long to store, so it had better cover all there is: file ends on the way there are passed
  // by, unless there are too many of them.
  const std::atomic<bool>* hurry = nullptr;
};
// Follows the log with nodes of its own and takes the snapshots.
class Taker {
  const std::string dir_;
  const char name_;
  const Choice choice_;
  const Step step_;
  VenueNode venue_{choice_.orders, choice_.reports};
  RepairNode repair_{choice_.changes, choice_.orders};
  Place saved_;  // Of the last good snapshot. A start from there gives what we have.
  Place older_;  // Of the good one before that. Or the start of the log.
  LogReader log_;
  i64 due_ = 0, soonest_ = 0;
  u64 weight_ = 0;  // Bytes of the last one.

  // A snapshot of a full book is many times as large as a log file. One for each file, in both copies, and
  // the disk had so much to write that every write on the machine stood still for seconds. So the log
  // has to grow by as much as the last one weighs. Then all of them together weigh no more than the log.
  bool worth_it(const Place& end) const {
    if (!choice_.every) return true;
    const u64 grown = (end.file - (saved_.seq ? saved_.file : 0)) * std::filesystem::file_size(log_path(dir_, name_, end.file));
    return in_a_hurry() ? grown / 8 >= choice_.log_most : grown >= std::min(weight_, choice_.log_most);
  }
  bool in_a_hurry() const { return choice_.hurry && *choice_.hurry; }
  // Of all up to `end`, which is the last record that the nodes have seen. `surely`: also if it is not worth it.
  void take(const Place& end, u64 repair_reads, bool surely) try {
    if (!surely && !worth_it(end)) return;  // That looks at the log file, and somebody may have deleted it.
    // Perhaps we could not delete last time: somebody was reading, or we were killed. On
    // a full disk there is no room for a new snapshot before the old files are gone.
    if (older_.seq) delete_old(dir_, name_, {older_, saved_}, repair_reads, choice_.delete_logs, choice_.keep_bytes, step_);
    const i64 began = now_ns();
    due_ = soonest_ = began + choice_.every;
    const Written w = save(dir_, name_, end, venue_, repair_, step_);
    older_ = std::exchange(saved_, end), weight_ = w.size;
    if (choice_.hand_over) choice_.hand_over(w), older_ = {};
    else delete_old(dir_, name_, {older_, saved_}, repair_reads, choice_.delete_logs, choice_.keep_bytes, step_);
    // Then reads on for as long as that took. If saving takes longer than filling a file,
    // and we did it after each one, we would fall behind for ever.
    const i64 now = now_ns();
    if (choice_.every) due_ = std::max(due_, now + (now - began));
  } catch (const std::exception& e) {  // Perhaps a full disk. The last one is still good.
    std::error_code none;
    std::filesystem::remove(path_of(dir_, name_, 0) + ".new", none);  // The log needs the room more.
    fprintf(stderr, "snapshot: %s. Will try again after another log file\n", e.what());
  }

 public:
  Taker(const std::string& dir, char name, std::shared_ptr<const Saved> from, const Choice& choice, const Step& step)
      : dir_(dir), name_(name), choice_(choice), step_(step), saved_(from ? from->at : Place{}), log_(dir, name, saved_) {
    if (!from) return;
    weight_ = from->venue.size() + from->repair.size();
    put_into(venue_, from->venue), put_into(repair_, from->repair);
    if (choice.hand_over) return;
    if (const auto s = newest(dir, name, saved_.seq)) older_ = s->at;
  }
  // Takes in the next record, or returns false if there is none yet.
  bool next(u64 repair_reads) {
    const Place before = log_.place();
    Rec r;
    const char* p;
    if (!log_.next(r, p)) {
      if (in_a_hurry() && before.seq > saved_.seq && now_ns() >= soonest_) take(before, repair_reads, true);
      return false;
    }
    // Is this the first record of another file? The nodes have not seen it yet.
    if (log_.place().file != before.file && before.seq > saved_.seq && now_ns() >= due_) take(before, repair_reads, false);
    const Command c = command_in(r, p);
    venue_.restore(c), repair_.follow(c, true);
    return true;
  }
};
}  // namespace flux::snapshot
