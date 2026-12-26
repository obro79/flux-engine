// What a machine of the exchange deletes (src/safe_files.hpp), on real files: old parts of the
// released log and old snapshots. Too little fills the disk, too much and a start is not possible.
// And whether it notices that its released log says something else than its journal.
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
// A copy that has just started with these records in its journal.
struct Started : World {
  pair::Pair node{0, {}};
  explicit Started(const std::vector<i64>& times) {
    pair::State s;
    s.whose = 0;
    std::string journal = pair::stored_form(pair::kState, pair::bytes_of(s));
    for (u64 i = 0; i < times.size(); i++) {
      Rec r{};
      r.len = 8, r.kind = Frame, r.t = times[i];
      const std::string data = std::string(bytes(r)) + "contents";
      journal += pair::stored_form(i + 1, std::string(pair::bytes_of(pair::EntryHead{1, i + 1, pair::kFirstClient, u32(data.size())})) + data);
    }
    node.start(*this, journal);
  }
  i64 now() override { return 1; }
  void send(NodeId, std::string_view) override {}
  void wake_at(i64) override {}
  void append(std::string_view) override {}
  void flush() override {}
};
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

  Folder g;
  const Started before({100, 200, 300}), same({100, 200, 300, 400}), other({100, 200, 301});
  {
    LogWriter log(g.dir, 'R', 1 << 16);
    while (log.seq() < 3) pair::add_released(log, before.node);
  }
  auto starts_again = [&](const Started& s, u64 happened) {
    pair::Ahead ahead(g.dir, {}, 3);
    try {
      for (u64 i = 0; i <= happened; i++) ahead.look(s.node, i);
    } catch (const StartAgain&) {
      return true;
    }
    return false;
  };
  expect(!starts_again(same, 4), "a released log that was ahead is right");
  expect(!starts_again(other, 2) && starts_again(other, 3), "another record came in the place of one that was released");
  return bad != 0;
} catch (const std::exception& e) {
  return printf("FAIL %s\n", e.what()), 1;
}
