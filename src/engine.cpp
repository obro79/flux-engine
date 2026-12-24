// Follows both logs, keeps every book and publishes the answers.
//
// Each worker owns some of the assets. All of them walk every record in both
// logs, but check and apply only the payloads for their own. Nothing is handed
// from one worker to another, so there is no queue to fill and no lock to wait
// for, and each worker alone is a complete engine for its assets.
#include <mutex>

#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

namespace {
std::atomic<bool> stop = false;  // One worker failing stops them all.
std::atomic<size_t> ready = 0;

// Answers kept for checking later. Prices do not depend on it, so when the disk
// is full they go on without it, and the answers not saved are counted.
class Audit {
  int fd_;
  off_t end_;  // Always after a whole answer. Half of one would shift all the rest.
  std::mutex one_;

 public:
  std::atomic<u64> unsaved = 0;
  explicit Audit(const std::string& path) : fd_(::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644)) {
    if (fd_ < 0 || (end_ = lseek(fd_, 0, SEEK_END)) < 0) fail("open audit");
    if (off_t half = end_ % off_t(sizeof(Quote))) {
      fprintf(stderr, "engine: the audit file ended in half an answer, now removed\n");
      if (ftruncate(fd_, end_ -= half)) fail("trim audit");
    }
  }
  ~Audit() { close(fd_); }
  void append(const std::vector<Quote>& batch) {
    std::lock_guard hold(one_);
    size_t n = batch.size() * sizeof(Quote);
    if (pwrite(fd_, batch.data(), n, end_) == ssize_t(n)) return void(end_ += off_t(n));
    if (!unsaved.fetch_add(batch.size())) fprintf(stderr, "engine: cannot save answers: %s. Prices go on\n", strerror(errno));
    if (ftruncate(fd_, end_)) return;  // The next one is written over the half.
  }
};

struct Totals {
  u64 published = 0, merged = 0;
  Histogram arrival, sent;  // From the recorder's clock, and from the sender's schedule.
};

struct Job {
  const Args& args;
  Board& board;
  std::array<Requests*, 2> ask;
  Audit& audit;
  i64 boot;
  size_t me, workers;
  u32 mine;
  const Start& start;
  i64 started;
  Fees fee;
};

