// A stream of messages in a file, because a day of them does not fit in memory. The file is
// worked out from the log and can be made again at any time. So it is never synced, and
// every start begins with an empty one.
//
// In memory are the last messages, up to 256 of them, some that were read last, and 8 bytes
// for every 256.
#pragma once
#include "../disk.hpp"
#include "soup.hpp"

namespace flux::nasdaq {
class FileStream : public soup::Messages {
  static constexpr u64 kBlock = 256;
  struct Block {
    std::string bytes;           // Each message behind its length in two bytes.
    std::vector<u32> at;         // Where each one's length is.
    void add(std::string_view m) {
      at.push_back(u32(bytes.size()));
      bytes += char(m.size() >> 8), bytes += char(m.size());
      bytes += m;
    }
    std::string_view get(size_t i) const {
      const size_t from = at.at(i), n = size_t(u8(bytes[from])) << 8 | u8(bytes[from + 1]);
      return std::string_view(bytes).substr(from + 2, n);
    }
  };
  const std::string path_;
  const File file_;
  std::vector<u64> begins_{0};  // Where each full block is in the file, and where the next one goes.
  Block newest_;                // Of what is not in the file yet.
  mutable Block read_;
  mutable u64 which_ = ~u64(0);  // The one in read_.

  void put(std::string_view m) override {
    newest_.add(m);
    if (newest_.at.size() < kBlock) return;
    for (size_t done = 0; done < newest_.bytes.size();) {
      const ssize_t n = pwrite(file_.fd, newest_.bytes.data() + done, newest_.bytes.size() - done, off_t(begins_.back() + done));
      if (n < 0 && errno != EINTR) fail("write " + path_);
      done += size_t(std::max<ssize_t>(n, 0));
    }
    begins_.push_back(begins_.back() + newest_.bytes.size());
    newest_.bytes.clear(), newest_.at.clear();
  }
  const Block& block(u64 b) const {
    if (b + 1 == begins_.size()) return newest_;
    if (b == which_) return read_;
    which_ = ~u64(0);
    read_.at.clear(), read_.bytes.resize(begins_[b + 1] - begins_[b]);
    for (size_t done = 0; done < read_.bytes.size();) {
      const ssize_t n = pread(file_.fd, read_.bytes.data() + done, read_.bytes.size() - done, off_t(begins_[b] + done));
      if (n == 0 || (n < 0 && errno != EINTR)) fail("read " + path_);
      done += size_t(std::max<ssize_t>(n, 0));
    }
    for (size_t at = 0; at + 2 <= read_.bytes.size(); at += 2 + (size_t(u8(read_.bytes[at])) << 8 | u8(read_.bytes[at + 1]))) read_.at.push_back(u32(at));
    if (read_.at.size() != kBlock) throw std::runtime_error(path_ + " was changed by somebody else");
    which_ = b;
    return read_;
  }

 public:
  FileStream(std::string session, const std::string& path) : Messages(std::move(session)), path_(path), file_(path, O_RDWR | O_CREAT | O_TRUNC) {}
  u64 next() const override { return (begins_.size() - 1) * kBlock + newest_.at.size() + 1; }
  std::string_view at(u64 number) const override {
    if (!number || number >= next()) throw std::out_of_range("no such message");
    return block((number - 1) / kBlock).get((number - 1) % kBlock);
  }
};
}  // namespace flux::nasdaq
