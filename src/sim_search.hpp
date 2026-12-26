// Runs one scenario under many seeds on every core, then cuts the first
// failure down to the shortest list of faults that still fails the same way.
//
// A scenario adds its nodes to a fresh Sim, steps it, and calls check().
#pragma once
#include <unistd.h>

#include <atomic>
#include <bit>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <thread>

#include "sim.hpp"

namespace flux::sim {
struct Scenario {
  std::string name;
  NodeId nodes;
  Plan plan;
  std::function<void(Sim&)> body;
  std::function<std::vector<Fault>(u64)> aim = {};  // Faults chosen by hand for a suspected weak spot, instead of the plan's.
};
struct Outcome {
  std::string failure;
  i64 length = 0;
  u64 digest = 0;
  Counts counts;
};

// A node that crashes for real takes the process with it. Say which seed first.
// On a stack of our own, because the node may have used up the usual one.
inline thread_local u64 running_seed = 0;
inline thread_local std::unique_ptr<char[]> spare_stack;
inline struct sigaction before_us[32] = {};
inline void lend_stack() {
  stack_t s{};
  if (sigaltstack(nullptr, &s) || !(s.ss_flags & SS_DISABLE)) return;  // There is one: a sanitizer's.
  spare_stack = std::make_unique<char[]>(1 << 16);
  s = {};
  s.ss_sp = spare_stack.get(), s.ss_size = 1 << 16;
  sigaltstack(&s, nullptr);
}
inline void name_seed_on_crash() {
  struct sigaction ours{};
  ours.sa_flags = SA_ONSTACK;
  ours.sa_handler = [](int sig) {
    char b[50] = "\ncrashed while running seed 00000000000000000000\n";
    u64 v = running_seed;
    for (int i = 48; i-- > 28; v /= 10) b[i] = char('0' + v % 10);
    (void)!write(2, b, 49);
    sigaction(sig, &before_us[sig], nullptr);  // Then whatever would have happened, such as a sanitizer's report.
    raise(sig);
  };
  lend_stack();
  for (int s : {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL, SIGTRAP}) sigaction(s, &ours, &before_us[s]);
}

inline Outcome run_once(const Scenario& s, u64 seed, const std::vector<Fault>& faults, std::string* trace = nullptr) {
  running_seed = seed;
  Sim sim(seed, faults, trace);
  s.body(sim);
  sim.check(sim.counts().events, "nothing happened in this run");
  return {sim.failure(), sim.time(), sim.digest(), sim.counts()};
}
// The same twice, to catch a node that is not repeatable: it read a real clock,
// or a pointer's value. Without `always` only a failure is worth the second run.
inline Outcome run_twice(const Scenario& s, u64 seed, const std::vector<Fault>& faults, bool always = true, std::string* trace = nullptr) {
  Outcome one = run_once(s, seed, faults, trace);
  if (!always && one.failure.empty()) return one;
  Outcome two = run_once(s, seed, faults);
  if (one.digest != two.digest || one.failure != two.failure) one.failure = "the same seed gave two different runs";
  return one;
}
inline std::vector<Fault> faults_of(const Scenario& s, u64 seed) { return s.aim ? s.aim(seed) : make_faults(seed, s.plan, s.nodes); }

struct Shrunk {
  std::vector<Fault> faults;
  u64 tries = 0;
  bool shortest = false;  // This one fails, and every shorter choice from the original list was tried and does not.
};
// First drop faults one at a time while the same check still fails. Then try
// every smaller choice from the original list, smallest first, because dropping
// one at a time can stop at a list that is only locally shortest.
inline Shrunk shrink(const Scenario& s, u64 seed, const std::vector<Fault>& all, const std::string& failure, u64 budget = 20'000) {
  Shrunk out{all};
  auto fails = [&](const std::vector<Fault>& f) { return out.tries++, run_twice(s, seed, f).failure == failure; };
  if (!fails(all)) return out;
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = out.faults.size(); i--;) {
      auto fewer = out.faults;
      fewer.erase(fewer.begin() + long(i));
      if (fails(fewer)) out.faults = fewer, changed = true;
    }
  }
  out.shortest = all.size() <= 20;
  for (int size = 0; out.shortest && size < int(out.faults.size()); size++) {
    for (u32 pick = 0; pick < 1u << all.size(); pick++) {
      if (std::popcount(pick) != size) continue;
      if (out.tries >= budget) {
        out.shortest = false;
        break;
      }
      std::vector<Fault> some;
      for (size_t i = 0; i < all.size(); i++)
        if (pick >> i & 1) some.push_back(all[i]);
      if (!fails(some)) continue;
      out.faults = some;
      break;
    }
  }
  // Then make what is left as brief as it can be.
  for (auto& f : out.faults)
    for (int tries = 0; tries < 12 && f.until != kNever; tries++) {
      i64 until = f.until;
      f.until = f.at + (f.until - f.at) / 2;
      if (fails(out.faults)) continue;
      f.until = until;
      break;
    }
  return out;
}

