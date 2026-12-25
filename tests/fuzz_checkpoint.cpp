// Any bytes as a checkpoint file.
//
// The input: a byte of choices, then either the whole file, or changes to a real
// checkpoint, because a file of the right shape is 7,000 bytes that nobody guesses.
// With choice 1 the checksum at the end is made right again.
//
// What must hold: the file is refused and nothing was changed, or it was used from
// the first byte to the last. Then saving gives the same file again, and every book
// that says it may be used can be priced.
#include "fuzz_disk.hpp"
#include "fuzz_help.hpp"
using namespace flux;

namespace {
using Places = std::array<Place, 2>;
std::string saved(const fuzz::Folder& dir, const State& s, const Places& at) {
  checkpoint::save(dir.path + "/again", s, at);
  return fuzz::slurp(dir.path + "/again");
}
void made_up(State& s) {
  for (size_t i = 0; i < 4; i++) {
    Side& x = s.side[i % 2];
    x.seq = 7, x.head = 8, x.updates = 9, x.last = 10, x.boot = 11, x.ended = true;
    Book& b = x.book[i * 13];
    b.valid = i != 3, b.next = 5, b.stamp = 6, b.pdec = 1, b.qdec = 8;
    b.side[0] = {{98 * kOne, 3}, {99 * kOne, 4}}, b.side[1] = {{102 * kOne, 3}, {101 * kOne, 4}};
  }
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  static fuzz::Folder dir("checkpoint");
  Input in(data, size);
  const u8 choice = in.number();
  std::string file(in.left);
  if (choice & 2) {
    State real;
    made_up(real);
    file = saved(dir, real, {{{1, 48, 7, 8}, {2, 96, 7, 8}}});
    while (!in.left.empty()) {
      const u8 what = in.number();
      const size_t at = in.number<u16>() % (file.size() + 1), n = what / 4;
      if (what % 4 == 0) file.erase(at, n * 8);
      else if (what % 4 == 1) file.insert(at, in.bytes(n));
      else if (what % 4 == 2) file.replace(at, n, in.bytes(n));
      else file.resize(at);
    }
  }
  if (choice & 1 && file.size() >= 8) {
    const u64 sum = crc32(file.data(), file.size() - 8);
    memcpy(file.data() + file.size() - 8, &sum, 8);
  }
  const std::string path = dir.path + "/checkpoint";
  fuzz::spill(path, file);

  State s;
  Places at{};
  made_up(s);
  const std::string before = saved(dir, s, at);
  const bool used = checkpoint::load(path, s, at);
  MUST(saved(dir, s, at) == (used ? file : before));
  for (auto& x : s.side)
    for (auto& b : x.book) MUST(!b.valid || b.sane());
  return 0;
}
