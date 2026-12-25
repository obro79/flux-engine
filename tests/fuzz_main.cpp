// Runs a harness where the compiler has no libFuzzer, as on macOS. On Linux this
// file is not used. It takes the same arguments:
//
//     build/fuzz_log [-max_total_time=SECONDS] [-seed=N] FOLDER     look for trouble
//     build/fuzz_log FILE                                           run one input
//
// It changes the files in FOLDER at random. The compiler counts how often each
// piece of code runs, and an input that did something new is kept and changed
// further. The work is done in a child process that writes each input into shared
// memory first. So however it dies, or hangs, the parent still has the input.
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "fuzz_help.hpp"

namespace {
using Bytes = std::vector<uint8_t>;
constexpr size_t kLongest = 4096;
struct Shared {
  uint64_t tries, kept;
  size_t size;
  uint8_t data[1 << 20];
};
Shared* shared;
uint8_t *count_begin, *count_end;  // One counter for each piece of code.
Bytes seen;                        // For each counter, the sizes it has had: once, 2 or 3 times, 4 to 7 times...

void run(const Bytes& in) {
  MUST(in.size() <= sizeof shared->data);
  shared->tries++, shared->size = in.size();
  std::copy(in.begin(), in.end(), shared->data);
  std::fill(count_begin, count_end, uint8_t(0));
  alarm(60);  // Whatever it is, it has to end.
  Bytes exact(in);  // Of its own size, so that reading one byte too far is noticed.
  LLVMFuzzerTestOneInput(exact.data(), exact.size());
}
bool something_new() {
  bool any = false;
  seen.resize(size_t(count_end - count_begin));
  for (size_t i = 0; i < seen.size(); i++) {
    uint8_t bit = count_begin[i] ? uint8_t(1 << (std::bit_width(count_begin[i]) - 1)) : uint8_t(0);
    if (bit & ~seen[i]) seen[i] |= bit, any = true;
  }
  return any;
}
void change(Bytes& in, const Bytes& other, std::mt19937_64& rnd) {
  auto below = [&](size_t n) { return n ? size_t(rnd() % n) : 0; };
  for (size_t times = 1 + below(4); times--;) {
    size_t at = below(in.size() + 1), n = 1 + below(below(4) ? 8 : 64);
    if (in.empty() || rnd() % 8 == 0) {
      while (n--) in.insert(in.begin() + long(at), uint8_t(rnd()));
      continue;
    }
    at = below(in.size()), n = std::min(n, in.size() - at);
    const size_t from = below(other.size()), m = std::min(1 + below(64), other.size() - from);
    switch (rnd() % 6) {
      case 0: in[at] ^= uint8_t(1 << rnd() % 8); break;
      case 1: in[at] = uint8_t(rnd()); break;
      case 2: in[at] = uint8_t(in[at] + 8 - rnd() % 17); break;
      case 3: in.erase(in.begin() + long(at), in.begin() + long(at + n)); break;
      case 4: std::fill_n(in.begin() + long(at), n, rnd() % 2 ? uint8_t(255) : uint8_t(0)); break;
      default: in.insert(in.begin() + long(at), other.begin() + long(from), other.begin() + long(from + m));
    }
  }
  if (in.size() > kLongest) in.resize(kLongest);
}
void search(std::vector<Bytes> pool, uint64_t seed, std::chrono::seconds time) {
  std::mt19937_64 rnd(seed);
  const auto end = std::chrono::steady_clock::now() + time;
  for (auto& in : pool) run(in), something_new();
  while (std::chrono::steady_clock::now() < end) {
    Bytes in = pool[rnd() % pool.size()];
    change(in, pool[rnd() % pool.size()], rnd);
    run(in);
    if (something_new()) pool.push_back(in), shared->kept++;
  }
}
// Does f() in a child. True if that came to a normal end.
template <class F>
bool survives(F f, bool quiet = false) {
  fflush(nullptr);
  const pid_t child = fork();
  if (!child) {
    if (quiet && !freopen("/dev/null", "w", stderr)) _exit(1);
    f();
    exit(0);
  }
  int how = 0;
  waitpid(child, &how, 0);
  if (WIFSIGNALED(how) && !quiet) fprintf(stderr, "ended by signal %d%s\n", WTERMSIG(how), WTERMSIG(how) == SIGALRM ? ", because it did not end by itself" : "");
  return WIFEXITED(how) && !WEXITSTATUS(how);
}
// Leaves out pieces, large ones first, for as long as it still fails. Each try is a
// crash with a whole report, or a hang of a minute, so it stops after half a minute.
Bytes smaller(Bytes in) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  for (size_t n = in.size() / 2; n; n /= 2)
    for (size_t at = 0; at + n <= in.size() && std::chrono::steady_clock::now() < end;) {
      Bytes less(in);
      less.erase(less.begin() + long(at), less.begin() + long(at + n));
      survives([&] { run(less); }, true) ? void(at += n) : in.swap(less);
    }
  return in;
}
Bytes load(const std::filesystem::path& path) {
  std::ifstream f(path, std::ios::binary);
  return Bytes(std::istreambuf_iterator<char>(f), {});
}
}  // namespace

extern "C" {
void __sanitizer_cov_8bit_counters_init(uint8_t* begin, uint8_t* end) { count_begin = begin, count_end = end; }
const char* __asan_default_options() { return "abort_on_error=0:handle_abort=1"; }  // Without a crash report from the system each time.
}

int main(int argc, char** argv) {
  void* memory = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
  if (memory == MAP_FAILED) return 1;
  shared = static_cast<Shared*>(memory);
  uint64_t seed = std::random_device{}(), seconds = 20;
  std::vector<Bytes> pool{{}};
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a.starts_with("-seed=")) seed = std::stoull(a.substr(6));
    else if (a.starts_with("-max_total_time=")) seconds = std::stoull(a.substr(16));
    else if (a.starts_with("-")) continue;  // An option of libFuzzer that means nothing here.
    else if (std::filesystem::is_directory(a))
      for (auto& f : std::filesystem::directory_iterator(a)) pool.push_back(load(f));
    else return run(load(a)), printf("%s: nothing wrong\n", a.c_str()), 0;
  }
  std::sort(pool.begin(), pool.end());  // A folder has no order of its own.
  const std::string name = std::filesystem::path(argv[0]).filename();
  printf("%s: seed %llu\n", name.c_str(), (unsigned long long)seed);
  const bool fine = survives([&] { search(pool, seed, std::chrono::seconds(seconds)); });
  printf("%s: %llu tries, %llu kept because they reached something new\n", name.c_str(), (unsigned long long)shared->tries, (unsigned long long)shared->kept);
  if (fine) return 0;
  const std::string saved = std::string(argv[0]) + ".failed";
  const auto save = [&](const Bytes& bad) { std::ofstream(saved, std::ios::binary).write(reinterpret_cast<const char*>(bad.data()), long(bad.size())); };
  const Bytes bad(shared->data, shared->data + shared->size);
  save(bad);
  printf("FAILED. To see it again: %s %s\nMaking that file smaller, for half a minute...\n", argv[0], saved.c_str());
  fflush(stdout);
  save(smaller(bad));
  return 1;
}
