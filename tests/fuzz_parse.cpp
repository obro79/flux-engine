// Any text as messages from an exchange. The first character picks the exchange and
// the market, and each line after it is a message. The line "-" is a new connection.
//
// What must hold after every message:
//   - a book that may be used has both sides, is in order, is not crossed
//   - a message the exchange could have sent means the same to the slow reader:
//     the same answer, and the same book to the last digit
#include <algorithm>
#include <vector>

#include "fuzz_help.hpp"
#include "fuzz_slow.hpp"
using namespace flux;

namespace {
void compare(const Book& b, const slow::Market& m) {
  MUST(b.valid == m.valid && b.next == m.next && b.stamp == m.stamp && b.channel == m.channel);
  if (!b.valid) return;
  for (size_t s = 0; s < 2; s++) {
    std::vector<Level> want;
    for (auto& [price, x] : m.side[s]) want.push_back({price, x.size});
    if (s) std::reverse(want.begin(), want.end());  // The best comes last.
    MUST(b.side[s] == want);
  }
}
// After a message only the quick reader has an opinion on, go on from its book.
void copy(const Book& b, slow::Market& m) {
  m.valid = b.valid, m.next = b.next, m.stamp = b.stamp, m.channel = b.channel;
  m.places = std::to_string(b.pdec) + ' ' + std::to_string(b.qdec) + ' ';
  for (size_t s = 0; s < 2; s++) {
    m.side[s].clear();
    for (const Level& l : b.side[s])
      m.side[s][l.price] = {l.size, std::to_string(l.price / kPow[size_t(8 - b.pdec)]) + std::to_string(l.size / kPow[size_t(8 - b.qdec)])};
  }
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  std::string_view rest(reinterpret_cast<const char*>(data), size);
  const u8 pick = size ? data[0] : 0, venue = pick % kVenues, asset = pick / kVenues % kAssets;  // '0' to '3' are the four exchanges, and BTC.
  Book book;
  slow::Market market;
  for (rest.remove_prefix(std::min(rest.size(), std::min(rest.find('\n'), rest.size()) + 1)); !rest.empty();) {
    std::string text(rest.substr(0, rest.find('\n')));
    rest.remove_prefix(std::min(rest.size(), text.size() + 1));
    if (text == "-") {
      book = {}, market = {};
      continue;
    }
    bool clear = true;
    Result want{};
    try {
      std::string_view all = text;
      slow::Json m = slow::read(all);
      slow::clear(all.empty());
      want = market.apply(venue, m, kAssetName[asset]);
    } catch (const slow::Unclear&) {
      clear = false;
    }
    // No fuzzer guesses a checksum. So "0" means the right one, which the slow reader knows.
    if (size_t at = text.find("\"checksum\":0,"); clear && !market.checksum.empty() && at != std::string::npos) text.replace(at + 11, 1, market.checksum);

    Rec r{};
    r.len = u32(text.size()), r.stream = u16(venue * kAssets + asset), r.kind = Frame, r.fmt = venue;
    const std::vector<char> exact(text.begin(), text.end());  // So that one byte too far is noticed.
    const Result got = apply(book, r, exact.data());
    MUST(got != Result::Updated || book.valid);
    MUST(got != Result::Bad || !book.valid);
    if (book.valid) {
      MUST(book.sane());
      for (int s = 0; s < 2; s++)
        for (size_t i = 0; i < book.side[s].size(); i++) MUST(book.side[s][i].size > 0 && (!i || Book::better(s, book.side[s][i].price, book.side[s][i - 1].price)));
    }
    if (!clear) {
      copy(book, market);
      continue;
    }
    MUST(got == want);
    compare(book, market);
  }
  return 0;
}
