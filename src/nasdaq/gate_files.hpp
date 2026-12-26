// The disk of saved.hpp, as files in one folder:
//
//   messages                           those of all streams
//   state-00000000000000001234         what the gateway was after record 1234
//   state.new                          one that is not finished. Nobody reads it
#pragma once
#include "saved.hpp"

namespace flux::nasdaq {
class Folder : public Disk {
  const std::string dir_;
  const File messages_;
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
  Folder(const std::string& dir, snapshot::Step step) : dir_(dir), messages_(dir + "/messages", O_RDWR | O_CREAT), step_(std::move(step)) {}
  std::string read(u64 at, size_t most) override { return piece(messages_.fd, at, most); }
  void write(u64 at, std::string_view all) override {
    while (!all.empty()) {
      const ssize_t n = pwrite(messages_.fd, all.data(), all.size(), off_t(at));
      if (n < 0 && errno != EINTR) fail("write " + dir_ + "/messages");
      at += u64(std::max<ssize_t>(n, 0)), all.remove_prefix(size_t(std::max<ssize_t>(n, 0)));
    }
  }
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
    sync_disk(messages_.fd), step_("messages-saved");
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