inline std::string describe_fault(const Fault& f) {
  char b[80];
  auto ms = [&](i64 t) { return snprintf(b, sizeof b, "%.6f", double(t) / 1e6), std::string(b); };
  std::string s = "at " + ms(f.at / 1000) + " s " + (f.until == kNever ? "for good" : "for " + ms(f.until - f.at) + " ms") + ", " + kTroubleName[f.what] + ", ";
  if (f.what < Kill) s += std::to_string(f.a) + " to " + (f.b == kAnyone ? "anyone" : std::to_string(f.b));
  else s += "node " + std::to_string(f.a);
  if (f.what == Lose || f.what == Repeat || f.what == Garble) s += ", " + std::to_string(f.amount) + " in 1000";
  if (f.what == Delay) s += ", up to " + ms(f.amount) + " ms";
  if (f.what == Slow) s += ", " + ms(f.amount) + " ms each time";
  if (f.what == Drift) s += ", " + std::to_string(f.amount) + " parts per million";
  if (f.what == Jump) s += ", by " + ms(f.amount) + " ms";
  if (f.what == Wild) s += ", " + std::to_string(f.amount) + " messages at a time";
  if (f.what < Kill || f.what > Jump) return s;
  if (!f.at_flush && !f.calls_later) s += ", at once";
  else s += ", just before " + std::string(f.at_flush ? "flush " : "call ") + std::to_string(f.calls_later + 1) + " from then";
  constexpr const char* left[]{"nothing", "all", "a part, cut at any byte,", "all but some sectors"};
  if (f.what == Power) s += ", leaves " + std::string(left[f.left]) + " of what was not flushed";
  return s;
}

struct Tally {
  u64 runs = 0, failed_seed = 0;
  std::string failure;  // Empty if every run passed.
  double pretend_hours = 0, seconds = 0;
  Counts counts;
};
// Seeds first, first+1, ... Stops at the first failing seed, which is the same
// one however many threads there are. One run in 64 is done twice.
inline Tally search(const Scenario& s, u64 first, u64 runs, int threads) {
  std::atomic<u64> next{first}, bad{~u64(0)};
  std::vector<Tally> part(static_cast<size_t>(threads));
  std::vector<std::thread> pool;
  i64 t0 = now_ns();
  for (auto& mine : part) pool.emplace_back([&] {
    lend_stack();
    for (u64 seed; (seed = next++) < first + runs && seed < bad.load();) {
      auto faults = faults_of(s, seed);
      Outcome o = run_twice(s, seed, faults, seed % 64 == 0);
      mine.runs++;
      mine.pretend_hours += double(o.length) / 3.6e12;
      mine.counts += o.counts;
      if (o.failure.empty()) continue;
      if (mine.failure.empty()) mine.failed_seed = seed, mine.failure = o.failure;
      for (u64 b = bad.load(); seed < b && !bad.compare_exchange_weak(b, seed);) {}
    }
  });
  for (auto& t : pool) t.join();
  Tally all;
  for (auto& p : part) {
    all.runs += p.runs, all.pretend_hours += p.pretend_hours, all.counts += p.counts;
    if (!p.failure.empty() && p.failed_seed == bad.load()) all.failed_seed = p.failed_seed, all.failure = p.failure;
  }
  all.seconds = double(now_ns() - t0) / 1e9;
  return all;
}

