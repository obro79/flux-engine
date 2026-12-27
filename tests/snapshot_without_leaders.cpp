// FAILS, and is meant to until src/pair.hpp is changed. Found by build/fuzz_pair on December 27, 2026:
//
//   base64 -d <<< AQUqAAEAAAAAAAA40tLS0tLS0tLS0tIDAANvbmUCDQMBAXgAFAsDAPwp > x && build/fuzz_pair x
//
// A snapshot message says who led since record 1 (its Reigns). Pair::given() takes one that says nothing of
// that. It throws away its own log, stores a journal without that list, and starts again. That start refuses the
// journal, as one "from an older version", so this machine can never start again without a new disk.
// No honest machine sends such a message, and no other version gets past the first word of a
// connection. But other messages of that kind are passed over, and this one should be too:
// a snapshot of records up to `seq` > 0 needs at least one Reign, or it is not taken.
//
//   make build/snapshot_without_leaders && build/snapshot_without_leaders
#include <map>
#include <memory>

#include "pair.hpp"
using namespace flux;
using namespace flux::pair;

namespace {
// One copy, with a disk that never fails and a line on which nobody listens.
struct Alone : World {
  std::string disk;
  std::map<u64, std::string> apart;
  std::unique_ptr<Pair> node;
  i64 now() override { return 1; }
  void send(NodeId, std::string_view) override {}
  void wake_at(i64) override {}
  void append(std::string_view r) override { disk += r; }
  void flush() override {}
  void append_part(std::string_view r) override { disk = r; }
  void keep(u64 n, std::string_view all) override { apart[n] = all; }
  std::string kept(u64 n, size_t from, size_t most) override { return apart.count(n) && from < apart[n].size() ? apart[n].substr(from, most) : ""; }
  void start() {
    node = std::make_unique<Pair>(1, Config{});
    node->start(*this, std::string(disk));
  }
};

// What the machine says when it has got a snapshot of 5 records with these Reigns, and is started again.
std::string after_a_snapshot(const std::vector<Reign>& reigns) try {
  Alone x;
  x.start();
  const std::string whole = "all that was worked out from 5 records";
  Msg m{};
  m.kind = Say::Snapshot, m.term = m.seq_term = 1, m.seq = 5;
  std::string all(bytes_of(m));
  all.append(bytes_of(Piece{{5, 1, whole.size(), crc32(whole.data(), whole.size()), 7, 0, u32(reigns.size())}, 0}));
  for (auto& r : reigns) all.append(bytes_of(r));
  try {
    x.node->receive(x, 0, all.append(whole));
  } catch (const StartAgain&) {
  }
  x.start();
  return x.node->begin() == 5 ? "it has it" : "it goes on without it";
} catch (const std::exception& e) {
  return std::string("it can not start again: ") + e.what();
}
}  // namespace

int main() {
  int bad = 0;
  auto expect = [&](const std::string& said, const std::string& want, const char* what) {
    printf("%s %s: %s\n", said == want ? "ok  " : "FAIL", what, said.c_str());
    bad += said != want;
  };
  expect(after_a_snapshot({{1, 1, 3, 0}}), "it has it", "a snapshot that says who led");
  expect(after_a_snapshot({}), "it goes on without it", "a snapshot that does not say who led is not taken");
  return bad != 0;
}
