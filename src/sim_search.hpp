// Runs one scenario under many seeds on every core, then cuts the first
// failure down to the shortest list of faults that still fails the same way.
//
// A scenario adds its nodes to a fresh Sim, steps it, and calls check().
#pragma once
#include <unistd.h>

#include <atomic>
#include <bit>
#include <csignal>
#include <cstdio>
#include <cstdlib>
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
inline thread_local u64 running_seed = 0;
inline void (*before_us[32])(int) = {};
inline void name_seed_on_crash() {
  for (int s : {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL, SIGTRAP}) before_us[s] = signal(s, [](int sig) {
    char b[50] = "\ncrashed while running seed 00000000000000000000\n";
    u64 v = running_seed;
    for (int i = 48; i-- > 28; v /= 10) b[i] = char('0' + v % 10);
    (void)!write(2, b, 49);
    signal(sig, before_us[sig]);  // Then whatever would have happened, such as a sanitizer's report.
    raise(sig);
  });
}

inline Outcome run_once(const Scenario& s, u64 seed, const std::vector<Fault>& faults, std::string* trace = nullptr) {
  running_seed = seed;
  Sim sim(seed, faults, trace);
  s.body(sim);
  return {sim.failure(), sim.time(), sim.digest(), sim.counts()};
}
inline std::vector<Fault> faults_of(const Scenario& s, u64 seed) { return s.aim ? s.aim(seed) : make_faults(seed, s.plan, s.nodes); }

struct Shrunk {
  std::vector<Fault> faults;
  u64 runs = 0;
  bool shortest = false;  // Every shorter list was tried and passed.
};
// First drop faults one at a time while the same check still fails. Then try
// every smaller choice from the original list, smallest first, because dropping
// one at a time can stop at a list that is only locally shortest.
inline Shrunk shrink(const Scenario& s, u64 seed, const std::vector<Fault>& all, const std::string& failure, u64 budget = 20'000) {
  Shrunk out{all};
  auto fails = [&](const std::vector<Fault>& f) { return out.runs++, run_once(s, seed, f).failure == failure; };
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
      if (out.runs >= budget) {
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
  char b[200], end[40] = "for good";
  if (f.until != kNever) snprintf(end, sizeof end, "for %.3f ms", double(f.until - f.at) / 1e6);
  int n = snprintf(b, sizeof b, "at %9.6f s %s, %-15s ", double(f.at) / 1e9, end, kTroubleName[f.what]);
  size_t left = sizeof b - size_t(n);
  std::string to = f.b == kAnyone ? "anyone" : std::to_string(f.b);
  if (f.what < Kill)
    n = snprintf(b + n, left, f.what <= Repeat ? "%u to %s, %lld in 1000" : f.what == Delay ? "%u to %s, up to %lld ns" : "%u to %s", f.a, to.c_str(), (long long)f.amount);
  else
    n = snprintf(b + n, left, f.what == Drift ? "node %u, %lld parts per million" : f.what == Slow ? "node %u, %lld ns each" : "node %u", f.a, (long long)f.amount);
  return b;
}

struct Tally {
  u64 runs = 0, failed_seed = 0, crooked = 0;
  std::string failure;
  double pretend_hours = 0, seconds = 0;
  Counts counts;
};
// Seeds first, first+1, ... Stops at the first failing seed, which is the same
// one however many threads there are. One run in 64 is done twice, to catch a
// node that is not repeatable (it read a real clock, or a pointer's value).
inline Tally search(const Scenario& s, u64 first, u64 runs, int threads) {
  std::atomic<u64> next{first}, bad{~u64(0)};
  std::vector<Tally> part(static_cast<size_t>(threads));
  std::vector<std::thread> pool;
  i64 t0 = now_ns();
  for (auto& mine : part) pool.emplace_back([&] {
    for (u64 seed; (seed = next++) < first + runs && seed < bad.load();) {
      auto faults = faults_of(s, seed);
      Outcome o = run_once(s, seed, faults);
      mine.runs++;
      mine.pretend_hours += double(o.length) / 3.6e12;
      mine.counts += o.counts;
      if (seed % 64 == 0 && run_once(s, seed, faults).digest != o.digest) o.failure = "the same seed gave two different runs";
      if (o.failure.empty()) continue;
      if (!mine.failed_seed) mine.failed_seed = seed, mine.failure = o.failure;
      for (u64 b = bad.load(); seed < b && !bad.compare_exchange_weak(b, seed);) {}
    }
  });
  for (auto& t : pool) t.join();
  Tally all;
  for (auto& p : part) {
    all.runs += p.runs, all.pretend_hours += p.pretend_hours, all.counts += p.counts;
    if (p.failed_seed && p.failed_seed == bad.load()) all.failed_seed = p.failed_seed, all.failure = p.failure;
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
  printf("  %llu messages: %llu lost, %llu repeated, %llu late\n", (unsigned long long)c.messages, (unsigned long long)c.lost,
         (unsigned long long)c.repeated, (unsigned long long)c.late);
}
// The lines of a trace near something going wrong, and its last few.
inline void print_story(const std::string& trace, size_t most) {
  std::vector<std::string_view> line;
  for (size_t at = 0, end; (end = trace.find('\n', at)) != std::string::npos; at = end + 1) line.push_back(std::string_view(trace).substr(at, end - at));
  std::vector<char> show(line.size());
  for (size_t i = 0; i < line.size(); i++) {
    bool odd = i + 1 == line.size();
    for (auto word : {"is killed", "loses its", "froze", "freezes", "starts", "lost,", "clock"}) odd |= line[i].substr(0, 45).find(word) != std::string_view::npos;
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
  printf("  %zu faults cut to %zu in %llu runs%s\n", all.size(), k.faults.size(), (unsigned long long)k.runs, k.shortest ? " (no shorter list fails)" : "");
  for (auto& f : k.faults) printf("    %s\n", describe_fault(f).c_str());
  std::string trace;
  run_once(s, seed, k.faults, &trace);
  print_story(trace, lines);
  return k;
}

// The command line every scenario shares:
//   --runs N --first SEED --threads N   look for failures
//   --seed SEED                         repeat one run and show everything
struct Options {
  u64 runs = 20'000, first = 1, seed = 0;
  int threads = int(std::max(1u, std::thread::hardware_concurrency()));
  Options(int n, char** a) {
    for (int i = 1; i + 1 < n; i += 2) {
      std::string k = a[i];
      u64 v = std::stoull(a[i + 1]);
      if (k == "--runs") runs = v;
      else if (k == "--first") first = v;
      else if (k == "--seed") seed = v;
      else if (k == "--threads") threads = int(v);
      else fprintf(stderr, "bad option %s\n", a[i]), exit(2);
    }
  }
};
// Returns the number of failures found: 0 or 1.
inline int explore(const Scenario& s, const Options& o) {
  if (o.seed) {
    std::string trace;
    auto faults = faults_of(s, o.seed);
    for (auto& f : faults) printf("  %s\n", describe_fault(f).c_str());
    Outcome r = run_once(s, o.seed, faults, &trace);
    fwrite(trace.data(), 1, trace.size(), stdout);
    printf("%s\n", r.failure.empty() ? "passed" : r.failure.c_str());
    if (!r.failure.empty()) print_failure(s, o.seed, r.failure);
    return !r.failure.empty();
  }
  Tally t = search(s, o.first, o.runs, o.threads);
  print_tally(s, t);
  if (t.failed_seed) print_failure(s, t.failed_seed, t.failure);
  fflush(stdout);
  return t.failed_seed != 0;
}
}  // namespace flux::sim
