// Watches one coin of a running engine from outside, for the live page.
//
//   look --dir DIR --coin 0
//
// It reads each answer from the board, as any trading program would. Then it takes
// the same records from the two logs, works the answer out again and compares the two.
// So a price it prints is one that two programs agree on. If they differ it prints no
// cost, and counts it. It prints a line every 100 ms, and nothing else ever waits for it.
//
// The delay runs from when the exchange meant to send a message to when an answer
// that used it was read here. Looking without a rest would cost a whole core. So it
// looks that way only for the first 25 ms of each tenth of a second, and measures the
// messages that were due in the first 20 ms of it. Only the time when a message was due
// decides that. So a slow answer still counts, however late it comes. One that comes
// while this rests looks a little slower than it was, never faster.
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <memory>
#include <vector>

#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

namespace {
constexpr i64 kLine = 100'000'000, kMeasured = 20'000'000, kWatched = 25'000'000;

struct Answered {
  i64 sent, seen;
  int from;       // The recorder whose copy the answer used.
  bool measured;  // It was due while this looks without a rest.
};

class Follower {
  const int coin_;
  const i64 began_ = now_ns();  // Older messages were answered before anybody looked.
  std::unique_ptr<State> state_;
  std::array<Checked, 2> log_;
  std::array<u64, kVenues> newest_{};  // The last message of each market that was answered.

 public:
  u64 checked = 0, wrong = 0;
  Quote quote{};  // The last answer that was checked.
  bool agreed = false;  // It came out the same.

  // Starts from a saved state and how far that had read each log.
  Follower(const std::string& dir, int coin, std::unique_ptr<State> state, const std::array<Place, 2>& at)
      : coin_(coin), state_(std::move(state)), log_{Checked(dir, 0, at[0]), Checked(dir, 1, at[1])} {
    for (size_t v = 0; v < kVenues; v++)
      for (const Side& x : state_->side) newest_[v] = std::max(newest_[v], x.book[v * kAssets + size_t(coin)].src);
  }
  const Book& book(size_t s, int venue) const { return state_->side[s].book[size_t(venue * kAssets + coin_)]; }

  // Goes to where both logs were when this answer was made, and checks it.
  void check(const Quote& q, i64 seen, std::vector<Answered>& out) {
    for (size_t s = 0; s < 2; s++)
      if (state_->side[s].seq > q.pos[s] && q.pos[s]) return;  // The checkpoint was made after this answer. The next will do.
    for (size_t s = 0; s < 2; s++) {
      if (!q.pos[s]) state_->side[s] = Side{};  // The engine gave this log up.
      Rec r;
      const char* payload;
      while (state_->side[s].seq < q.pos[s]) {
        if (!log_[s].next(r, payload, 1u << coin_)) throw std::runtime_error("an answer names a record that is not there. " + log_[s].wrong);
        state_->apply(int(s), r, payload);
        if (!payload || r.kind != Frame || r.stream >= kStreams) continue;
        const size_t v = r.stream / kAssets;
        if (r.src <= newest_[v]) continue;  // The other copy was first.
        newest_[v] = r.src;
        out.push_back({r.sent, seen, q.from[v], r.sent >= began_ && r.sent % kLine < kMeasured});
      }
    }
    checked++;
      agreed = state_->quote(coin_, q.fee) == q;
      wrong += !agreed;
    quote = q;
  }
};

void print(const Board& board, const Follower& f, const std::vector<Answered>& answers) {
  const i64 now = now_ns();
  i64 beat = now;  // The slowest worker's.
  bool ready = true;
  for (size_t i = 0; i < board.workers; i++) {
    Status s{};
    if (!board.worker[i].status.read(s)) ready = false;
    beat = std::min(beat, s.at), ready &= s.ready != 0;
  }
  const Quote& q = f.quote;
  printf("{\"at\":%" PRId64 ",\"beat\":%" PRId64 ",\"ready\":%s,\"checked\":%" PRIu64 ",\"wrong\":%" PRIu64 ",\"cost\":%" PRId64 ",\"filled\":%" PRId64 ",\"order\":%" PRId64 ",\"venues\":[", now, beat,
         ready ? "true" : "false", f.checked, f.wrong, q.buy_cost, f.agreed ? q.buy_filled : 0, kOrder[q.asset]);
  for (int v = 0; v < kVenues; v++) {
    const int from = f.checked ? q.from[v] : 2;
    if (v) printf(",");
    if (from == 2) printf("null");
    else printf("[%d,%" PRId64 ",%" PRId64 "]", from, f.book(size_t(from), v).best(0).price, f.book(size_t(from), v).best(1).price);
  }
  printf("],\"answers\":[");
  const char* comma = "";
  for (auto& a : answers) printf("%s[%" PRId64 ",%" PRId64 ",%d,%d]", comma, a.sent, a.seen, a.from, a.measured), comma = ",";
  printf("]}\n");
  fflush(stdout);
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"dir", ""}, {"coin", "0"}});
  stop_on_signals();
  const int coin = int(args.num("coin"));
  if (coin < 0 || coin >= kAssets) throw std::runtime_error("--coin is 0 to 11");
  const Shared<Board> board(args.str("dir") + "/board", false);
  auto state = std::make_unique<State>();
  std::array<Place, 2> at{};
  checkpoint::restore(args.str("dir"), *state, at);
  Follower follower(args.str("dir"), coin, std::move(state), at);
  std::vector<Answered> answers;
  Quote last{};
  for (i64 printed = 0; !stopping;) {
    Quote q;
    if (board->quote[coin].read(q) && q != last) {
      const i64 seen = now_ns();
      last = q;
      follower.check(q, seen, answers);
    }
    const i64 now = now_ns();
    if (now % kLine < kWatched) continue;
    if (now / kLine != printed) {
      print(*board, follower, answers);
      answers.clear();
      printed = now / kLine;
    } else {
      usleep(100);
    }
  }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "look: %s\n", e.what());
  return 1;
}
