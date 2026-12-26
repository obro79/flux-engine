// What a machine of the exchange deletes (src/safe_files.hpp), on real files: old parts of the
// released log and old snapshots. Too little fills the disk, too much and a start is not possible.
#include <cstdio>
#include <set>

#include "safe_files.hpp"
using namespace flux;

namespace {
constexpr u64 kSize = 1000;
struct Folder {
  std::string dir;
  Folder() {
    char name[] = "/tmp/flux-shelf-XXXXXX";
    if (!mkdtemp(name)) fail("make a folder");
    dir = name;
  }
  ~Folder() { std::filesystem::remove_all(dir); }
  void log(u64 n) { write(log_path(dir, 'R', n), std::string(kSize, 'r')); }
  // One of all up to record `seq`. The log goes on from it in file `file`.
  static std::string snapshot(u64 seq, u64 file) {
    const Place at{file, 0, seq, 0};
    return std::string(sizeof(u32) + sizeof(u64), 'x') + std::string(bytes(at)) + "and more";
  }
  void write(const std::string& path, const std::string& all) {
    const File f(path, O_RDWR | O_CREAT | O_TRUNC);
    write_all(f.fd, all, path);
  }
  std::set<u64> logs() const {
    const auto all = log_files(dir, 'R');
    return {all.begin(), all.end()};
  }
  std::set<u64> snapshots() const {
    const auto all = snapshot::all(dir, 'R');
    return {all.begin(), all.end()};
  }
};
std::set<u64> from_to(u64 a, u64 b) {
  std::set<u64> all;
  for (; a <= b; a++) all.insert(a);
  return all;
}
int bad = 0;
void expect(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  bad += !ok;
}
}  // namespace

int main() try {
  for (u64 keep : {0, 3}) {
    Folder f;
    for (u64 n = 1; n <= 12; n++) f.log(n);
    Shelf shelf(f.dir, keep * kSize);
    shelf.reads = 12;
    for (u64 seq : {200, 500, 800, 1000}) shelf.keep(seq, f.snapshot(seq, seq / 100));
    expect(shelf.kept(500, 0, 1 << 20) == f.snapshot(500, 5) && shelf.kept(500, 3, 4) == f.snapshot(500, 5).substr(3, 4) && shelf.kept(501, 0, 9).empty(), "what was kept can be read again");
    shelf.keep_only({0, 500, 800});
    expect(f.snapshots() == std::set<u64>{500, 800, 1000}, "old snapshots go, and a newer one that the pair has not heard of stays");
    expect(f.logs() == from_to(5 - keep, 12), keep ? "so much of the log stays for other readers" : "the log goes up to where the older snapshot needs it");
    shelf.reads = 6;
    shelf.keep_only({800, 1000});
    expect(f.logs() == from_to(6 - keep, 12), "what our own repair service still reads stays");
    shelf.reads = 12;
    {
      const Lock reader(f.dir, "", "", LOCK_SH);
      shelf.keep_only({800, 1000});
      expect(f.logs() == from_to(6 - keep, 12), "nothing goes while a new reader looks for its place");
    }
    shelf.keep_only({800, 1000});
    expect(f.logs() == from_to(8 - keep, 12), "and it goes after that");
  }
  Folder f;
  f.log(1), f.log(2);
  Shelf shelf(f.dir, 0);
  shelf.reads = 2;
  shelf.keep_only({0});
  expect(f.logs() == from_to(1, 2), "without a snapshot the whole log stays");
  return bad != 0;
} catch (const std::exception& e) {
  return printf("FAIL %s\n", e.what()), 1;
}
