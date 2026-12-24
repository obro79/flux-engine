// Everything that is not on the live path: checkpoints, the freeze catcher,
// proofs over a finished run, and a view of the board.
#include <cinttypes>

#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

namespace {
std::string text(const Fees& f) {
  return std::to_string(f[0]) + "," + std::to_string(f[1]) + "," + std::to_string(f[2]) + "," + std::to_string(f[3]);
}

// Deleting files is how a full disk is saved, but even that first needs room to
// write down where the logs then begin. So some is kept back. With real books that
// takes 4 MB.
void keep_reserve(const std::string& dir) {
  if (!std::filesystem::exists(dir + "/reserve")) make_file(dir + "/reserve", 16 << 20);
}

// A second reader builds the same state and saves it. The engine never pauses
// to save anything. A damaged log is left out, as the engine does.
int run_checkpoints(const Args& args) {
  const std::string dir = args.str("dir");
  Lock only(dir, "checkpoint", "another checkpoint program owns this directory");
  auto state = std::make_unique<State>();
  std::array<Place, 2> at{};
  checkpoint::restore(dir, *state, at);
  std::array<Checked, 2> log{Checked(dir, 0, at[0]), Checked(dir, 1, at[1])};
  i64 saved = now_ns();
  std::string said;
  std::array<bool, 2> gone{};
  while (!stopping) {
    bool did = false;
    for (size_t s = 0; s < 2; s++) {
      Rec r;
      const char* payload;
      for (int n = 0; n < 4096 && log[s].next(r, payload); n++) state->apply(int(s), r, payload), did = true;
      if (log[s].wrong.empty() || std::exchange(gone[s], true)) continue;
      fprintf(stderr, "checkpoint: goes on without log %c. %s\n", char('A' + s), log[s].wrong.c_str());
      state->side[s] = Side{};
    }
    if (!log[0].wrong.empty() && !log[1].wrong.empty()) errno = 0, fail("both logs are damaged");
    if (now_ns() - saved > args.num("every-ms") * 1'000'000) {
      saved = now_ns();
      try {
        checkpoint::save(dir + "/checkpoint", *state, {log[0].place(), log[1].place()});
        keep_reserve(dir);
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

// Writes down that a log now begins at this place. A replay starts there, and so
// does an engine whose checkpoint does not fit. The other log's beginning stays.
// First the log itself goes onto the disk, up to the end of that record. After a power
// cut a recorder cuts at the first hole, so the file before it must be whole as well.
void set_base(const std::string& dir, size_t s, const State& from, const Place& place, const Lock& alone) {
  for (u64 file : {place.file - 1, place.file}) {
    const Map m = map_log(log_path(dir, char('A' + s), file));
    Rec r;
    const bool begins = file == place.file && good_head(m, place.offset, r);
    if (m) m.save(0, begins ? place.offset + record_size(r.len) : m.size(), alone.fd());
  }
  auto base = std::make_unique<State>();
  std::array<Place, 2> at{};
  checkpoint::load(dir + "/base", *base, at);
  base->side[s] = from.side[s], at[s] = place;
  checkpoint::save(dir + "/base", *base, at);
}

// The oldest file of each log that a running engine still reads.
std::array<u64, 2> still_read(const std::string& dir) {
  std::array<u64, 2> file{~u64(0), ~u64(0)};
  try {
    Lock none(dir, "engine", "", LOCK_SH | LOCK_NB);
    return file;
  } catch (const std::exception&) {  // It is running.
  }
  Shared<Board> board(dir + "/board", false);
  for (size_t i = 0; i < board->workers; i++) {
    Status w{};  // One that cannot be read may need every file.
    board->worker[i].status.read(w);
    for (size_t s = 0; s < 2; s++) file[s] = std::min(file[s], w.file[s]);
  }
  return file;
}

// Deletes the log files that neither the checkpoint nor the engine needs. The
// checkpoint becomes the new beginning of the logs.
int run_prune(const Args& args) {
  const std::string dir = args.str("dir");
  Lock alone(dir, "", "nothing was deleted, because another prune, a verify or a mend is running, or an engine or a recorder is just starting");
  auto state = std::make_unique<State>();
  std::array<Place, 2> at{};
  errno = 0;
  if (!checkpoint::load(dir + "/checkpoint", *state, at)) fail("nothing was deleted, because there is no whole checkpoint to start from");
  std::filesystem::remove(dir + "/reserve");
  const auto needed = still_read(dir);
  u64 deleted = 0, bytes = 0, kept = 0;
  bool refused = false;
  for (size_t s = 0; s < 2; s++) {
    const char name = char('A' + s);
    // The log must be whole up to the checkpoint, from the start of the file before.
    // After a power cut it may not be yet, and then the recorder is going to cut it there.
    size_t end = 0;
    u64 next = 0;
    const Map before = map_log(log_path(dir, name, at[s].file - 1)), m = map_log(log_path(dir, name, at[s].file));
    bool whole = !before || walk(before, end, next) == Stop::NextFile;
    end = 0;
    if (m) walk(m, end, next);
    whole &= end > at[s].offset;
    if (!whole || !checkpoint::fits(dir, s, at[s])) {
      refused = true;
      fprintf(stderr, "flux-tool: nothing of log %c was deleted. The checkpoint %s\n", name,
              at[s].seq ? "does not fit it, or it is damaged just before it. Restart its recorder first" : "was made without it, because it is damaged. See flux-tool mend");
      continue;
    }
    set_base(dir, s, *state, at[s], alone);
    for (u64 file : log_files(dir, name)) {
      if (file >= at[s].file) break;
      if (file >= needed[s]) {
        kept++;
        continue;
      }
      const auto path = log_path(dir, name, file);
      bytes += std::filesystem::file_size(path);
      std::filesystem::remove(path);
      deleted++;
    }
  }
  if (kept) fprintf(stderr, "flux-tool: %" PRIu64 " files were kept, because the engine still has to read them\n", kept);
  printf("{\"deleted\":%" PRIu64 ",\"bytes\":%" PRIu64 ",\"kept_for_engine\":%" PRIu64 ",\"starts_after\":[%" PRIu64 ",%" PRIu64 "]}\n", deleted, bytes,
         kept, at[0].seq, at[1].seq);
  return refused;
}

// Puts a log with old damage back in use. Everybody stops at the damage, so the log
// has to begin after it: at the first place where its recorder said that all books
// are gone, because nothing older matters from there on. Every start of a recorder
// says so. The files before that are kept under another name.
int run_mend(const Args& args) {
  const std::string dir = args.str("dir"), name = args.str("name");
  if (name != "A" && name != "B") errno = 0, fail("--name is A or B");
  const size_t s = name == "B";
  Lock alone(dir, "", "a prune or a verify is running");
  auto files = log_files(dir, name[0]);
  // Found before reading. Every file before it already says "go on in the next one",
  // or it stopped too early. The last may say so while this reads, if a recorder is running.
  const u64 last = last_in_use(dir, name[0]);
  State old;
  std::array<Place, 2> begin{};
  checkpoint::restore(dir, old, begin, false);  // Where everybody else begins to read, too.
  Place start;
  Rec first{};
  u64 next = std::max<u64>(begin[s].seq, 1), damaged = 0;
  size_t at = begin[s].offset;
  Stop stop = Stop::End;
  for (u64 file = begin[s].file; file <= last || stop == Stop::NextFile; file++, at = 0) {
    const Map m = map_log(log_path(dir, name[0], file));
    stop = !m ? Stop::Damage : walk(m, at, next, [&](const Rec& r, size_t offset) {
      const bool begins = r.stream == kAll && r.sent && (r.kind == Open || r.kind == Close);
      if (begins && !start.seq) start = {file, offset, r.seq, r.head}, first = r;
    });
    if (stop == Stop::Damage || (stop == Stop::End && file < last)) start = {}, next = 0, damaged = file;
  }
  if (!damaged) errno = 0, fail("nothing is wrong with log " + name);
  // No such place. If no recorder is running either, begin again from nothing.
  std::unique_ptr<Lock> stopped;
  if (!start.seq) stopped = std::make_unique<Lock>(dir, name, "log " + name + " never began again after the damage. Restart recorder " + name + ", then run this again");
  State state;
  if (start.seq) state.apply(int(s), first, "");
  set_base(dir, s, state, start, alone);
  if (start.seq) std::erase_if(files, [&](u64 file) { return file >= start.file; });
  for (u64 file : files) std::filesystem::rename(log_path(dir, name[0], file), damaged_name(log_path(dir, name[0], file)));
  sync_disk(alone.fd());  // Their old names must not come back after a power cut.
  printf("{\"log\":\"%s\",\"damaged_file\":%" PRIu64 ",\"files_put_aside\":%zu,\"starts_at\":%" PRIu64 "}\n", name.c_str(), damaged, files.size(), start.seq);
  fprintf(stderr, "Now restart the engine and the checkpoint program\n");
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
// missing from both logs. An answer is replayed with the fees it says it counted.
// With --fees-ppm, one that counted any others is refused before anything is replayed.
int run_verify(const Args& args) {
  const std::string dir = args.str("dir");
  Lock reading(dir, "", "a prune or a mend is running", LOCK_SH | LOCK_NB);
  std::vector<Quote> audit;
  if (FILE* f = fopen((dir + "/audit").c_str(), "rb")) {
    for (Quote q; fread(&q, sizeof q, 1, f) == 1;) audit.push_back(q);
    fclose(f);
  }
  const std::string expected = args.str("fees-ppm");
  const Fees fee = expected == "any" ? Fees{} : read_fees(expected);
  errno = 0;
  if (expected != "any" && audit.empty()) fail("nothing was checked: there is no saved answer, so nothing shows which fees were counted");
  for (size_t i = 0; i < audit.size(); i++) {
    const Quote& q = audit[i];
    if (q.asset >= kAssets || *std::max_element(q.fee.begin(), q.fee.end()) >= kMillion)
      fail("number " + std::to_string(i + 1) + " in the audit file is not an answer. The file is damaged, or from before answers named their fees. Move it away");
    if (expected != "any" && q.fee != fee)
      fail("nothing was checked: answer " + std::to_string(i + 1) + " was made with the fees " + text(q.fee) + ", not " + text(fee));
  }
  State base;
  std::array<Place, 2> at{};
  checkpoint::restore(dir, base, at, false);
  u64 answers = 0, wrong = 0, too_old = 0, lost = 0;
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
        return seq <= q.pos[s] && (!q.pos[s] || seq == now->log[s].log.seq());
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
      // Were these the records it was made from? If the end of a log was lost, others
      // have their numbers now. Such an answer cannot be checked, and is not wrong.
      const auto& side = now->state.side;
      if (side[0].seq != q.pos[0] || side[1].seq != q.pos[1] || side[0].head != q.head[0] || side[1].head != q.head[1]) {
        lost++;
        continue;
      }
      answers++;
      wrong += now->state.quote(q.asset, q.fee) != q;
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
  for (auto& l : log) try {
      if (l.wrong.empty()) l.log.check_end();
    } catch (const std::exception& e) {
      l.wrong = e.what();
    }
  const bool bad[2] = {!log[0].wrong.empty(), !log[1].wrong.empty()};
  for (size_t s = 0; s < 2; s++)
    if (bad[s]) fprintf(stderr, "%s. Nothing after that was checked\n", log[s].wrong.c_str());
  printf("{\"answers_checked\":%" PRIu64 ",\"answers_wrong\":%" PRIu64 ",\"answers_too_old\":%" PRIu64 ",\"answers_from_lost_records\":%" PRIu64
         ",\"messages\":%" PRIu64
         ",\"missing\":%" PRIu64 ",\"only_a\":%" PRIu64 ",\"only_b\":%" PRIu64 ",\"broken_a\":%" PRIu64 ",\"broken_b\":%" PRIu64
         ",\"damaged\":[%d,%d],",
         answers, wrong, too_old, lost, sent, missing, only[0], only[1], state->side[0].bad, state->side[1].bad, bad[0], bad[1]);
  print_books(*state);
  printf("}\n");
  return wrong || missing || bad[0] || bad[1];
}

// Raw engine speed on a finished log: read, check, apply, and answer. Any number
// of threads must give the same `check`, which covers every answer.
int run_bench(const Args& args) {
  const auto mine = split(size_t(std::clamp<i64>(args.num("threads"), 1, kAssets)));
  const Fees fee = args.str("fees-ppm") == "any" ? Fees{} : read_fees(args.str("fees-ppm"));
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
            Quote q = state->quote(asset, fee);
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
  bool any = false;
  int unreadable = 0;  // Written by an engine that was killed in the middle.
  const size_t workers = std::min<size_t>(board->workers, kAssets);
  for (size_t i = 0; i < workers; i++) {
    Status w{};
    if (!board->worker[i].status.read(w)) {
      unreadable++;
      continue;
    }
    const bool more = std::exchange(any, true);
    if (!more) s = w;
    for (size_t k = 0; k < 2 && more; k++) {
      s.seq[k] = std::min(s.seq[k], w.seq[k]);
      s.last[k] = std::min(s.last[k], w.last[k]);
      s.bad[k] += w.bad[k];
    }
    for (size_t k = 0; k < 2; k++) s.gone[k] |= w.gone[k];
    if (more) s.published += w.published, s.at = std::min(s.at, w.at), s.ready &= w.ready;
  }
  if (!now) s.at = s.last[0] = s.last[1] = 0;
  // An engine that was killed or is frozen cannot take back its `ready`.
  if (!now || unreadable || now_ns() - s.at > kStale) s.ready = 0;
  printf("{\"workers\":%zu,\"seq\":[%" PRIu64 ",%" PRIu64 "],\"broken\":[%" PRIu64 ",%" PRIu64 "],\"damaged\":[%" PRIu64 ",%" PRIu64
         "],\"published\":%" PRIu64 ",\"unsaved\":%" PRIu64 ",\"ready\":%" PRIu64 ",\"unreadable_workers\":%d,\"engine_age_ms\":%.3f,\"feed_age_ms\":%.3f,\"quotes\":[",
         workers, s.seq[0], s.seq[1], s.bad[0], s.bad[1], s.gone[0], s.gone[1], s.published, s.unsaved, s.ready, unreadable, double(now_ns() - s.at) / 1e6,
         double(now_ns() - std::max(s.last[0], s.last[1])) / 1e6);
  for (int i = 0; i < kAssets; i++) {
    Quote q{};
    printf("%s{\"asset\":\"%s\",", i ? "," : "", kAssetName[size_t(i)]);
    if (!board->quote[i].read(q)) {
      printf("\"unreadable\":true,\"venues\":0}");
      continue;
    }
    printf("\"bid\":%.8f,\"ask\":%.8f,\"buy_cost\":%.8f,\"buy_filled\":%.8f,\"venues\":%d,\"from\":[%d,%d,%d,%d],\"fees_ppm\":[%s]}", double(q.bid) / 1e8, double(q.ask) / 1e8, double(q.buy_cost) / 1e8,
           double(q.buy_filled) / 1e8, q.venues, q.from[0],
           q.from[1], q.from[2], q.from[3], text(q.fee).c_str());
  }
  printf("]}\n");
  return 0;
}
}  // namespace

int main(int argc, char** argv) try {
  std::string what = argc > 1 ? argv[1] : "";
  Args args(argc - 1, argv + 1, {{"dir", ""}, {"every-ms", "1000"}, {"over-us", "100"}, {"threads", "1"}, {"name", ""}, {"fees-ppm", "any"}});
  stop_on_signals();
  if (what == "checkpoint") return run_checkpoints(args);
  if (what == "prune") return run_prune(args);
  if (what == "mend") return run_mend(args);
  if (what == "watch") return run_watch(args);
  if (what == "verify") return run_verify(args);
  if (what == "bench") return run_bench(args);
  if (what == "view") return run_view(args);
  fprintf(stderr, "usage: flux-tool checkpoint|prune|mend|watch|verify|bench|view --dir DIR\n");
  return 2;
} catch (const std::exception& e) {
  fprintf(stderr, "flux-tool: %s\n", e.what());
  return 1;
}
