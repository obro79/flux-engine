// Follows the prices of nasdaq_gate, ITCH 5.0 over MoldUDP64, and writes down every message:
//
//   nasdaq_follow --feed-port-a 7133 --feed-port-b 7134 --ask-port 7132,7142 --seen FILE
//
// It listens to both lines, and asks either machine for what both have lost. With --told yes it reads
// lines like "lose 200 0" from its input: from now on throw away 200 in 1000 packets of line A and
// none of line B. It answers how many it has thrown away on each, which message comes next, and which
// is the last one that it knows of. It stops when its input ends.
//
// A row of FILE is Noted in play_files.hpp. The format has nothing that says "these prices are good now",
// so neither has this.
#include <random>
#include <sstream>

#include "../nasdaq/mold.hpp"
#include "../venue_net.hpp"
#include "play_files.hpp"
using namespace flux;
using namespace flux::day;

namespace {
struct Listener : mold::Receiver {
  Notebook book;
  i64 now = 0;
  explicit Listener(const std::string& path) : Receiver(200'000, 20'000'000), book(path, 16 << 20) {}
  void on_message(u64 number, std::string_view m) override { book.note(now, number, 0, m); }
};
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"feed-port-a", "7133"}, {"feed-port-b", "7134"}, {"ask-port", "7132"}, {"seen", ""}, {"told", "no"}, {"seed", "1"}});
  stop_on_signals();
  if (args.str("seen").empty()) throw std::runtime_error("--seen is needed");
  std::vector<sockaddr_in> servers;
  std::stringstream list(args.str("ask-port"));
  for (std::string p; std::getline(list, p, ',');) servers.push_back(local(std::stoi(p)));
  const bool told = args.yes("told");
  if (told) fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
  const std::array<int, 2> lines{multicast_receiver(0, int(args.num("feed-port-a"))), multicast_receiver(1, int(args.num("feed-port-b")))};
  const int asks = socket(AF_INET, SOCK_DGRAM, 0);
  if (asks < 0) fail("open a socket");
  fcntl(asks, F_SETFL, O_NONBLOCK);

  Listener feed(args.str("seen"));
  std::mt19937_64 random(u64(args.num("seed")));
  std::array<u32, 2> lose{};
  std::array<u64, 2> thrown{};
  u64 asked = 0, damaged = 0;
  std::string words;
  char packet[65536];
  while (!stopping) {
    const i64 wait = feed.due() == Listener::kNever ? 50'000'000 : feed.due() - now_ns();
    pollfd polls[4] = {{lines[0], POLLIN, 0}, {lines[1], POLLIN, 0}, {asks, POLLIN, 0}, {told ? 0 : -1, POLLIN, 0}};
    if (poll(polls, 4, int(std::clamp<i64>(wait / 1'000'000, 0, 50))) < 0 && errno != EINTR) fail("poll");
    const auto take = [&](int fd, u32* losing, u64* gone) {
      for (int k = 0; k < 64; k++) {
        const ssize_t n = recv(fd, packet, sizeof packet, 0);
        if (n < 0) return;
        if (!n) continue;  // macOS hands out an empty one now and then when a sender was killed.
        if (losing && random() % 1000 < *losing) {
          ++*gone;
          continue;
        }
        feed.now = now_ns();
        damaged += feed.receive({packet, size_t(n)}, feed.now) == Listener::Got::Damaged;
      }
    };
    for (size_t l = 0; l < 2; l++) take(lines[l], &lose[l], &thrown[l]);
    take(asks, nullptr, nullptr);
    if (const std::string question = feed.ask(now_ns()); !question.empty()) {
      const auto& to = servers[asked++ % servers.size()];  // Either may be dead.
      sendto(asks, question.data(), question.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
    }
    if (told && polls[3].revents) {
      char b[256];
      const ssize_t n = read(0, b, sizeof b);
      if (!n) break;
      if (n > 0) words.append(b, size_t(n));
      for (size_t end; (end = words.find('\n')) != std::string::npos; words.erase(0, end + 1)) {
        unsigned x, y;
        if (sscanf(words.c_str(), "lose %u %u", &x, &y) != 2 || x > 1000 || y > 1000) throw std::runtime_error("I was told \"" + words.substr(0, end) + "\"");
        lose = {x, y};
        printf("{\"thrown\":[%llu,%llu],\"next\":%llu,\"known\":%llu}\n", (unsigned long long)thrown[0], (unsigned long long)thrown[1], (unsigned long long)feed.next(), (unsigned long long)feed.known());
        fflush(stdout);
      }
    }
  }
  feed.book.end();
  printf("{\"messages\":%llu,\"asked\":%llu,\"thrown\":[%llu,%llu],\"damaged\":%llu}\n", (unsigned long long)feed.book.count(), (unsigned long long)asked, (unsigned long long)thrown[0], (unsigned long long)thrown[1], (unsigned long long)damaged);
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "nasdaq_follow: %s\n", e.what());
  return 1;
}