Totals work(const Job& job, std::unique_ptr<State> state) {
  const std::string dir = job.args.str("dir");
  const u64 audit_every = u64(job.args.num("audit-every")), stall_at = u64(job.args.num("stall-at"));
  std::array<Checked, 2> log{Checked(dir, 0, job.start.at[0]), Checked(dir, 1, job.start.at[1])};
  Worker& self = job.board.worker[job.me];
  std::array<std::array<i64, kStreams>, 2> asked{};
  Totals total;
  Status status{};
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
  const bool spin = job.args.yes("spin");
  const int cpu = int(job.args.num("cpu"));
  if (spin) own_core(cpu < 0 ? cpu : cpu + int(job.me));  // Each worker takes the next core.

  for (size_t s = 0; s < 2; s++) log[s].wrong = job.start.wrong[s];

  while (!stop.load(std::memory_order_relaxed)) {
    size_t did = 0;
    waiting.clear();
    // Apply every waiting message before answering, up to a limit. When the
    // engine is behind it answers once for many messages. When it is not, this
    // is one message. No message is skipped: books need every update.
    for (size_t s = 0; s < 2; s++) {
      Rec r;
      const char* payload;
      for (int n = 0; n < 512 && log[s].next(r, payload, job.mine); n++, did++) {
        if (!payload) {  // Another worker's. Only the position moves.
          state->apply(int(s), r, payload);
          continue;
        }
        self.busy_seq.store(r.seq, std::memory_order_relaxed);
        self.busy_side.store(s, std::memory_order_relaxed);
        self.busy.store(now_ns(), std::memory_order_release);
        int asset = state->apply(int(s), r, payload);
        if (stall_at && s == 0 && r.seq == stall_at) {  // A planted freeze, for testing.
          i64 until = now_ns() + job.args.num("stall-us") * 1000;
          while (now_ns() < until) {
          }
        }
        self.busy.store(0, std::memory_order_release);
        if (asset == kAssets) dirty = job.mine;
        // Silence sends no message to react to. Every tick, ask whether time alone
        // has made a price on the board unusable.
        if (r.kind == Tick)
          for (int i = 0; i < kStreams; i++)
            if (job.mine >> i % kAssets & 1 && state->pick(i) != shown[size_t(i)]) dirty |= 1u << i % kAssets;
        if (asset < 0 || asset == kAssets) continue;
        status.merged += dirty >> asset & 1;
        dirty |= 1u << asset;
        if (!all && r.kind == Frame) waiting.push_back({r.t, r.sent});
      }
      if (log[s].wrong.empty() || status.gone[s]) continue;
      // Go on without this log, exactly as if it had never been read: the answers
      // then say they used none of it, and a replay does the same. It stays that way
      // until the engine is restarted.
      fprintf(stderr, "engine: worker %zu goes on without log %c. %s\n", job.me, char('A' + s), log[s].wrong.c_str());
      state->side[s] = Side{};
      status.gone[s] = 1;
      dirty = job.mine;
      if (status.gone[0] && status.gone[1]) throw std::runtime_error("both logs are damaged");
    }
    i64 now = now_ns();
    for (size_t s = 0; s < 2; s++) {
      auto& x = state->side[s];
      status.seq[s] = x.seq;
      status.file[s] = status.gone[s] ? ~u64(0) : log[s].log.place().file;
      status.updates[s] = x.updates;
      status.bad[s] = x.bad;
      status.last[s] = x.boot == job.boot ? x.last : 0;  // A time from before the machine restarted says nothing.
      // A broken book cannot mend itself. Ask that recorder for a new snapshot,
      // but only once this worker has caught up and knows it is really broken.
      // Books it does not own have no `src` here, so exactly one worker asks.
      if (!did)
        for (size_t i = 0; i < kStreams; i++)
          if (x.book[i].src && !x.book[i].valid && !x.ended && now - x.last < kStale && now - asked[s][i] > 200'000'000)
            asked[s][i] = now, job.ask[s]->want[i].fetch_add(1, std::memory_order_relaxed);
    }
    for (int asset = 0; asset < kAssets; asset++) {
      if (!(dirty >> asset & 1)) continue;
      Quote q = state->quote(asset, job.fee);
      job.board.quote[asset].write(q);
      for (int v = 0; v < kVenues; v++) shown[size_t(v * kAssets + asset)] = q.from[v];
      // The first as well, so that an engine that gave only a few leaves its fees behind.
      if (audit_every && status.published++ % audit_every == 0) audited.push_back(q);
    }
    dirty = 0;
    now = now_ns();
    for (auto& w : waiting) {
      total.arrival.add(now - w.t);
      if (w.sent) total.sent.add(now - w.sent);
    }
    status.at = now;
    if (all && !did && status.seq[0] + status.seq[1]) {
      all = false;
      // Staleness depends on both clocks, so refresh everything once on catching up.
      dirty = job.mine;
      if (ready.fetch_add(1) + 1 == job.workers)
        fprintf(stderr, "engine: caught up in %.1f ms with %zu workers, after reading %llu records%s\n", double(now - job.started) / 1e6,
                job.workers, (unsigned long long)job.start.records, job.start.checkpoint ? " past a checkpoint" : "");
    }
    // Old prices still look like prices. If both recorders stopped, say so.
    status.ready = !all && !dirty && now - std::max(status.last[0], status.last[1]) <= kStale;
    status.unsaved = job.audit.unsaved;
    self.status.write(status);
    // File writes can block, so another thread does them.
    if (!audited.empty() && (!saving.valid() || saving.wait_for(std::chrono::seconds(0)) == std::future_status::ready)) {
      if (saving.valid()) saving.get();
      saving = aside([&audit = job.audit, batch = std::exchange(audited, {})] { audit.append(batch); });
    }
    if (did)
      idle = 0;
    else if (++idle > 2000 && !spin)
      usleep(50);  // Quiet. Give the core back.
  }
  if (saving.valid()) saving.get();
  job.audit.append(audited);
  total.published = status.published;
  total.merged = status.merged;
  return total;
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv,
            {{"dir", ""}, {"threads", "2"}, {"rebuild-threads", "2"}, {"audit-every", "1000"}, {"checkpoint", "yes"},
             {"stats", ""}, {"stall-at", "0"}, {"stall-us", "0"}, {"spin", "no"}, {"cpu", "-1"}, {"fees-ppm", "0,0,0,0"}});
  const Fees fee = read_fees(args.str("fees-ppm"));
  stop_on_signals();
  const i64 started = now_ns();
  const std::string dir = args.str("dir");
  const size_t workers = size_t(std::clamp<i64>(args.num("threads"), 1, kAssets));
  if (!args.yes("spin") && args.num("cpu") >= 0) fprintf(stderr, "--cpu is only used with --spin yes\n");
  // Prune looks at the board to see which files are still needed. So it may not run
  // between taking the engine's lock and saying here that all of them are.
  auto reading = std::make_unique<Lock>(dir, "", "", LOCK_SH);
  Lock only(dir, "engine", "another engine owns this directory");  // A board is only safe with one writer.
  Shared<Board> board(dir + "/board", true);
  // Say "not ready" before anything slow. The board may be a dead engine's.
  for (auto& w : board->worker) {
    Status s{};
    s.at = started;
    w.status.write(s);
    w.busy = 0;
  }
  board->workers = workers;
  reading.reset();
  board->boot = boot_number(dir);
  std::array<std::unique_ptr<Shared<Requests>>, 2> ask;
  for (size_t s = 0; s < 2; s++) ask[s] = std::make_unique<Shared<Requests>>(dir + "/" + char('A' + s) + ".requests", true);
  Audit audit(dir + "/audit");

  // Two threads a log leave cores for the recorders. Four rebuild 1.5 times as
  // fast, but made them up to 2 ms late.
  const auto start = rebuild(dir, args.yes("checkpoint"), size_t(std::clamp<i64>(args.num("rebuild-threads"), 1, kAssets)));

  std::vector<std::future<Totals>> running;
  auto mine = split(workers);
  for (size_t me = 0; me < workers; me++) {
    auto own = std::make_unique<State>();
    for (size_t s = 0; s < 2; s++) own->take(start->state, s, mine[me]);
    Job job{args, *board, {&**ask[0], &**ask[1]}, audit, board->boot, me, workers, mine[me], *start, started, fee};
    running.push_back(std::async(std::launch::async, [job, own = std::move(own)]() mutable {
      try {
        return work(job, std::move(own));
      } catch (...) {
        stop = true;
        throw;
      }
    }));
  }
  while (!stopping && !stop) usleep(1000);
  stop = true;
  // The prices stay on the board, so take back what vouches for them.
  for (size_t me = 0; me < workers; me++) {
    running[me].wait();
    Status s{};
    board->worker[me].status.read(s);
    s.ready = 0;
    board->worker[me].status.write(s);
  }
  Totals total;
  for (auto& r : running) {
    Totals t = r.get();
    total.published += t.published, total.merged += t.merged;
    total.arrival.add(t.arrival), total.sent.add(t.sent);
  }
  if (!args.str("stats").empty()) {
    FILE* f = fopen(args.str("stats").c_str(), "w");
    if (!f) fail("write stats");
    fprintf(f, "{\"published\":%llu,\"merged\":%llu,\"arrival_ns\":%s,\"sent_ns\":%s}\n", (unsigned long long)total.published,
            (unsigned long long)total.merged, total.arrival.json().c_str(), total.sent.json().c_str());
    fclose(f);
  }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "engine: %s\n", e.what());
  return 1;
}
