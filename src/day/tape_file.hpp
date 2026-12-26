// Writes a tape. It gets its name only when it is whole, so nobody ever plays half of one.
#pragma once
#include <vector>

#include "../log.hpp"
#include "tape.hpp"

namespace flux::day {
class TapeWriter {
  std::string path_, unfinished_;
  FILE* file_;
  TapeHead head_{};
  std::vector<TapeTrade> trades_;  // They come after the lines, so they wait here.

  void write(const void* data, size_t n) {
    if (n && fwrite(data, n, 1, file_) != 1) fail("writing " + unfinished_);
    head_.crc = crc32(data, n, head_.crc);
  }

 public:
  TapeWriter(const std::string& path, From from, u32 ticks) : path_(path), unfinished_(path + ".part"), file_(fopen(unfinished_.c_str(), "wb")) {
    if (!file_) fail(unfinished_);
    head_.magic = kTapeMagic, head_.from = from, head_.ticks = ticks;
    if (fwrite(&head_, sizeof head_, 1, file_) != 1) fail("writing " + unfinished_);
  }
  TapeWriter(const TapeWriter&) = delete;
  ~TapeWriter() {
    if (file_) fclose(file_), remove(unfinished_.c_str());
  }
  void line(TapeLine l, const std::vector<TapeTrade>& want) {
    l.want = u32(trades_.size()), l.wants = u16(want.size());
    trades_.insert(trades_.end(), want.begin(), want.end());
    head_.lines++;
    if (!l.due) head_.standing++;
    if (l.due && !head_.first) head_.first = l.due;
    head_.last = l.due;
    write(&l, sizeof l);
  }
  const TapeHead& finish() {
    write(trades_.data(), trades_.size() * sizeof(TapeTrade));
    head_.trades = trades_.size();
    if (fseek(file_, 0, SEEK_SET) || fwrite(&head_, sizeof head_, 1, file_) != 1) fail("writing " + unfinished_);
    if (fclose(std::exchange(file_, nullptr))) fail("writing " + unfinished_);
    if (rename(unfinished_.c_str(), path_.c_str())) fail(path_);
    return head_;
  }
};
}  // namespace flux::day