inline void print_tally(const Scenario& s, const Tally& t) {
  auto& c = t.counts;
  u64 faults = 0;
  for (u64 n : c.faults) faults += n;
  printf("%s: %llu runs, %.1f pretend hours, %llu faults, in %.2f s (%.0f runs a second)\n", s.name.c_str(), (unsigned long long)t.runs, t.pretend_hours,
         (unsigned long long)faults, t.seconds, double(t.runs) / t.seconds);
  for (size_t i = 0; i < kTroubles; i++) printf("  %-16s %llu\n", kTroubleName[i], (unsigned long long)c.faults[i]);
  printf("  %llu messages: %llu lost, %llu repeated, %llu altered, %llu late\n", (unsigned long long)c.messages, (unsigned long long)c.lost,
         (unsigned long long)c.repeated, (unsigned long long)c.altered, (unsigned long long)c.late);
}
// A machine frozen in the middle of its work finishes that work before the
// others move, so the trace is written slightly out of order. Sort it by time.
// A failure is told last: a frozen node may have later lines already.
inline std::vector<std::string_view> lines_by_time(const std::string& trace) {
  std::vector<std::string_view> line;
  for (size_t at = 0, end; (end = trace.find('\n', at)) != std::string::npos; at = end + 1) line.push_back(std::string_view(trace).substr(at, end - at));
  const auto last = line.empty() ? std::string_view() : line.back();
  std::stable_sort(line.begin(), line.end(), [](auto x, auto y) { return x.substr(0, 11) < y.substr(0, 11); });
  if (last.find("FAILED") != last.npos) line.erase(std::find_if(line.begin(), line.end(), [&](auto x) { return x.data() == last.data(); }) + 1, line.end());
  return line;
}
// The lines of a trace near something going wrong, and its last few.
inline void print_story(const std::string& trace, size_t most) {
  auto line = lines_by_time(trace);
  std::vector<char> show(line.size());
  for (size_t i = 0; i < line.size(); i++) {
    bool odd = i + 1 == line.size();
    for (auto word : {"is killed", "loses its", "froze", "freezes", "starts", "lost,", "altered,", "clock", "disk", "for want"}) odd |= line[i].substr(0, 45).find(word) != std::string_view::npos;
    for (size_t j = i < 3 ? 0 : i - 3; odd && j < std::min(i + 4, line.size()); j++) show[j] = 1;
  }
  size_t shown = 0, last = 0, all = size_t(std::count(show.begin(), show.end(), 1));
  for (size_t i = 0; i < line.size(); i++) {
    if (!show[i] || (++shown + most <= all)) continue;
    if (i != last) printf("    ...\n");
    printf("  %.*s\n", int(line[i].size()), line[i].data());
    last = i + 1;
  }
  printf("\n");
}
// Prints the seed, the shortest list of faults and what happened around them.
inline Shrunk print_failure(const Scenario& s, u64 seed, const std::string& failure, size_t lines = 40) {
  auto all = faults_of(s, seed);
  printf("%s: seed %llu FAILS: %s\n", s.name.c_str(), (unsigned long long)seed, failure.c_str());
  Shrunk k = shrink(s, seed, all, failure);
  printf("  %zu faults cut to %zu in %llu tries%s\n", all.size(), k.faults.size(), (unsigned long long)k.tries, k.shortest ? " (no shorter list fails)" : "");
  for (auto& f : k.faults) printf("    %s\n", describe_fault(f).c_str());
  std::string trace;
  run_once(s, seed, k.faults, &trace);
  print_story(trace, lines);
  return k;
}

// A whole number and nothing else. std::stoull reads "1e6" as 1 and "-1" as 2^64 - 1.
inline u64 number(const char* option, const char* text) {
  u64 v = 0;
  const char* end = text + strlen(text);
  auto [stopped, error] = std::from_chars(text, end, v);
  if (error == std::errc() && stopped == end && v <= 1'000'000'000'000'000'000) return v;  // So that --first plus --runs cannot wrap round.
  fprintf(stderr, "%s needs a whole number up to 10^18, not '%s'\n", option, text);
  exit(2);
}
// The command line every scenario shares:
//   --runs N --first SEED --threads N   look for failures
//   --seed SEED                         repeat one run and show everything
//   --from N                            where there are many scenarios: leave out those before the Nth
struct Options {
  u64 runs = 20'000, first = 1, from = 1;
  std::optional<u64> seed;
  int threads = int(std::max(1u, std::thread::hardware_concurrency()));
  Options(int n, char** a) {
    for (int i = 1; i < n; i += 2) {
      std::string k = a[i];
      u64 v = number(a[i], i + 1 < n ? a[i + 1] : "");
      if (k == "--runs") runs = v;
      else if (k == "--first") first = v;
      else if (k == "--seed") seed = v;
      else if (k == "--from") from = v;
      else if (k == "--threads") threads = int(std::min<u64>(v, 1000));
      else fprintf(stderr, "bad option %s\n", a[i]), exit(2);
    }
    // Looking at nothing must not count as finding nothing.
    if (!runs || threads < 1) fprintf(stderr, "needs at least one run and one thread\n"), exit(2);
  }
};
// Returns the number of failures found: 0 or 1.
inline int explore(const Scenario& s, const Options& o) {
  if (o.seed) {
    std::string trace;
    auto faults = faults_of(s, *o.seed);
    for (auto& f : faults) printf("  %s\n", describe_fault(f).c_str());
    Outcome r = run_twice(s, *o.seed, faults, true, &trace);
    for (auto line : lines_by_time(trace)) printf("%.*s\n", int(line.size()), line.data());
    printf("%s\n", r.failure.empty() ? "passed" : r.failure.c_str());
    if (!r.failure.empty()) print_failure(s, *o.seed, r.failure);
    return !r.failure.empty();
  }
  Tally t = search(s, o.first, o.runs, o.threads);
  print_tally(s, t);
  bool all_done = t.runs == o.runs;  // Or it has to say why not.
  if (!t.failure.empty()) print_failure(s, t.failed_seed, t.failure);
  else if (!all_done) printf("%s: only %llu of %llu runs were done\n", s.name.c_str(), (unsigned long long)t.runs, (unsigned long long)o.runs);
  fflush(stdout);
  return !t.failure.empty() || !all_done;
}
}  // namespace flux::sim
