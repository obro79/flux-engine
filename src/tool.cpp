// Everything that is not on the live path: checkpoints, the freeze catcher,
// proofs over a finished run, and a view of the board.
#include <cinttypes>

#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

namespace {
// A second reader builds the same state and saves it. The engine never pauses
// to save anything. If a log is damaged it stops, and the last good one stays.
int run_checkpoints(const Args& args) {
  const std::string dir = args.str("dir");
  Lock only(dir, "checkpoint", "another checkpoint program owns this directory");
  auto state = std::make_unique<State>();
  std::array<Place, 2> at{};
  checkpoint::restore(dir, *state, at);
  LogReader a(dir, 'A', at[0]), b(dir, 'B', at[1]);
  std::array<LogReader*, 2> log{&a, &b};
  i64 saved = now_ns();
  std::string said;
  while (!stopping) {
    bool did = false;
    for (size_t s = 0; s < 2; s++) {
      Rec r;
      const char* payload;
      for (int n = 0; n < 4096 && log[s]->next(r, payload); n++) state->apply(int(s), r, payload), did = true;
    }
    if (now_ns() - saved > args.num("every-ms") * 1'000'000) {
      saved = now_ns();
      try {
        checkpoint::save(dir + "/checkpoint", *state, {a.place(), b.place()});
        said.clear();
      } catch (const std::exception& e) {  // Perhaps a full disk. The old one is still good, so try again next time.
        if (said != e.what()) fprintf(stderr, "checkpoint: %s. Will keep trying\n", e.what());
        said = e.what();
      }
    }
    if (!did) usleep(1000);
  }
  return 0;
}

// Deletes the log files that the checkpoint makes unnecessary. That checkpoint is
// kept as the new beginning of the logs, which is where a replay, or an engine
// whose checkpoint does not fit, then starts. It is kept as a second name for the
// same file, because a disk that needs pruning may have no room for a copy.
int run_prune(const Args& args) {
  const std::string dir = args.str("dir"), next = dir + "/base.next";
  Lock only(dir, "prune", "another prune is running");
  unlink(next.c_str());
  if (link((dir + "/checkpoint").c_str(), next.c_str())) fail("nothing was deleted, because there is no checkpoint to start from");
  auto state = std::make_unique<State>();
  std::array<Place, 2> at{};
  if (!checkpoint::load(next, *state, at)) errno = 0, fail("nothing was deleted, because the checkpoint is damaged");
  for (size_t s = 0; s < 2; s++) {
    if (!checkpoint::fits(dir, s, at[s])) errno = 0, fail(std::string("nothing was deleted, because the checkpoint does not fit log ") + char('A' + s));
    // The record that proves the new beginning must outlive a power cut.
    sync_disk(map_log(log_path(dir, char('A' + s), at[s].file)).fd());
  }
  if (rename(next.c_str(), (dir + "/base").c_str())) fail("nothing was deleted, because the checkpoint could not be kept");
  u64 deleted = 0, bytes = 0;
  for (size_t s = 0; s < 2; s++)
    for (u64 file : log_files(dir, char('A' + s))) {
      if (file >= at[s].file) break;
      const auto path = log_path(dir, char('A' + s), file);
      bytes += std::filesystem::file_size(path);
      std::filesystem::remove(path);
      deleted++;
    }
  printf("{\"deleted\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"starts_after\":[%" PRIu64 ",%" PRIu64 "]}\n", deleted, bytes, at[0].seq, at[1].seq);
  return 0;
}

// Watches the engine from outside. A frozen program cannot report itself.
int run_watch(const Args& args) {
  Shared<Board> board(args.str("dir") + "/board", false);
  const i64 limit = args.num("over-us") * 1000;
  struct Stuck {
    i64 since;  // Zero if this worker is not stuck.
    u64 seq, side;
  };
  std::array<Stuck, kAssets> stuck{};
  // One look at each worker per turn, so one long freeze cannot hide another.
  for (i64 turn = now_ns(), before; !stopping;) {
    // The system can pause this program too, and then a freeze can pass unseen.
    // Say so, rather than let silence look like good news.
    before = std::exchange(turn, now_ns());
    if (turn - before > limit) printf("{\"watcher_paused_us\":%.1f}\n", double(turn - before) / 1e3), fflush(stdout);
    for (size_t i = 0; i < board->workers.load(std::memory_order_relaxed); i++) {
      const Worker& w = board->worker[i];
      Stuck& x = stuck[i];
      i64 since = w.busy.load(std::memory_order_acquire);
      if (x.since && since != x.since) {
        printf("{\"worker\":%zu,\"log\":\"%c\",\"record\":%" PRIu64 ",\"stuck_us\":%.1f}\n", i, char('A' + x.side), x.seq,
               double(now_ns() - x.since) / 1e3);
        fflush(stdout);
        x.since = 0;
      }
      if (x.since || !since || now_ns() - since < limit) continue;
      u64 seq = w.busy_seq.load(std::memory_order_relaxed), side = w.busy_side.load(std::memory_order_relaxed);
      // This program may itself have been paused between those reads. Look again.
      if (w.busy.load(std::memory_order_acquire) == since) x = {since, seq, side};
    }
  }
  return 0;
}

// Reads a log up to its end, or to the first thing wrong with it.
struct Checked {
  std::unique_ptr<LogReader> log;
  std::string wrong;
  Checked(const std::string& dir, size_t side, const Place& at) : log(std::make_unique<LogReader>(dir, char('A' + side), at)) {}
  bool next(Rec& r, const char*& payload, u32 mine = ~0u) {
    try {
      if (!wrong.empty()) return false;
      if (log->next(r, payload, mine)) return true;
      log->check_end();
    } catch (const std::exception& e) {
      wrong = e.what();
    }
    return false;
  }
};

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

// Reads the whole run again from the start, or from the base left by a prune.
// Checks that every audited answer comes out identical, and that no message is
// missing from both logs.
int run_verify(const Args& args) {
  const std::string dir = args.str("dir");
  std::vector<Quote> audit;
  if (FILE* f = fopen((dir + "/audit").c_str(), "rb")) {
    for (Quote q; fread(&q, sizeof q, 1, f) == 1;) audit.push_back(q);
    fclose(f);
  }
  State base;
  std::array<Place, 2> at{};
  checkpoint::restore(dir, base, at, false);
  u64 answers = 0, wrong = 0, too_old = 0;
  {
    // Workers run at their own pace, so only one asset's answers are in order.
    // Follow each asset by itself.
    struct Replay {
      State state;
      std::array<Checked, 2> log;
    };
    std::array<std::unique_ptr<Replay>, kAssets> replay;
    for (const Quote& q : audit) {
      // From before the logs were pruned. Position zero means it was made without that log.
      if ((q.pos[0] && q.pos[0] < at[0].seq) || (q.pos[1] && q.pos[1] < at[1].seq)) {
        too_old++;
        continue;
      }
      auto& now = replay.at(q.asset);
      auto fits = [&](size_t s) {
        const u64 seq = now->state.side[s].seq;
        return seq <= q.pos[s] && (!q.pos[s] || seq == now->log[s].log->seq());
      };
      // A restarted engine answers again from an earlier point. Start over for it.
      if (!now || !fits(0) || !fits(1)) {
        now.reset(new Replay{base, {Checked(dir, 0, at[0]), Checked(dir, 1, at[1])}});
        for (size_t s = 0; s < 2; s++)
          if (!q.pos[s]) now->state.side[s] = Side{};
      }
      for (size_t s = 0; s < 2; s++) {
        Rec r;
        const char* payload;
        while (now->state.side[s].seq < q.pos[s] && now->log[s].next(r, payload, 1u << q.asset)) now->state.apply(int(s), r, payload);
      }
      answers++;
      wrong += now->state.quote(q.asset) != q;
    }
  }
  auto state = std::make_unique<State>(base);
  std::array<Checked, 2> log{Checked(dir, 0, at[0]), Checked(dir, 1, at[1])};
  std::array<std::array<std::vector<bool>, kStreams>, 2> by;
  std::array<u64, kStreams> top{};
  u64 made = 0;
  // A little from each in turn. If they are still being written, reading one much
  // later than the other would make late messages look lost.
  for (size_t s = 0, idle = 0; idle < 2; s = 1 - s) {
    Rec r;
    const char* payload;
    int n = 0;
    for (; n < 1000 && log[s].next(r, payload); n++) {
      state->apply(int(s), r, payload);
      if (r.kind == End) made = r.src;  // The only proof that the last messages arrived.
      if (r.kind != Frame || !r.src || r.stream >= kStreams) continue;
      auto& v = by[s][r.stream];
      if (v.size() <= r.src) v.resize(r.src * 2);
      v[r.src] = true;
      top[r.stream] = std::max(top[r.stream], r.src);
    }
    idle = n ? 0 : idle + 1;
  }
  std::array<u64, 2> only{};
  u64 sent = 0, missing = 0;
  for (size_t i = 0; i < kStreams; i++) {
    // Pruned logs can only vouch for what came after the base.
    const u64 before = std::max(base.side[0].book[i].src, base.side[1].book[i].src);
    sent += before;
    for (u64 n = before + 1; n <= top[i]; n++) {
      bool a = n < by[0][i].size() && by[0][i][n], b = n < by[1][i].size() && by[1][i][n];
      sent++;
      missing += !a && !b;
      only[0] += a && !b;
      only[1] += b && !a;
    }
  }
  if (made > sent) missing += made - sent;
  const bool bad[2] = {!log[0].wrong.empty(), !log[1].wrong.empty()};
  for (size_t s = 0; s < 2; s++)
    if (bad[s]) fprintf(stderr, "%s. Nothing after that was checked\n", log[s].wrong.c_str());
  printf("{\"answers_checked\":%" PRIu64 ",\"answers_wrong\":%" PRIu64 ",\"answers_too_old\":%" PRIu64 ",\"messages\":%" PRIu64
         ",\"missing\":%" PRIu64 ",\"only_a\":%" PRIu64 ",\"only_b\":%" PRIu64 ",\"broken_a\":%" PRIu64 ",\"broken_b\":%" PRIu64
         ",\"damaged\":[%d,%d],",
         answers, wrong, too_old, sent, missing, only[0], only[1], state->side[0].bad, state->side[1].bad, bad[0], bad[1]);
  print_books(*state);
  printf("}\n");
  return wrong || missing || bad[0] || bad[1];
}

// Raw engine speed on a finished log: read, check, apply, and answer. Any number
// of threads must give the same `check`, which covers every answer.
int run_bench(const Args& args) {
  const auto mine = split(size_t(std::clamp<i64>(args.num("threads"), 1, kAssets)));
  for (int round = 0; round < 5; round++) {
    for (bool answer : {false, true}) {
      struct Part {
        u64 records = 0, updates = 0, bad = 0, bytes = 0, check = 0;
      };
      auto run = [&](u32 assets) {
        auto state = std::make_unique<State>();
        LogReader log(args.str("dir"), 'A');
        Rec r;
        const char* payload;
        Part p;
        while (log.next(r, payload, assets)) {
          int asset = state->apply(0, r, payload);
          if (answer && asset >= 0 && asset < kAssets) {
            Quote q = state->quote(asset);
            p.check += crc32(&q, sizeof q);  // Every byte of an answer. Adding does not depend on whose turn it was.
          }
          p.records++;
          p.bytes += record_size(r.len);
        }
        p.updates = state->side[0].updates, p.bad = state->side[0].bad;
        return p;
      };
      i64 t = now_ns();
      std::vector<std::future<Part>> parts;
      for (u32 assets : mine) parts.push_back(std::async(std::launch::async, run, assets));
      Part all;
      for (auto& f : parts) {
        Part p = f.get();
        all = {p.records, all.updates + p.updates, all.bad + p.bad, p.bytes, all.check + p.check};
      }
      double s = double(now_ns() - t) / 1e9;
      printf("{\"threads\":%zu,\"answer_every_message\":%s,\"records\":%" PRIu64 ",\"updates\":%" PRIu64 ",\"broken\":%" PRIu64
             ",\"per_second\":%.0f,\"ns_each\":%.1f,\"mb_per_second\":%.0f,\"check\":%" PRIu64 "}\n",
             mine.size(), answer ? "true" : "false", all.records, all.updates, all.bad, double(all.records) / s,
             s / double(all.records) * 1e9, double(all.bytes) / s / 1e6, all.check);
      fflush(stdout);
    }
  }
  return 0;
}

int run_view(const Args& args) {
  Shared<Board> board(args.str("dir") + "/board", false);
  // Every worker's status as one: the counts added up, and the slowest worker's
  // position and heartbeat. Ready means all of them are.
  // From an earlier start of the machine nothing in it means anything now, and
  // its times are from another clock.
  const bool now = board->boot == boot_number(args.str("dir"));
  Status s{};
  const size_t workers = std::min<size_t>(board->workers, kAssets);
  for (size_t i = 0; i < workers; i++) {
    Status w{};
    board->worker[i].status.read(w);
    if (!i) s = w;
    for (size_t k = 0; k < 2 && i; k++) {
      s.seq[k] = std::min(s.seq[k], w.seq[k]);
      s.last[k] = std::min(s.last[k], w.last[k]);
      s.bad[k] += w.bad[k];
    }
    for (size_t k = 0; k < 2; k++) s.gone[k] |= w.gone[k];
    if (i) s.published += w.published, s.at = std::min(s.at, w.at), s.ready &= w.ready;
  }
  if (!now) s.ready = 0, s.at = s.last[0] = s.last[1] = 0;
  printf("{\"workers\":%zu,\"seq\":[%" PRIu64 ",%" PRIu64 "],\"broken\":[%" PRIu64 ",%" PRIu64 "],\"damaged\":[%" PRIu64 ",%" PRIu64
         "],\"published\":%" PRIu64 ",\"unsaved\":%" PRIu64 ",\"ready\":%" PRIu64 ",\"engine_age_ms\":%.3f,\"feed_age_ms\":%.3f,\"quotes\":[",
         workers, s.seq[0], s.seq[1], s.bad[0], s.bad[1], s.gone[0], s.gone[1], s.published, s.unsaved, s.ready, double(now_ns() - s.at) / 1e6,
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
  Args args(argc - 1, argv + 1, {{"dir", ""}, {"every-ms", "1000"}, {"over-us", "100"}, {"threads", "1"}});
  stop_on_signals();
  if (what == "checkpoint") return run_checkpoints(args);
  if (what == "prune") return run_prune(args);
  if (what == "watch") return run_watch(args);
  if (what == "verify") return run_verify(args);
  if (what == "bench") return run_bench(args);
  if (what == "view") return run_view(args);
  fprintf(stderr, "usage: flux-tool checkpoint|prune|watch|verify|bench|view --dir DIR\n");
  return 2;
} catch (const std::exception& e) {
  fprintf(stderr, "flux-tool: %s\n", e.what());
  return 1;
}
