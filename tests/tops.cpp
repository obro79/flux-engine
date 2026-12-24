// Prints a fingerprint of every book after every update, and the routed cost
// now and then, for tests/parity.mjs to compare with Flux's browser code.
#include <cinttypes>

#include "engine.hpp"
using namespace flux;

int main(int argc, char** argv) {
  if (argc != 2) return 2;
  auto state = std::make_unique<State>();
  LogReader log(argv[1], 'A');
  Rec r;
  const char* payload;
  std::array<u32, kStreams> hash{};
  std::array<u64, kStreams> updates{};
  u64 n = 0;
  auto mix = [](u32& h, i64 v) {
    h = (h ^ u32(v % 1000000007)) * 16777619u;
  };
  while (log.next(r, payload)) {
    bool bad = false;
    int asset = state->apply(0, r, payload, &bad);
    if (bad) printf("broken %u %" PRIu64 "\n", r.stream, r.seq);
    if (bad || asset < 0) continue;
    const Book& b = state->side[0].book[r.stream];
    updates[r.stream]++;
    for (int s = 0; s < 2; s++)
      for (size_t k = 0; k < 25 && k < b.side[s].size(); k++) {
        const Level& l = b.side[s][b.side[s].size() - 1 - k];
        mix(hash[r.stream], l.price);
        mix(hash[r.stream], l.size);
      }
    if (++n % 997) continue;
    std::array<const Book*, kVenues> books{};
    for (int v = 0; v < kVenues; v++)
      if (auto& x = state->side[0].book[size_t(v * kAssets + asset)]; x.valid) books[size_t(v)] = &x;
    for (int s : {1, 0}) {
      i64 cost, filled;
      State::route(books, s, kOrder[size_t(asset)] * kOne, cost, filled, {25, 25, 25, 25});
      printf("route %" PRIu64 " %d %.3f %.6f\n", n, s, double(cost) / 1e8, double(filled) / 1e8);
    }
  }
  for (int i = 0; i < kStreams; i++) printf("book %d %" PRIu64 " %u\n", i, updates[size_t(i)], hash[size_t(i)]);
}
