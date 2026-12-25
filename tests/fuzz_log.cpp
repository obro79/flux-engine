// Any bytes as the first two files of a log.
//
// The input: a byte of choices, two bytes that say where the second file begins,
// and the files. No fuzzer guesses a checksum, so choice 1 makes them right in
// every record. Three bits of its fmt can ask to leave one of these as it is: its
// number, the checksum of its payload, the checksum of its header.
//
// What must hold, against a reader so simple that it is plainly right:
//   - LogReader returns the same records, and says so when something is wrong
//   - a recorder that starts on these files keeps exactly those records, says so
//     when it had to cut something, and then the log is whole and can go on
#include <algorithm>
#include <memory>
#include <vector>

#include "fuzz_disk.hpp"
#include "fuzz_help.hpp"
using namespace flux;

namespace {
struct Plain {
  std::vector<std::string> records;  // Header and payload.
  bool whole = false;                // It ended as a log ends that nobody hurt.
  bool room = false;                 // A mark still fits behind the last one.
};
bool good(const std::string& f, size_t at, Rec& r) {
  if (at + sizeof r > f.size()) return false;
  memcpy(&r, f.data() + at, sizeof r);
  return crc32(&r, 44) == r.head && r.len <= kMaxPayload;
}
u64 word(const std::string& f, size_t at) {
  u64 w = 0;
  return at + 8 <= f.size() ? memcpy(&w, f.data() + at, 8), w : 0;
}
Plain read(const std::vector<std::string>& files) {
  Plain p;
  for (size_t i = 0; i < files.size(); i++) {
    const std::string& f = files[i];
    size_t at = 0;
    Rec r;
    while (word(f, at) && word(f, at) != kNextFile) {
      if (!good(f, at, r) || at + record_size(r.len) > f.size() || r.seq != p.records.size() + 1) return p.room = true, p;
      if (crc32(f.data() + at + sizeof r, r.len, kSeed) != r.crc) return p.room = true, p;
      p.records.push_back(f.substr(at, sizeof r + r.len));
      at += record_size(r.len);
    }
    p.room = at + 8 <= f.size();
    if (word(f, at)) continue;  // Carry on in the next file.
    // An empty place is the end, unless something finished comes after it.
    for (size_t later = at; later < f.size(); later += 8)
      if (word(f, later) && good(f, later, r) && r.seq > p.records.size()) return p;
    p.whole = i + 1 == files.size() || files[i + 1].find_first_not_of('\0') == std::string::npos;
    return p;
  }
  return p;  // The next file is not there.
}
void mend(std::string& f, u64& seq) {
  Rec r;
  for (size_t at = 0; at + sizeof r <= f.size(); at += record_size(r.len)) {
    while (at + sizeof r < f.size() && !word(f, at)) at += 8;
    if (word(f, at) == kNextFile || at + sizeof r > f.size()) return;
    memcpy(&r, f.data() + at, sizeof r);
    if (at + record_size(r.len % 256) > f.size()) return;
    r.len %= 256;
    if (!(r.fmt & 64)) r.seq = ++seq;
    if (!(r.fmt & 128)) r.crc = crc32(f.data() + at + sizeof r, r.len, kSeed);
    if (!(r.fmt & 32)) r.head = head_crc(r);
    memcpy(f.data() + at, &r, sizeof r);
  }
}
// The same with the real reader. False if it had something to complain about.
bool read(const std::string& dir, std::vector<std::string>& out) {
  auto state = std::make_unique<State>();
  LogReader log(dir, 'A');
  Rec r;
  const char* payload;
  try {
    while (log.next(r, payload)) {
      out.push_back(std::string(reinterpret_cast<const char*>(&r), sizeof r).append(payload, r.len));
      state->apply(0, r, payload);  // Whatever a whole record says, it must do no harm.
    }
    log.check_end();
  } catch (const std::runtime_error&) {
    return false;
  }
  return true;
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  static fuzz::Folder dir("log");
  Input in(data, size);
  const u8 choice = in.number();
  std::vector<std::string> files;
  files.emplace_back(in.bytes(in.number<u16>()));
  if (!in.left.empty()) files.emplace_back(in.left);
  u64 seq = 0;
  dir.empty();
  for (size_t i = 0; i < files.size(); i++) {
    files[i].resize(std::max<size_t>(files[i].size(), 8));  // No log file is ever shorter.
    if (choice & 1) mend(files[i], seq);
    fuzz::spill(log_path(dir.path, 'A', i + 1), files[i]);
  }
  const Plain plain = read(files);
  std::vector<std::string> got;
  MUST(read(dir.path, got) == plain.whole && got == plain.records);

  got.clear();
  try {
    LogWriter w(dir.path, 'A', 1024);
    MUST(w.seq() == plain.records.size() && w.damage().empty() == plain.whole);
    Rec r{};
    r.len = 5;
    w.add(r, "after");
  } catch (const std::runtime_error&) {  // Only when there is no room to go on, and then it has changed nothing.
    MUST(!plain.room && read(dir.path, got) == plain.whole && got == plain.records);
    return 0;
  }
  MUST(read(dir.path, got) && got.size() == plain.records.size() + 1 && got.back().ends_with("after"));
  got.pop_back();
  MUST(got == plain.records);
  return 0;
}
