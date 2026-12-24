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
  std::array<Place, 2> at;
  std::array<std::string, 2> wrong;  // Why a log cannot be read.
  std::string note;  // How the start went, for the log line.
  i64 started;
};

Totals work(const Job& job, std::unique_ptr<State> state) {
  const std::string dir = job.args.str("dir");
  const u64 audit_every = u64(job.args.num("audit-every")), stall_at = u64(job.args.num("stall-at"));
  std::array<std::unique_ptr<LogReader>, 2> log;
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

  // There are two logs so that one can fail. Go on with the other, exactly as if
  // this one had never been read: the answers then say they used none of it, and
  // a replay does the same. It stays that way until the engine is restarted.
  auto give_up = [&](size_t s, const std::string& why) {
    fprintf(stderr, "engine: worker %zu goes on without log %c. %s\n", job.me, char('A' + s), why.c_str());
    log[s].reset();
    state->side[s] = Side{};
    status.gone[s] = 1;
    dirty = job.mine;
    if (status.gone[0] && status.gone[1]) throw std::runtime_error("both logs are damaged");
  };
  for (size_t s = 0; s < 2; s++)
    if (job.wrong[s].empty())
      log[s] = std::make_unique<LogReader>(dir, char('A' + s), job.at[s]);
    else
      give_up(s, job.wrong[s]);
  auto next = [&](size_t s, Rec& r, const char*& payload) {
    try {
      return log[s] && log[s]->next(r, payload, job.mine);
    } catch (const std::exception& e) {
      return give_up(s, e.what()), false;
    }
  };

  while (!stop.load(std::memory_order_relaxed)) {
    size_t did = 0;
    waiting.clear();
    // Apply every waiting message before answering, up to a limit. When the
    // engine is behind it answers once for many messages. When it is not, this
    // is one message. No message is skipped: books need every update.
    for (size_t s = 0; s < 2; s++) {
      Rec r;
      const char* payload;
      for (int n = 0; n < 512 && next(s, r, payload); n++, did++) {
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
    }
    i64 now = now_ns();
    for (size_t s = 0; s < 2; s++) {
      auto& x = state->side[s];
      status.seq[s] = x.seq;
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
      Quote q = state->quote(asset);
      job.board.quote[asset].write(q);
      for (int v = 0; v < kVenues; v++) shown[size_t(v * kAssets + asset)] = q.from[v];
      if (audit_every && ++status.published % audit_every == 0) audited.push_back(q);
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
        fprintf(stderr, "engine: caught up in %.1f ms with %zu workers, %s\n", double(now - job.started) / 1e6, job.workers,
                job.note.c_str());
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
             {"stats", ""}, {"stall-at", "0"}, {"stall-us", "0"}, {"spin", "no"}, {"cpu", "-1"}});
  stop_on_signals();
  const i64 started = now_ns();
  const std::string dir = args.str("dir");
  const size_t workers = size_t(std::clamp<i64>(args.num("threads"), 1, kAssets));
  if (!args.yes("spin") && args.num("cpu") >= 0) fprintf(stderr, "--cpu is only used with --spin yes\n");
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
  board->boot = boot_number(dir);
  std::array<std::unique_ptr<Shared<Requests>>, 2> ask;
  for (size_t s = 0; s < 2; s++) ask[s] = std::make_unique<Shared<Requests>>(dir + "/" + char('A' + s) + ".requests", true);
  Audit audit(dir + "/audit");

  auto state = std::make_unique<State>();
  std::array<Place, 2> at{};
  const bool restored = checkpoint::restore(dir, *state, at, args.yes("checkpoint"));
  const u64 from = state->side[0].seq + state->side[1].seq;
  // Two threads a log leave cores for the recorders. Four rebuild 1.5 times as
  // fast, but made them up to 2 ms late.
  const auto wrong = rebuild(dir, *state, at, size_t(std::clamp<i64>(args.num("rebuild-threads"), 1, kAssets)));
  const std::string note = "after reading " + std::to_string(std::max(state->side[0].seq + state->side[1].seq, from) - from) + " records" +
                           (restored ? " past a checkpoint" : "");

  std::vector<std::future<Totals>> running;
  auto mine = split(workers);
  for (size_t me = 0; me < workers; me++) {
    auto own = std::make_unique<State>();
    for (size_t s = 0; s < 2; s++) own->take(*state, s, mine[me]);
    Job job{args, *board, {&**ask[0], &**ask[1]}, audit, board->boot, me, workers, mine[me], at, wrong, note, started};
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
