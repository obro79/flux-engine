// Lets programs that speak Nasdaq's published formats trade on our exchange: orders in OUCH
// 5.0 over SoupBinTCP, prices in ITCH 5.0 over MoldUDP64. One of these runs beside each
// exchange program, on the same machine, and reads its log. nasdaq/gate.hpp decides
// everything; this has the sockets and files.
//
//   nasdaq_gate --dir d0 --exchange 7111 --setup stocks.txt --port 7131 --ask-port 7132 --feed-port-a 7133 --feed-port-b 7134
//
// --dir is that of `venue` or `safe`. It needs the log from its first record, so do not
// let the exchange delete old files. The streams are kept in files in its folder "streams",
// which are worked out again at every start and can be deleted when this is not running.
// kill -HUP makes it read the setup again. Everything is on 127.0.0.1.
#include <csignal>
#include <ctime>
#include <fstream>
#include <sstream>

#include "nasdaq/file_stream.hpp"
#include "nasdaq/gate.hpp"
#include "venue_net.hpp"
#include "venue_snapshot.hpp"
using namespace flux;

namespace {
std::atomic<bool> read_again = false;
i64 wall_now() {
  timespec t;
  clock_gettime(CLOCK_REALTIME, &t);
  return i64(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}
i64 midnight(i64 wall) {
  time_t t = time_t(wall / 1'000'000'000);
  tm day;
  localtime_r(&t, &day);
  day.tm_hour = day.tm_min = day.tm_sec = 0, day.tm_isdst = -1;
  return i64(mktime(&day)) * 1'000'000'000;
}
nasdaq::Setup setup_in(const std::string& path) {
  std::ifstream f(path);
  std::stringstream text;
  if (!f || !(text << f.rdbuf())) errno = 0, fail("can not read " + path);
  return nasdaq::Setup::read(text.str());
}
// Sends what the socket takes. False if the connection is finished.
bool push(int fd, std::string_view all, size_t& took) {
  took = 0;
  while (took < all.size()) {
    const ssize_t n = ::send(fd, all.data() + took, all.size() - took, 0);
    if (n < 0) return errno == EAGAIN || errno == EINTR || errno == ENOBUFS;
    took += size_t(n);
  }
  return true;
}
// Reads what is there, up to one bufferful. False if the connection is finished.
template <class F>
bool pull(int fd, F&& f) {
  static char b[1 << 16];
  const ssize_t n = recv(fd, b, sizeof b, 0);
  if (n > 0) f(std::string_view(b, size_t(n)));
  return n > 0 || (n < 0 && (errno == EAGAIN || errno == EINTR));
}
int listening(int port, int kind) {
  const int fd = socket(AF_INET, kind, 0), one = 1, size = 1 << 20;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (kind == SOCK_DGRAM) setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
  auto at = local(port);
  if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&at), sizeof at) || (kind == SOCK_STREAM && listen(fd, 512))) fail("listen on port " + std::to_string(port));
  fcntl(fd, F_SETFL, O_NONBLOCK);
  return fd;
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"dir", ""}, {"exchange", "7101"}, {"setup", ""}, {"port", "7131"}, {"ask-port", "7132"}, {"feed-port-a", "7133"}, {"feed-port-b", "7134"},
                         {"beat-ms", "250"}, {"give-up-ms", "1000"}, {"linger-ms", "10000"}, {"spin", "no"}});
  stop_on_signals();
  signal(SIGHUP, [](int) { read_again = true; });
  setenv("TZ", "America/New_York", 1), tzset();
  static constexpr size_t kMost = 512;  // Connections.
  need_files(kMost + 2 * kTraders + 64);
  const std::string dir = args.str("dir"), streams = dir + "/streams";
  if (dir.empty() || args.str("setup").empty()) throw std::runtime_error("--dir and --setup are needed");
  std::filesystem::create_directories(streams);
  const Lock only(streams, "nasdaq_gate", "another nasdaq_gate runs in " + dir), reading(dir, "", "", LOCK_SH);  // Nobody may delete log files meanwhile.
  for (auto& e : std::filesystem::directory_iterator(streams))
    if (e.path().extension() == ".stream") std::filesystem::remove(e.path());

  nasdaq::Gate::Times times;
  times.beat = args.num("beat-ms") * 1'000'000, times.give_up = args.num("give-up-ms") * 1'000'000, times.linger = args.num("linger-ms") * 1'000'000;
  auto make = [&](const std::string& session, u16 trader) {
    return std::make_unique<nasdaq::FileStream>(session, streams + "/" + (trader ? "account-" + std::to_string(trader) : "itch") + ".stream");
  };
  nasdaq::Gate gate(make, kMaxOrders, times);
  gate.configure(setup_in(args.str("setup")));

  const int door = listening(int(args.num("port")), SOCK_STREAM), asks = listening(int(args.num("ask-port")), SOCK_DGRAM), udp = multicast_sender();
  const int port_a = int(args.num("feed-port-a")), port_b = int(args.num("feed-port-b"));
  u64 unsent = 0;
  auto lines = [&](std::string_view p) {
    for (int line = 0; line < 2; line++) {
      auto at = group(line, line ? port_b : port_a);
      if (sendto(udp, p.data(), p.size(), 0, reinterpret_cast<sockaddr*>(&at), sizeof at) < 0) unsent++;  // A listener asks for it.
    }
  };

  char name = 0;
  std::optional<LogReader> log;
  int exchange = -1;
  i64 tried = 0;
  bool was_open = false;
  std::map<u32, int> clients;
  u32 next_client = 1;
  std::vector<pollfd> polls;
  std::string answer;
  while (!stopping) {
    // ---- The log first. All answers come from there.
    if (!log && std::filesystem::exists(dir)) {
      name = !log_files(dir, 'R').empty() ? 'R' : !log_files(dir, 'V').empty() ? 'V' : 0;  // R: the released log of a pair.
      gate.of_a_pair = name == 'R';
      if (name) log.emplace(dir, name);
    }
    int n = 0;
    if (log) {
      Rec r;
      const char* p;
      while (n < 1000 && log->next(r, p)) {
        const Command c = command_in(r, p);
        gate.follow(c, {p + sizeof c, r.len - sizeof c}), n++;
      }
      if (n < 1000) gate.at_end(now_ns());
    }
    // ---- The exchange.
    if (exchange < 0 && now_ns() - tried >= 100'000'000) {
      tried = now_ns();
      exchange = open_link(args.str("exchange"), false);
      if (exchange >= 0) tune(exchange), gate.exchange_opened(tried, tried);
    }
    // ---- Whoever has something to say.
    const bool listens = gate.listens();
    polls.assign({{door, POLLIN, 0}, {asks, POLLIN, 0}, {exchange, short(POLLIN | (gate.to_exchange().empty() ? 0 : POLLOUT)), 0}});
    for (auto& [id, fd] : clients) {
      soup::Server* c = gate.client(id);
      polls.push_back({fd, short((listens ? POLLIN : 0) | (c && !c->output().empty() ? POLLOUT : 0)), 0});
    }
    if (poll(polls.data(), nfds_t(polls.size()), n || args.yes("spin") || gate.waits() ? 0 : 1) < 0 && errno != EINTR) fail("poll");
    if (exchange >= 0 && polls[2].revents & ~POLLOUT && !pull(exchange, [&](std::string_view m) { gate.exchange_said(now_ns(), m); })) gate.exchange_lost();
    size_t k = 3;
    std::vector<u32> gone;
    for (auto& [id, fd] : clients)
      if (const short what = polls[k++].revents; what & ~POLLOUT && !pull(fd, [&](std::string_view m) { gate.client_said(id, now_ns(), wall_now(), m); })) gone.push_back(id);
    for (int m = 0; m < 64; m++) {
      sockaddr_in who{};
      socklen_t size = sizeof who;
      char question[64];
      const ssize_t got = recvfrom(asks, question, sizeof question, 0, reinterpret_cast<sockaddr*>(&who), &size);
      if (got < 0) break;
      if (gate.answer(answer, {question, size_t(got)})) sendto(asks, answer.data(), answer.size(), 0, reinterpret_cast<sockaddr*>(&who), size);
    }
    if (read_again.exchange(false)) try {
        if (!gate.configure(setup_in(args.str("setup")))) fprintf(stderr, "nasdaq_gate: an account was changed or taken away. Everybody has to log in again\n");
      } catch (const std::exception& e) {
        fprintf(stderr, "nasdaq_gate: %s. The setup from before is still in use\n", e.what());
      }
    // ---- What to say.
    gate.tick(now_ns(), wall_now(), midnight, lines);
    if (exchange >= 0) {
      size_t took = 0;
      if (!push(exchange, gate.to_exchange(), took)) gate.exchange_lost();
      else gate.to_exchange().erase(0, took);
      if (!gate.connected()) close(std::exchange(exchange, -1));
    }
    for (auto& [id, fd] : clients) {
      soup::Server* c = gate.client(id);
      size_t took = 0;
      if (!push(fd, c->output(), took)) gone.push_back(id);
      else c->sent(now_ns(), took);
      if (c->should_close()) gone.push_back(id);
    }
    for (u32 id : gone)
      if (const auto i = clients.find(id); i != clients.end()) close(i->second), clients.erase(i), gate.client_closed(id);
    for (int fd; (fd = accept(door, nullptr, nullptr)) >= 0;) {
      // Closed at once is an answer too: try the other machine.
      if (gate.open() && clients.size() == kMost)
        if (const auto i = clients.find(gate.to_make_room()); i != clients.end()) close(i->second), gate.client_closed(i->first), clients.erase(i);
      if (!gate.open() || clients.size() == kMost) {
        close(fd);
        continue;
      }
      tune(fd);
      const int size = 64 << 10;  // The kernel has 256 MB for the whole machine, and there can be many of these.
      setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size), setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
      clients[next_client] = fd, gate.client_opened(next_client++, now_ns());
    }
    for (auto& what : gate.take_complaints()) fprintf(stderr, "nasdaq_gate: %s\n", what.c_str());
    if (gate.open() != was_open) {
      was_open = !was_open;
      if (was_open) fprintf(stderr, "nasdaq_gate: open, session %s, after %llu records\n", gate.edge().session().c_str(), (unsigned long long)log->seq());
      else fprintf(stderr, "nasdaq_gate: closed. The exchange here does not lead, or not surely\n");
    }
  }
  printf("{\"records\":%llu,\"prices\":%llu,\"ignored\":%llu,\"unsent\":%llu}\n", (unsigned long long)(log ? log->seq() : 0), (unsigned long long)(gate.edge().begun() ? gate.edge().prices().next() - 1 : 0),
         (unsigned long long)gate.ignored, (unsigned long long)unsent);
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "nasdaq_gate: %s\n", e.what());
  return 1;
}
