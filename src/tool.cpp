// Everything that is not on the live path: checkpoints, the freeze catcher,
// proofs over a finished run, and a view of the board.
#include <cinttypes>

#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

namespace {
// A second reader builds the same state and saves it. The engine never pauses
// to save anything.
int run_checkpoints(const Args& args) {
  const std::string dir = args.str("dir"), path = dir + "/checkpoint";
  auto state = std::make_unique<State>();
  std::array<checkpoint::Where, 2> where{};
  if (!checkpoint::load(path, *state, where)) *state = State{}, where = {};
  LogReader a(dir, 'A', where[0].index, where[0].offset, state->side[0].seq);
  LogReader b(dir, 'B', where[1].index, where[1].offset, state->side[1].seq);
  std::array<LogReader*, 2> log{&a, &b};
  i64 saved = now_ns();
  while (!stopping) {
    bool did = false;
    for (size_t s = 0; s < 2; s++) {
      Rec r;
      const char* payload;
      for (int n = 0; n < 4096 && log[s]->next(r, payload); n++) state->apply(int(s), r, payload), did = true;
    }
    if (now_ns() - saved > args.num("every-ms") * 1'000'000) {
      saved = now_ns();
      checkpoint::save(path, *state, {{{a.index(), a.offset()}, {b.index(), b.offset()}}});
    }
    if (!did) usleep(1000);
  }
  return 0;
}

// Watches the engine from outside. A frozen program cannot report itself.
int run_watch(const Args& args) {
  Shared<Board> board(args.str("dir") + "/board", false);
  const i64 limit = args.num("over-us") * 1000;
  while (!stopping) {
    i64 since = board->busy.load(std::memory_order_acquire);
    if (!since || now_ns() - since < limit) continue;
    u64 seq = board->busy_seq.load(std::memory_order_relaxed), side = board->busy_side.load(std::memory_order_relaxed);
    // This program may itself have been paused between those reads. Look again.
    if (board->busy.load(std::memory_order_acquire) != since) continue;
    while (!stopping && board->busy.load(std::memory_order_acquire) == since) {
    }
    printf("{\"log\":\"%c\",\"record\":%" PRIu64 ",\"stuck_us\":%.1f}\n", char('A' + side), seq, double(now_ns() - since) / 1e3);
    fflush(stdout);
  }
  return 0;
}

// Reads every record of both logs, a few at a time from each in arrival order.
template <class F>
void merge(const std::string& dir, F&& f) {
  LogReader a(dir, 'A'), b(dir, 'B');
  std::array<LogReader*, 2> log{&a, &b};
  Rec r[2];
  const char* p[2];
  bool have[2] = {a.next(r[0], p[0]), b.next(r[1], p[1])};
  while (have[0] || have[1]) {
    size_t s = !have[0] || (have[1] && r[1].t < r[0].t);
    f(int(s), r[s], p[s]);
    have[s] = log[s]->next(r[s], p[s]);
  }
}

void print_books(const State& state) {
  printf("\"books\":[");
  bool first = true;
  for (int i = 0; i < kStreams; i++) {
    int from = state.pick(i);
    if (from == 2) continue;
    const Book& b = state.side[size_t(from)].book[size_t(i)];
    printf("%s{\"stream\":%d,\"src\":%" PRIu64, first ? "" : ",", i, b.src);
    first = false;
    for (int s = 0; s < 2; s++) {
      printf(",\"%s\":[", s ? "asks" : "bids");
      for (size_t k = 0; k < 25 && k < b.side[s].size(); k++) {
        const Level& l = b.side[s][b.side[s].size() - 1 - k];
        printf("%s[%" PRId64 ",%" PRId64 "]", k ? "," : "", l.price, l.size);
      }
      printf("]");
    }
    printf("}");
  }
  printf("]");
}

// Reads the whole run again from the start. Checks that every audited answer
// comes out identical, and that no message is missing from both logs.
int run_verify(const Args& args) {
  const std::string dir = args.str("dir");
  std::vector<Quote> audit;
  if (FILE* f = fopen((dir + "/audit").c_str(), "rb")) {
    for (Quote q; fread(&q, sizeof q, 1, f) == 1;) audit.push_back(q);
    fclose(f);
  }
  u64 answers = 0, wrong = 0;
  {
    std::unique_ptr<State> state;
    std::array<std::unique_ptr<LogReader>, 2> log;
    for (const Quote& q : audit) {
      // A restarted engine answers again from an earlier point. Start over for it.
      if (!state || state->side[0].seq > q.pos[0] || state->side[1].seq > q.pos[1]) {
        state = std::make_unique<State>();
        log = {std::make_unique<LogReader>(dir, 'A'), std::make_unique<LogReader>(dir, 'B')};
      }
      for (size_t s = 0; s < 2; s++) {
        Rec r;
        const char* payload;
        while (state->side[s].seq < q.pos[s] && log[s]->next(r, payload)) state->apply(int(s), r, payload);
      }
      answers++;
      Quote again = state->quote(q.asset);
      wrong += again != q;
    }
  }
  auto state = std::make_unique<State>();
  std::array<std::vector<bool>, kStreams> got;
  std::array<std::array<u64, 2>, kStreams> top{};
  std::array<u64, 2> only{}, frames{};
  u64 made = 0;
  std::array<std::array<std::vector<bool>, kStreams>, 2> by;
  merge(dir, [&](int s, const Rec& r, const char* payload) {
    state->apply(s, r, payload);
    if (r.kind == End) made = r.src;  // The only proof that the last messages arrived.
    if (r.kind != Frame || !r.src || r.stream >= kStreams) return;
    auto& v = by[size_t(s)][r.stream];
    if (v.size() <= r.src) v.resize(r.src * 2);
    frames[size_t(s)]++;
    v[r.src] = true;
    top[r.stream][0] = std::max(top[r.stream][0], r.src);
  });
  u64 sent = 0, missing = 0;
  for (size_t i = 0; i < kStreams; i++)
    for (u64 n = 1; n <= top[i][0]; n++) {
      bool a = n < by[0][i].size() && by[0][i][n], b = n < by[1][i].size() && by[1][i][n];
      sent++;
      missing += !a && !b;
      only[0] += a && !b;
      only[1] += b && !a;
    }
  if (made > sent) missing += made - sent;
  printf("{\"answers_checked\":%" PRIu64 ",\"answers_wrong\":%" PRIu64 ",\"messages\":%" PRIu64 ",\"missing\":%" PRIu64
         ",\"only_a\":%" PRIu64 ",\"only_b\":%" PRIu64 ",\"broken_a\":%" PRIu64 ",\"broken_b\":%" PRIu64 ",",
         answers, wrong, sent, missing, only[0], only[1], state->side[0].bad, state->side[1].bad);
  print_books(*state);
  printf("}\n");
  return wrong || missing;
}

// Raw engine speed on a finished log: read, check, apply, and answer.
int run_bench(const Args& args) {
  for (int round = 0; round < 5; round++) {
    for (bool answer : {false, true}) {
      auto state = std::make_unique<State>();
      LogReader log(args.str("dir"), 'A');
      Rec r;
      const char* payload;
      u64 n = 0, bytes = 0, check = 0;
      i64 t = now_ns();
      while (log.next(r, payload)) {
        int asset = state->apply(0, r, payload);
        if (answer && asset >= 0 && asset < kAssets) check ^= u64(state->quote(asset).buy_cost);
        n++;
        bytes += record_size(r.len);
      }
      double s = double(now_ns() - t) / 1e9;
      printf("{\"answer_every_message\":%s,\"records\":%" PRIu64 ",\"updates\":%" PRIu64 ",\"broken\":%" PRIu64
             ",\"per_second\":%.0f,\"ns_each\":%.1f,\"mb_per_second\":%.0f,\"check\":%" PRIu64 "}\n",
             answer ? "true" : "false", n, state->side[0].updates, state->side[0].bad, double(n) / s, s / double(n) * 1e9,
             double(bytes) / s / 1e6, check);
    }
  }
  return 0;
}

int run_view(const Args& args) {
  Shared<Board> board(args.str("dir") + "/board", false);
  Status s{};
  board->status.read(s);
  printf("{\"seq\":[%" PRIu64 ",%" PRIu64 "],\"broken\":[%" PRIu64 ",%" PRIu64 "],\"published\":%" PRIu64
         ",\"ready\":%" PRIu64 ",\"engine_age_ms\":%.3f,\"feed_age_ms\":%.3f,\"quotes\":[",
         s.seq[0], s.seq[1], s.bad[0], s.bad[1], s.published, s.ready, double(now_ns() - s.at) / 1e6,
         double(now_ns() - std::max(s.last[0], s.last[1])) / 1e6);
  for (int i = 0; i < kAssets; i++) {
    Quote q{};
    board->quote[i].read(q);
    printf("%s{\"asset\":\"%s\",\"bid\":%.8f,\"ask\":%.8f,\"buy_cost\":%.8f,\"venues\":%d,\"from\":[%d,%d,%d,%d]}", i ? "," : "",
           kAssetName[size_t(i)], double(q.bid) / 1e8, double(q.ask) / 1e8, double(q.buy_cost) / 1e8, q.venues, q.from[0],
           q.from[1], q.from[2], q.from[3]);
  }
  printf("]}\n");
  return 0;
}
}  // namespace

int main(int argc, char** argv) try {
  std::string what = argc > 1 ? argv[1] : "";
  Args args(argc - 1, argv + 1, {{"dir", ""}, {"every-ms", "1000"}, {"over-us", "100"}});
  stop_on_signals();
  if (what == "checkpoint") return run_checkpoints(args);
  if (what == "watch") return run_watch(args);
  if (what == "verify") return run_verify(args);
  if (what == "bench") return run_bench(args);
  if (what == "view") return run_view(args);
  fprintf(stderr, "usage: flux-tool checkpoint|watch|verify|bench|view --dir DIR\n");
  return 2;
} catch (const std::exception& e) {
  fprintf(stderr, "flux-tool: %s\n", e.what());
  return 1;
}
