// The disk of saved.hpp, as files in one folder:
//
//   messages                           those of all streams
//   state-00000000000000001234         what the gateway was after record 1234
//   state.new                          one that is not finished. Nobody reads it
#pragma once
#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "saved.hpp"

namespace flux::nasdaq {
// Writes to one file on a thread of its own, many small pieces at once. A write can wait for the disk, and
// while the gateway waited for that nobody got an answer. A piece stays in memory until it is in the file.
//
// A copy of the program (fork) has all of the memory and not the thread. So what that needs, `waiting_`, is
// only ever changed by the one who gives the pieces, and no lock is needed to read it.
class Behind {
  struct Piece {
    u64 at;
    std::string bytes;
  };
  static constexpr size_t kMost = 256 << 20;  // Bytes in memory. A disk that is only slow has to be waited for in the end.
  static constexpr size_t kOnce = 1 << 20;
  const int fd_;
  const pid_t owner_ = getpid();
  std::deque<Piece> waiting_;  // Pieces do not move when others come or go, so the thread may look at them.
  size_t size_ = 0;            // Of all that wait.
  u64 forgotten_ = 0;          // So many pieces have left `waiting_`.
  std::atomic<u64> done_{0};   // So many are in the file.
  std::atomic<int> bad_{0};    // What the system said when one could not be written.
  std::mutex m_;
  std::condition_variable more_, less_;
  std::vector<const Piece*> todo_;
  bool over_ = false;
  std::thread thread_{[this] { work(); }};

  void put(u64 at, std::string_view all) const {
    while (!all.empty()) {
      const ssize_t n = pwrite(fd_, all.data(), all.size(), off_t(at));
      if (n < 0 && errno != EINTR) fail("write messages");
      at += u64(std::max<ssize_t>(n, 0)), all.remove_prefix(size_t(std::max<ssize_t>(n, 0)));
    }
  }
  void work() {
    std::vector<const Piece*> now;
    std::string together;
    for (std::unique_lock l(m_);; l.lock()) {
      more_.wait(l, [&] { return over_ || !todo_.empty(); });
      if (todo_.empty()) return;
      now.clear(), now.swap(todo_);
      l.unlock();
      for (size_t i = 0; i < now.size() && !bad_;) {
        const u64 at = now[i]->at;
        const size_t first = i;
        together.clear();
        do together += now[i++]->bytes;
        while (i < now.size() && now[i]->at == at + together.size() && together.size() < kOnce);
        try {
          put(at, together);
        } catch (const std::exception&) {
          bad_ = errno ? errno : EIO;
        }
        if (!bad_) done_ += i - first;
        { const std::lock_guard again(m_); }  // Whoever just looked and is about to wait hears of it.
        less_.notify_all();
      }
      if (bad_) return;
    }
  }
  void look() {
    if (const int why = bad_) errno = why, fail("write messages");
    for (; forgotten_ < done_; forgotten_++) size_ -= waiting_.front().bytes.size(), waiting_.pop_front();
  }

 public:
  explicit Behind(int fd) : fd_(fd) {}
  ~Behind() {
    { const std::lock_guard l(m_); over_ = true; }
    more_.notify_one();
    thread_.join();
  }
  void write(u64 at, std::string_view bytes) {
    look();
    if (size_ > kMost) finish();
    waiting_.push_back({at, std::string(bytes)}), size_ += bytes.size();
    { const std::lock_guard l(m_); todo_.push_back(&waiting_.back()); }
    more_.notify_one();
  }
  // Everything is in the file after this. In a copy of the program too: that writes what its memory has. The
  // thread of the first one may write the same bytes to the same place, and that does no harm.
  void finish() {
    if (getpid() != owner_) {
      for (const Piece& p : waiting_) put(p.at, p.bytes);
      return;
    }
    {
      std::unique_lock l(m_);
      less_.wait(l, [&] { return bad_ || done_ == forgotten_ + waiting_.size(); });
    }
    look();
  }
  // This piece, if it is one that waits. Else null, and the file has it.
  const std::string* find(u64 at, size_t size) {
    look();
    for (auto i = waiting_.rbegin(); i != waiting_.rend(); ++i) {
      if (i->at == at && i->bytes.size() == size) return &i->bytes;
      if (i->at < at + size && at < i->at + i->bytes.size()) return finish(), nullptr;  // Only a part of what is wanted.
    }
    return nullptr;
  }
};

class Folder : public Disk {
  const std::string dir_;
  const File messages_;
  Behind behind_{messages_.fd};
  const snapshot::Step step_;  // A test may stop everything after any step.

  std::string path(u64 seq) const {
    char b[40];
    snprintf(b, sizeof b, "/state-%020llu", (unsigned long long)seq);
    return dir_ + b;
  }
  // As much as there is, up to `most`. An error of the disk ends it too, and the checksum shows it.
  static std::string piece(int fd, u64 at, size_t most) {
    struct stat s;
    if (fstat(fd, &s) || at >= u64(s.st_size)) return {};
    std::string out(std::min<u64>(most, u64(s.st_size) - at), 0);
    for (size_t done = 0; done < out.size();) {
      const ssize_t n = pread(fd, out.data() + done, std::min<size_t>(out.size() - done, 1 << 30), off_t(at + done));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return out.resize(done), out;
      done += size_t(n);
    }
    return out;
  }

 public:
  Folder(const std::string& dir, snapshot::Step step) : dir_(dir), messages_(dir + "/messages", O_RDWR | O_CREAT), step_(std::move(step)) {
    sync_disk(File(dir, O_RDONLY).fd);  // After --store memory the states may only be in the drive's cache. From here on we rest on them.
  }
  std::string read(u64 at, size_t most) override {
    const std::string* waits = behind_.find(at, most);
    return waits ? *waits : piece(messages_.fd, at, most);
  }
  void write(u64 at, std::string_view bytes) override { behind_.write(at, bytes); }
  std::vector<u64> states() override {
    std::vector<u64> found;
    for (auto& e : std::filesystem::directory_iterator(dir_)) {
      const std::string f = e.path().filename().string();
      if (f.size() == 26 && f.starts_with("state-")) found.push_back(std::stoull(f.substr(6)));
    }
    std::sort(found.begin(), found.end());
    return found;
  }
  u64 size_of(u64 seq) override {
    std::error_code none;
    const auto n = std::filesystem::file_size(path(seq), none);
    return none ? 0 : n;
  }
  std::string state(u64 seq, u64 from, size_t most) override {
    const int fd = ::open(path(seq).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    std::string out = piece(fd, from, most);
    close(fd);
    return out;
  }
  void keep(u64 seq, std::string_view whole) override {
    behind_.finish(), sync_disk(messages_.fd), step_("messages-saved");
    const std::string unnamed = dir_ + "/state.new";
    {
      const File f(unnamed, O_RDWR | O_CREAT | O_TRUNC);
      write_all(f.fd, whole, unnamed), step_("written");
      sync_disk(f.fd), step_("saved");
    }
    put_in_place(unnamed, path(seq)), step_("named");
    const auto all = states();
    for (size_t i = 0; i + 2 < all.size(); i++) drop(all[i]), step_("dropped");
  }
  void drop(u64 seq) override { std::filesystem::remove(path(seq)); }
};
}  // namespace flux::nasdaq
