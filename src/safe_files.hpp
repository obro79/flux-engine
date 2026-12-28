// The snapshots of one machine of a pair, as files next to its released log R, and which
// files of R may go.
//
// They are the snapshots of venue_snapshot.hpp, taken by the same thread. But here the pair
// decides (pair.hpp, rules 8 and 9): it writes into its journal that a snapshot counts, with
// its size and checksum. A file that the journal does not name is never read, so half a
// file, or one of another session, can do no harm.
#pragma once
#include "pair_files.hpp"
#include "venue_snapshot.hpp"

namespace flux {
class Shelf {
  const std::string dir_;
  const u64 most_;  // Bytes of R to keep that only outside readers need.
  Bin bin_;
  std::unique_ptr<File> file_;
  u64 open_ = 0;  // Which one that is.

  std::string path(u64 seq) const { return snapshot::path_of(dir_, 'R', seq); }
  // Not with kept(), which another thread may be using.
  std::string front(u64 seq) const {
    std::string some(256, 0);
    try {
      const ssize_t n = read(File(path(seq), O_RDONLY).fd, some.data(), some.size());
      some.resize(size_t(std::max<ssize_t>(n, 0)));
    } catch (const std::exception&) {
      some.clear();
    }
    return some;
  }
  // The place of its last record, which stands near the front.
  static bool place_in(std::string_view front, Place& at) {
    if (front.size() < sizeof(u32) + sizeof(u64) + sizeof at) return false;
    memcpy(&at, front.data() + sizeof(u32) + sizeof(u64), sizeof at);
    return true;
  }

 public:
  // Nobody else writes here yet, so what is not finished is from a program that was killed.
  Shelf(const std::string& dir, u64 most) : dir_(dir), most_(most), bin_(dir + "/R-gone-") {
    std::vector<std::filesystem::path> halves;
    for (auto& e : std::filesystem::directory_iterator(dir))
      if (e.path().filename().string().ends_with(".snapshot.new")) halves.push_back(e.path());
    for (auto& h : halves) std::filesystem::remove(h);
  }
  std::atomic<u64> reads{1};  // The file of R that our own repair service is in.

  void keep(u64 seq, std::string_view whole) {
    const std::string unnamed = path(seq) + ".new";
    {
      const File f(unnamed, O_RDWR | O_CREAT | O_TRUNC);
      write_all(f.fd, whole, unnamed);
      sync_disk(f.fd);
    }
    put_in_place(unnamed, path(seq));
  }
  // Read and not mapped: a page that the disk can not read is only an error then. From its first
  // byte on it is opened anew: a bad one can have been taken again under the same name.
  std::string kept(u64 seq, size_t from, size_t most) {
    try {
      if (open_ != seq || !from) file_ = std::make_unique<File>(path(seq), O_RDONLY), open_ = seq;
      struct stat s;
      if (fstat(file_->fd, &s) || from >= size_t(s.st_size)) return "";
      std::string out(std::min(most, size_t(s.st_size) - from), 0);
      for (size_t at = 0; at < out.size();) {
        const ssize_t n = pread(file_->fd, out.data() + at, std::min<size_t>(out.size() - at, 1 << 30), off_t(from + at));
        if (n <= 0) return "";
        at += size_t(n);
      }
      return out;
    } catch (const std::exception&) {
      return open_ = 0, "";
    }
  }
  // On any thread, one at a time. Deletes the snapshots that are not among these. A newer one stays: it is finished, but the
  // pair has not heard of it yet. Then the files of R go that no start needs, oldest first,
  // but for what others may still want to read.
  void keep_only(const std::vector<u64>& needed) {
    const u64 newest = *std::max_element(needed.begin(), needed.end());
    u64 file = ~u64(0);
    for (u64 seq : snapshot::all(dir_, 'R')) {
      Place at;
      if (std::find(needed.begin(), needed.end(), seq) == needed.end()) {
        if (seq < newest) bin_.take(path(seq));
      } else if (place_in(front(seq), at)) {
        file = std::min(file, at.file);
      }
    }
    std::unique_ptr<Lock> alone;
    try {
      alone = std::make_unique<Lock>(dir_, "", "somebody reads the old files");
    } catch (const std::exception&) {
      return;  // Next time.
    }
    if (file != ~u64(0)) snapshot::delete_logs(dir_, 'R', std::min(file, reads.load()), most_, [&](const std::string& old) { bin_.take(old); });
  }
};
}  // namespace flux
