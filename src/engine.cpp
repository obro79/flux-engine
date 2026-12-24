// Follows both logs, keeps every book and publishes the answers.
#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

static void append(int fd, const std::vector<Quote>& batch) {
  size_t n = batch.size() * sizeof(Quote);
  if (write(fd, batch.data(), n) != ssize_t(n)) fail("write audit");
}

int main(int argc, char** argv) try {
  Args args(argc, argv,
            {{"dir", ""}, {"audit-every", "1000"}, {"checkpoint", "yes"}, {"stats", ""}, {"stall-at", "0"}, {"stall-us", "0"},
             {"spin", "no"}, {"cpu", "-1"}});
  stop_on_signals();
  const std::string dir = args.str("dir");
  const u64 audit_every = u64(args.num("audit-every")), stall_at = u64(args.num("stall-at"));
  const i64 started = now_ns();
  auto state = std::make_unique<State>();
  std::array<checkpoint::Where, 2> where{};
  bool restored = args.str("checkpoint") == "yes" && checkpoint::load(dir + "/checkpoint", *state, where);
  if (!restored) *state = State{}, where = {};
  LogReader a(dir, 'A', where[0].index, where[0].offset, state->side[0].seq);
  LogReader b(dir, 'B', where[1].index, where[1].offset, state->side[1].seq);
  const u64 from = a.seq() + b.seq();
  std::array<LogReader*, 2> log{&a, &b};
  Shared<Board> board(dir + "/board", true);
  std::array<std::unique_ptr<Shared<Requests>>, 2> ask;
  for (size_t s = 0; s < 2; s++) ask[s] = std::make_unique<Shared<Requests>>(dir + "/" + char('A' + s) + ".requests", true);
  std::array<std::array<i64, kStreams>, 2> asked{};
  int audit = ::open((dir + "/audit").c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (audit < 0) fail("open audit");

  Status status{};
  Histogram arrival, sent;  // From the recorder's clock, and from the sender's schedule.
  struct Waiting {
    i64 t, sent;
  };
  std::vector<Waiting> waiting;
  std::vector<Quote> audited;
  std::future<void> saving;
  bool all = true;
  u32 dirty = 0;
  std::array<u8, kStreams> shown{};  // Which copy each market on the board is priced from.
  int idle = 0;
  const bool spin = args.str("spin") == "yes";
  if (spin) own_core(int(args.num("cpu")));

  while (!stopping) {
    size_t did = 0;
    waiting.clear();
    // Apply every waiting message before answering, up to a limit. When the
    // engine is behind it answers once for many messages. When it is not, this
    // is one message. No message is skipped: books need every update.
    for (size_t s = 0; s < 2; s++) {
      Rec r;
      const char* payload;
      for (int n = 0; n < 512 && log[s]->next(r, payload); n++, did++) {
        board->busy_seq.store(r.seq, std::memory_order_relaxed);
        board->busy_side.store(s, std::memory_order_relaxed);
        board->busy.store(now_ns(), std::memory_order_release);
        bool bad = false;
        int asset = state->apply(int(s), r, payload, &bad);
        if (stall_at && s == 0 && r.seq == stall_at) {  // A planted freeze, for testing.
          i64 until = now_ns() + args.num("stall-us") * 1000;
          while (now_ns() < until) {
          }
        }
        board->busy.store(0, std::memory_order_release);
        if (asset == kAssets) dirty = (1u << kAssets) - 1;
        // Silence sends no message to react to. Every tick, ask whether time alone
        // has made a price on the board unusable.
        if (r.kind == Tick)
          for (int i = 0; i < kStreams; i++)
            if (state->pick(i) != shown[size_t(i)]) dirty |= 1u << i % kAssets;
        if (asset < 0 || asset == kAssets) continue;
        status.merged += dirty >> asset & 1;
        dirty |= 1u << asset;
        if (!all && r.kind == Frame) waiting.push_back({r.t, r.sent});
      }
    }
    i64 now = now_ns();
    for (size_t s = 0; s < 2; s++) {
      auto& x = state->side[s];
      status.seq[s] = x.seq;
      status.updates[s] = x.updates;
      status.bad[s] = x.bad;
      status.last[s] = x.last;
      // A broken book cannot mend itself. Ask that recorder for a new snapshot,
      // but only once this engine has caught up and knows it is really broken.
      if (!did)
        for (size_t i = 0; i < kStreams; i++)
          if (x.book[i].src && !x.book[i].valid && !x.ended && now - x.last < kStale && now - asked[s][i] > 200'000'000)
            asked[s][i] = now, (*ask[s])->want[i].fetch_add(1, std::memory_order_relaxed);
    }
    for (int asset = 0; asset < kAssets; asset++) {
      if (!(dirty >> asset & 1)) continue;
      Quote q = state->quote(asset);
      board->quote[asset].write(q);
      for (int v = 0; v < kVenues; v++) shown[size_t(v * kAssets + asset)] = q.from[v];
      if (audit_every && ++status.published % audit_every == 0) audited.push_back(q);
    }
    dirty = 0;
    now = now_ns();
    for (auto& w : waiting) {
      arrival.add(now - w.t);
      if (w.sent) sent.add(now - w.sent);
    }
    status.at = now;
    if (all && !did && a.seq() + b.seq()) {
      all = false;
      status.ready = 1;
      // Staleness depends on both clocks, so refresh everything once on catching up.
      dirty = (1u << kAssets) - 1;
      fprintf(stderr, "engine: ready in %.1f ms after reading %llu records%s\n", double(now - started) / 1e6,
              (unsigned long long)(a.seq() + b.seq() - from), restored ? " past a checkpoint" : "");
    }
    board->status.write(status);
    // File writes can block, so another thread does them.
    if (!audited.empty() && (!saving.valid() || saving.wait_for(std::chrono::seconds(0)) == std::future_status::ready)) {
      if (saving.valid()) saving.get();
      saving = aside([audit, batch = std::exchange(audited, {})] { append(audit, batch); });
    }
    if (did)
      idle = 0;
    else if (++idle > 2000 && !spin)
      usleep(50);  // Quiet. Give the core back.
  }
  if (saving.valid()) saving.get();
  append(audit, audited);
  if (!args.str("stats").empty()) {
    FILE* f = fopen(args.str("stats").c_str(), "w");
    if (!f) fail("write stats");
    fprintf(f, "{\"published\":%llu,\"merged\":%llu,\"arrival_ns\":%s,\"sent_ns\":%s}\n", (unsigned long long)status.published,
            (unsigned long long)status.merged, arrival.json().c_str(), sent.json().c_str());
    fclose(f);
  }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "engine: %s\n", e.what());
  return 1;
}
