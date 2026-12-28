// Lets programs that speak Nasdaq's published formats trade on our exchange: orders in OUCH
// 5.0 over SoupBinTCP, prices in ITCH 5.0 over MoldUDP64. One of these runs beside each
// exchange program, on the same machine, and reads its log. nasdaq/gate.hpp decides
// everything; this has the sockets and files.
//
//   nasdaq_gate --dir d0 --exchange 7111 --setup stocks.txt --port 7131 --ask-port 7132 --feed-port-a 7133 --feed-port-b 7134
//
// --dir is that of `venue` or `safe`. The messages of the day and what is needed to go on after
// a kill are in its folder "streams" (nasdaq/saved.hpp). The exchange may forget the old part of
// its log: a gateway that was away for longer than --keep-mb of it asks the one on the other
// machine. For that each has a --give-port, and --other is the one of the other gateway.
// --store is the one of `safe`. With memory nothing is promised about a power cut, and the drive is not asked to
// empty its cache, which would hold up the exchange. What is damaged after one is seen by its checksum.
// kill -HUP makes it read the setup again. Everything is on 127.0.0.1.
#include <sched.h>
#include <sys/wait.h>

#include <csignal>
#include <ctime>
#include <fstream>
#include <sstream>

#include "nasdaq/gate.hpp"
#include "nasdaq/gate_files.hpp"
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
struct Socket {  // Closed however we leave.
  int fd = -1;
  explicit Socket(int f = -1) : fd(f) {}
  Socket(Socket&& o) noexcept : fd(std::exchange(o.fd, -1)) {}
  Socket& operator=(Socket&& o) noexcept { return std::swap(fd, o.fd), *this; }
  ~Socket() {
    if (fd >= 0) ::close(fd);
  }
};
// Can the log be read from the record after this one? From the first one, if it is Place{}.
bool in_log(const std::string& dir, char name, const Place& at) {
  if (!at.seq) return map_log(log_path(dir, name, 1)).word(0);
  try {
    return LogReader(dir, name, at).resume();
  } catch (const std::exception&) {
    return false;
  }
}
// The other gateway, when it asks.
struct Giver {
  Socket door, link;
  nasdaq::Giving say;
  bool save = false;  // It needs a newer state than there is.
  void look(nasdaq::Disk& disk, u64 followed, bool knocks, bool ready) {
    ready |= say.in.size() >= sizeof(nasdaq::Question);  // It came while the answer before was still on its way.
    if (const int fd = knocks ? accept(door.fd, nullptr, nullptr) : -1; fd >= 0) tune(fd), link = Socket(fd), say = {}, ready = false;  // There is only one other.
    if (link.fd < 0 || !ready) return;
    std::string_view heard;
    size_t took = 0;
    const bool fine = pull(link.fd, [&](std::string_view m) { heard = m; }) && say.hear(disk, followed, save, heard) && push(link.fd, say.out, took);
    say.out.erase(0, took);
    if (!fine) link = Socket();
  }
  // The same for a gateway that has not begun yet, and has no list of all its sockets.
  void look(nasdaq::Disk& disk) {
    std::array<pollfd, 2> p{{{door.fd, POLLIN, 0}, {link.fd, short(say.out.empty() ? POLLIN : POLLOUT), 0}}};
    if (poll(p.data(), p.size(), 0) > 0) look(disk, 0, p[0].revents, p[1].revents);
  }
};
// One question to the other gateway. Empty: no answer. It can be asking us just now, and would wait for us as we do
// for it. So whoever waits here answers too.
std::string ask_other(Socket& link, const std::string& port, const nasdaq::Question& q, nasdaq::Disk& disk, Giver& giver) {
  if (link.fd < 0) {
    link.fd = open_link(port, false);
    if (link.fd < 0) return {};
    const timeval moment{0, 5000};
    fcntl(link.fd, F_SETFL, 0), setsockopt(link.fd, SOL_SOCKET, SO_RCVTIMEO, &moment, sizeof moment);
  }
  std::string in(sizeof(nasdaq::AnswerHead), 0);
  auto fill = [&](size_t from) {
    for (i64 heard = now_ns(); from < in.size() && !stopping;) {
      const ssize_t n = recv(link.fd, in.data() + from, in.size() - from, 0);
      if (n > 0) from += size_t(n), heard = now_ns();
      else if (!n || (errno != EAGAIN && errno != EINTR) || now_ns() - heard > 1'000'000'000) return false;
      else giver.look(disk);
    }
    return from == in.size();
  };
  nasdaq::AnswerHead h{};
  bool fine = ::send(link.fd, &q, sizeof q, 0) == sizeof q && fill(0);
  if (fine) memcpy(&h, in.data(), sizeof h), fine = h.size <= nasdaq::kPiece;
  if (fine) in.resize(sizeof h + h.size), fine = fill(sizeof h);
  if (!fine) link = Socket(), in.clear();
  return in;
}
// Saves what the gateway is now, in a copy of this program (fork), so that nobody waits. The copy has
// our memory as it is at this moment. It also has our lock on the folder, so the next gateway begins after it is
// done. It does not keep the one that says that a gateway is alive.
class Saver {
  const std::string dir_;
  const i64 every_;
  const int alive_;
  pid_t copy_ = 0;
  i64 began_ = 0, due_ = 0;

 public:
  Saver(std::string dir, i64 every, int alive = -1) : dir_(std::move(dir)), every_(every), alive_(alive) {}
  // Call this all the time. If it looked only when the next one is wanted, all the time until then would count as
  // time that saving took. After a quiet hour nothing was saved for another hour, and the log forgot what it needed.
  void look(i64 now) {
    if (copy_ > 0 && waitpid(copy_, nullptr, WNOHANG)) copy_ = 0, due_ = std::max(began_ + every_, now + (now - began_));  // It rests for as long as that took.
  }
  bool may(i64 now) { return look(now), copy_ <= 0 && now >= due_; }
  // `full`: this log file is full, and has to be on the disk too. Else a power cut could leave the state without its record.
  void save(char name, u64 full, const Place& at, nasdaq::Disk& disk, nasdaq::Tape& tape, nasdaq::Edge& edge, const std::vector<int>& sockets) {
    began_ = now_ns();
    fflush(stderr);
    if ((copy_ = fork()) < 0) return complain(strerror(errno));
    if (copy_) return;
    for (int fd : sockets) close(fd);  // Or our clients would not notice if we die now.
    if (alive_ >= 0) close(alive_);
    signal(SIGTERM, SIG_IGN), signal(SIGINT, SIG_IGN);  // It ends soon.
    try {
      if (full) {
        const Map log = map_log(log_path(dir_, name, full));
        if (!log) throw std::runtime_error("the log file is gone");
        log.save(0, log.size(), log.fd());
      }
      disk.keep(at.seq, nasdaq::pack(at, tape, edge));
      _exit(0);
    } catch (const std::exception& e) {
      complain(e.what()), _exit(1);
    }
  }
  static void complain(const char* why) { fprintf(stderr, "nasdaq_gate: could not save its state: %s. Will try again after another log file\n", why); }
  ~Saver() {
    if (copy_ > 0) waitpid(copy_, nullptr, 0);
  }
};

// One life. It ends when somebody stops it, or with StartAgain if something that it needs is gone or damaged.
void live(const Args& args, nasdaq::Disk& disk, int alive, bool again) {
  static constexpr size_t kMost = 512;  // Connections.
  static constexpr i64 kAwake = 150'000;  // Nanoseconds. Most orders are in the log by then.
  const std::string dir = args.str("dir"), other = args.str("other");
  // ---- The way to begin. Nobody can connect meanwhile, so everybody goes to the other machine.
  char name = 0;
  while (!stopping && !name) {
    if (std::filesystem::exists(dir)) name = !log_files(dir, 'R').empty() ? 'R' : !log_files(dir, 'V').empty() ? 'V' : 0;  // R: the released log of a pair.
    // Is the first record not there yet? If the log came with a snapshot it never will be: such a log has a hole in front.
    if (name && snapshot::all(dir, name).empty() && !map_log(log_path(dir, name, 1)).word(0)) name = 0;
    if (!name) usleep(1000);
  }
  nasdaq::Finder finder(disk, [&](const Place& at) { return in_log(dir, name, at); }, !other.empty(), again);
  std::optional<nasdaq::Beginning> begin;
  Socket to_other;
  Giver giver;  // Before the search: if both gateways lack something, each needs the other one while it searches itself.
  if (args.num("give-port")) giver.door = Socket(listening(int(args.num("give-port")), SOCK_STREAM));
  for (std::string said; !stopping && !(begin = finder.find(now_ns()));) {
    if (auto what = std::exchange(finder.complaint, {}); !what.empty() && what != said) fprintf(stderr, "nasdaq_gate: %s\n", (said = what).c_str());
    const auto q = finder.ask(now_ns());
    if (q) finder.hear(now_ns(), ask_other(to_other, other, *q, disk, giver));
    else usleep(5000);
    giver.look(disk);
  }
  if (stopping) return;
  to_other = Socket();
  if (finder.fetched) fprintf(stderr, "nasdaq_gate: got %llu blocks of messages from the other gateway\n", (unsigned long long)finder.fetched);

  nasdaq::Gate::Times times;
  times.beat = args.num("beat-ms") * 1'000'000, times.give_up = args.num("give-up-ms") * 1'000'000, times.linger = args.num("linger-ms") * 1'000'000;
  nasdaq::Tape tape(disk);
  nasdaq::Gate gate(tape.make(), kMaxOrders, times);
  nasdaq::begin_with(disk, tape, gate.edge(), *begin);
  gate.of_a_pair = name == 'R';
  gate.configure(setup_in(args.str("setup")));
  LogReader log(dir, name, begin->at);
  begin.reset();
  Saver saver(dir, args.num("save-ms") * 1'000'000, alive);

  const Socket door(listening(int(args.num("port")), SOCK_STREAM)), asks(listening(int(args.num("ask-port")), SOCK_DGRAM));
  PriceLines prices(int(args.num("feed-port-a")), int(args.num("feed-port-b")));
  auto lines = [&](std::string_view p) {
    for (int line = 0; line < 2; line++) prices.send(line, p);  // A listener asks for what is lost.
  };

  Socket exchange;
  i64 tried = 0, looked = 0, awake = 0;
  bool was_open = false;
  std::map<u32, Socket> clients;
  u32 next_client = 1;
  std::vector<pollfd> polls;
  std::string answer;
  const bool spin = args.yes("spin");
  bool more = true;  // There is more in the log than was read at once, or a client gets more than fits into one piece.
  while (!stopping) {
    // ---- The exchange.
    if (exchange.fd < 0 && now_ns() - tried >= 100'000'000) {
      tried = now_ns();
      exchange.fd = open_link(args.str("exchange"), false);
      if (exchange.fd >= 0) tune(exchange.fd), gate.exchange_opened(tried, tried);
    }
    // ---- Whoever has something to say.
    const bool listens = gate.listens();
    polls.assign({{door.fd, POLLIN, 0}, {asks.fd, POLLIN, 0}, {exchange.fd, short(POLLIN | (gate.to_exchange().empty() ? 0 : POLLOUT)), 0},
                  {giver.door.fd, POLLIN, 0}, {giver.link.fd, short(giver.say.out.empty() ? POLLIN : POLLOUT), 0}});
    for (auto& [id, fd] : clients) {
      soup::Server* c = gate.client(id);
      more |= c && c->output().empty() && c->behind();
      polls.push_back({fd.fd, short((listens ? POLLIN : 0) | (c && !c->output().empty() ? POLLOUT : 0)), 0});
    }
    // The exchange says when something new is in its log. For the first moment after an order this waits awake, which is
    // quicker than to be woken. Not for longer, and it lets others go first: the exchange may need this very core.
    // Beside a machine that does not lead nobody says anything, and there a millisecond does not matter.
    const bool soon = gate.waits() && now_ns() < awake;
    if (soon) sched_yield();
    if (poll(polls.data(), nfds_t(polls.size()), more || spin || soon ? 0 : 1) < 0) {
      if (errno != EINTR) fail("poll");
      for (auto& p : polls) p.revents = 0;
    }
    if (exchange.fd >= 0 && polls[2].revents & ~POLLOUT && !pull(exchange.fd, [&](std::string_view m) { gate.exchange_said(now_ns(), m); })) gate.exchange_lost();
    size_t k = 5;
    std::vector<u32> gone;
    for (auto& [id, fd] : clients)
      if (const short what = polls[k++].revents; what & ~POLLOUT && !pull(fd.fd, [&](std::string_view m) { gate.client_said(id, now_ns(), wall_now(), m); })) gone.push_back(id);
    for (int m = 0; polls[1].revents && m < 64; m++) {  // Asking a socket that has nothing is not free.
      sockaddr_in who{};
      socklen_t size = sizeof who;
      char question[64];
      const ssize_t got = recvfrom(asks.fd, question, sizeof question, 0, reinterpret_cast<sockaddr*>(&who), &size);
      if (got < 0) break;
      if (gate.answer(answer, {question, size_t(got)})) sendto(asks.fd, answer.data(), answer.size(), 0, reinterpret_cast<sockaddr*>(&who), size);
    }
    // ---- The log. All answers come from there.
    int n = 0;
    saver.look(now_ns());
    auto save = [&](const Place& at, u64 full) {
      if (!saver.may(now_ns())) return;
      std::vector<int> sockets{door.fd, asks.fd, prices.socket(0), prices.socket(1), giver.door.fd, giver.link.fd, exchange.fd};
      for (auto& [id, s] : clients) sockets.push_back(s.fd);
      saver.save(name, full, at, disk, tape, gate.edge(), sockets), giver.save = false;
    };
    Rec r;
    const char* p;
    for (Command c; n < 1000; n++) {
      const Place before = log.place();
      try {
        if (!log.next(r, p)) break;
        c = command_in(r, p);
      } catch (const std::runtime_error& e) {
        fprintf(stderr, "nasdaq_gate: %s\n", e.what());
        throw StartAgain{"the log can not be read on from here"};
      }
      // The first record of another file: nothing is written to the one before any more, so it can be forced onto the disk.
      if (before.seq && log.place().file != before.file) save(before, before.file);
      gate.follow(c, {p + sizeof c, r.len - sizeof c});
    }
    if (const i64 now = now_ns(); !n && now - looked > 100'000'000) {
      looked = now;
      // A file that is open can still be read when it is gone.
      if (!std::filesystem::exists(log_path(dir, name, log.place().file))) throw StartAgain{"the log is another one now"};
    }
    more = n == 1000;
    if (!more) gate.at_end(now_ns());
    giver.look(disk, log.seq(), polls[3].revents, polls[4].revents);
    if (giver.save) save(log.place(), 0);
    if (read_again.exchange(false)) try {
        if (!gate.configure(setup_in(args.str("setup")))) fprintf(stderr, "nasdaq_gate: an account was changed or taken away. Everybody has to log in again\n");
      } catch (const std::exception& e) {
        fprintf(stderr, "nasdaq_gate: %s. The setup from before is still in use\n", e.what());
      }
    // ---- What to say.
    gate.tick(now_ns(), wall_now(), midnight);
    if (exchange.fd >= 0) {
      size_t took = 0;
      if (!push(exchange.fd, gate.to_exchange(), took)) gate.exchange_lost();
      else gate.to_exchange().erase(0, took);
      if (took) awake = now_ns() + kAwake;
      if (!gate.connected()) exchange = Socket();
    }
    for (auto& [id, fd] : clients) {
      soup::Server* c = gate.client(id);
      size_t took = 0;
      if (!push(fd.fd, c->output(), took)) gone.push_back(id);
      else c->sent(now_ns(), took);
      if (c->should_close()) gone.push_back(id);
    }
    gate.publish(now_ns(), lines);
    for (u32 id : gone)
      if (const auto i = clients.find(id); i != clients.end()) clients.erase(i), gate.client_closed(id);
    for (int fd; polls[0].revents && (fd = accept(door.fd, nullptr, nullptr)) >= 0;) {  // On Linux a call for nobody makes a socket first.
      // Closed at once is an answer too: try the other machine.
      if (gate.open() && clients.size() == kMost)
        if (const auto i = clients.find(gate.to_make_room()); i != clients.end()) gate.client_closed(i->first), clients.erase(i);
      if (!gate.open() || clients.size() == kMost) {
        close(fd);
        continue;
      }
      tune(fd);
      const int size = 64 << 10;  // The kernel has 256 MB for the whole machine, and there can be many of these.
      setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size), setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
      clients[next_client] = Socket(fd), gate.client_opened(next_client++, now_ns());
    }
    for (auto& what : gate.take_complaints()) fprintf(stderr, "nasdaq_gate: %s\n", what.c_str());
    if (gate.open() != was_open) {
      was_open = !was_open;
      if (was_open) fprintf(stderr, "nasdaq_gate: open, session %s, after %llu records\n", gate.edge().session().c_str(), (unsigned long long)log.seq());
      else fprintf(stderr, "nasdaq_gate: closed. The exchange here does not lead, or not surely\n");
    }
  }
  printf("{\"records\":%llu,\"prices\":%llu,\"ignored\":%llu,\"unsent\":%llu}\n", (unsigned long long)log.seq(), (unsigned long long)(gate.edge().begun() ? gate.edge().prices().next() - 1 : 0),
         (unsigned long long)gate.ignored, (unsigned long long)prices.unsent);
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"dir", ""}, {"exchange", "7101"}, {"setup", ""}, {"port", "7131"}, {"ask-port", "7132"}, {"feed-port-a", "7133"}, {"feed-port-b", "7134"},
                         {"give-port", "0"}, {"other", ""}, {"store", "disk"}, {"save-ms", "1000"}, {"die-at", ""}, {"die-on", "0"},
                         {"beat-ms", "250"}, {"give-up-ms", "1000"}, {"linger-ms", "10000"}, {"spin", "no"}});
  stop_on_signals();
  signal(SIGHUP, [](int) { read_again = true; });
  setenv("TZ", "America/New_York", 1), tzset();
  need_files(512 + 2 * kTraders + 64);
  const std::string dir = args.str("dir"), streams = dir + "/streams";
  if (dir.empty() || args.str("setup").empty()) throw std::runtime_error("--dir and --setup are needed");
  std::filesystem::create_directories(streams);
  if (args.str("store") != "memory" && args.str("store") != "disk") throw std::runtime_error("--store is disk or memory");
  forced = args.str("store") == "disk";
  // Two locks. The first says that a gateway is alive. The last one can have been killed while a copy of it was
  // saving, and that one has only the second. It is waited for, as long as the disk may take.
  const auto lock = [&](const char* name, int most) {
    for (int tries = 0;; tries++) try {
        return std::make_unique<Lock>(streams, name, "another nasdaq_gate runs in " + dir);
      } catch (const std::exception&) {
        if (tries == most || stopping) throw;
        if (tries == 100) fprintf(stderr, "nasdaq_gate: waits for the last one, which is dead and still saves its state\n");
        usleep(50'000);
      }
  };
  const auto alive = lock("alive", 100), only = lock("nasdaq_gate", INT_MAX);
  const pid_t me = getpid();
  void* shared = mmap(nullptr, sizeof(i64), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);  // The copies count together.
  if (shared == MAP_FAILED) fail("no memory");
  nasdaq::Folder disk(streams, [&, n = static_cast<i64*>(shared)](const char* point) {
    if (args.str("die-at") != point || ++*n < args.num("die-on")) return;
    kill(me, SIGKILL), kill(getpid(), SIGKILL);
  });
  setup_in(args.str("setup"));  // If it can not be read, now is the time to say so.
  for (bool again = false;; again = true) try {
      live(args, disk, alive->fd(), again);
      return 0;
    } catch (const StartAgain& s) {
      fprintf(stderr, "nasdaq_gate: %s. It starts again\n", s.why);
      usleep(100'000);  // Whatever is wrong, not all the time.
    }
} catch (const std::exception& e) {
  fprintf(stderr, "nasdaq_gate: %s\n", e.what());
  return 1;
}
