// Plays a tape through nasdaq_gate, in Nasdaq's published formats:
//
//   nasdaq_player --tape day.tape --notes DIR --port 7131 --speed 10
//   nasdaq_player --tape day.tape --notes DIR --port 7131,7141       two machines
//   nasdaq_player --tape day.tape --setup FILE                       only writes the setup for nasdaq_gate
//
// The rules are in nasdaq_player.hpp. This gives them sockets, a clock, and notes for the judge:
//
//   DIR/sent, DIR/ready   for each line of the tape an i64, as player.cpp has them
//   DIR/answered          the same for when its answer was heard, for the runner. 0: none. Less than 0: there
//                         is none, because a cancel came too late, and this is when we knew
//   DIR/heard             every message of OUCH as it came, with its number: Noted in play_files.hpp
#include <atomic>
#include <fstream>
#include <sstream>

#include "../venue_net.hpp"
#include "nasdaq_player.hpp"
#include "play_files.hpp"
using namespace flux;
using namespace flux::day;

namespace {
struct Desk : NasdaqPlayer {
  NoteRows<i64> ready_at, sent_at, answered_at;
  Notebook book;
  Histogram ready, late, answer;
  const size_t timed;
  Desk(const Tape& tape, const Config& c, const std::string& dir)
      : NasdaqPlayer(tape.head, tape.lines, c), ready_at(dir + "/ready", tape.lines.size()), sent_at(dir + "/sent", tape.lines.size()), answered_at(dir + "/answered", tape.lines.size()),
        book(dir + "/heard", (1 << 20) + tape.lines.size() * 140), timed(tape.head.standing) {}
  static void put(NoteRows<i64>& to, size_t line, i64 now) { __atomic_store_n(to.at(line), now, __ATOMIC_RELEASE); }
  void on_ready(i64 now, size_t line) override {
    put(ready_at, line, now);
    if (line >= timed) ready.add(now - due(line));
  }
  void on_first_send(i64 now, size_t line) override {
    put(sent_at, line, now);
    if (line >= timed) late.add(now - due(line));
  }
  void on_message(i64 now, u16 trader, u64 number, std::string_view m) override { book.note(now, number, trader, m); }
  void on_answer(i64 now, size_t line, bool silent) override {
    put(answered_at, line, silent ? -now : now);
    if (line >= timed && !silent) answer.add(now - due(line));
  }
  void on_begin(i64 start) override { fprintf(stderr, "player: the first timed line is due at %lld\n", (long long)start); }
};

// An exchange that is frozen does not take connections, and we can not wait for it. So it is only begun here.
struct Link {
  int fd = -1;
  bool there = false;
  void end() {
    if (fd >= 0) close(std::exchange(fd, -1));
    there = false;
  }
  void dial(int port) {
    end();
    const auto to = local(port);
    if ((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) fail("open a socket");
    tune(fd);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof to) && errno != EINPROGRESS) end();
  }
  bool dialed() {
    int bad = 0;
    socklen_t n = sizeof bad;
    return there = !getsockopt(fd, SOL_SOCKET, SO_ERROR, &bad, &n) && !bad;
  }
};

void write_setup(const std::string& path, const Tape& tape) {
  std::vector<bool> stock(kStocks), trader(kTraders);
  for (const TapeLine& l : tape.lines)
    if (l.stock < kStocks && l.trader < kTraders) stock[l.stock] = trader[l.trader] = true;
  std::ofstream f(path);
  f << "# Made from a tape.\n";
  for (u16 s = 1; s < kStocks; s++)
    if (stock[s]) f << "stock " << s << " " << stock_name(s) << "\n";
  for (u16 t = 1; t < kTraders; t++)
    if (trader[t]) f << "account " << user_name(t) << " " << password(t) << " " << t << " F" << t << "\n";
  if (!f.flush()) fail("write " + path);
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"tape", ""}, {"notes", ""}, {"setup", ""}, {"port", "7131"}, {"speed", "1"}, {"most", "4096"}, {"quiet-ms", "100"}, {"pause-ms", "100"}, {"give-up-ms", "60000"}, {"wait", "yes"}});
  stop_on_signals();
  if (args.str("tape").empty() || args.str("notes").empty() == args.str("setup").empty()) throw std::runtime_error("--tape and --notes are needed, or --tape and --setup");
  const Tape tape(args.str("tape"));
  if (!args.str("setup").empty()) {
    struct Looks final : NasdaqPlayer {
      using NasdaqPlayer::NasdaqPlayer;
    } looks(tape.head, tape.lines, {});  // It refuses a tape that can not be said in OUCH, before anything runs.
    return write_setup(args.str("setup"), tape), 0;
  }
  std::vector<int> ports;
  std::stringstream list(args.str("port"));
  for (std::string p; std::getline(list, p, ',');) ports.push_back(std::stoi(p));
  NasdaqPlayer::Config config;
  const double speed = std::stod(args.str("speed"));
  config.speed = u64(speed * 1000 + 0.5);
  if (!(speed >= 0 && speed <= 1e6) || (speed > 0 && !config.speed)) throw std::runtime_error("--speed is 0, or from 0.001 to a million");
  config.machines = u32(ports.size()), config.most = u64(args.num("most")), config.wait = args.yes("wait");
  config.quiet = args.num("quiet-ms") * 1'000'000, config.pause = args.num("pause-ms") * 1'000'000;
  if (config.quiet <= 0 || config.pause < 0) throw std::runtime_error("--quiet-ms is more than 0, --pause-ms at least 0");
  const i64 give_up = args.num("give-up-ms") * 1'000'000;

  const std::string dir = args.str("notes");
  std::filesystem::create_directories(dir);
  // A full disk would end the exchange too, which writes to the same one. So leave it something.
  const u64 need = tape.head.lines * (3 * sizeof(i64) + 140);
  if (std::filesystem::space(dir).available < need + (u64(1) << 30)) throw std::runtime_error("the notes need " + std::to_string(need >> 20) + " MB, and less than 1 GB would be left on the disk");
  Desk player(tape, config, dir);
  need_files(player.accounts() + 64);
  std::vector<Link> links(player.accounts());
  std::vector<pollfd> polls(links.size());
  std::vector<char> buffer(1 << 18);

  // If this program itself stood still, the run says nothing about the exchange.
  i64 stood_still = 0, top = now_ns(), waited = 0, moved = top;
  u64 answered = 0;
  while (!stopping && !player.finished()) {
    i64 now = now_ns();
    const i64 stood = now - top - waited;
    stood_still = std::max(stood_still, stood);
    if (stood > 10'000'000) moved += stood;  // We could not have heard an answer meanwhile. It may be here already.
    top = now;
    if (answered != player.answered() || !player.owed()) answered = player.answered(), moved = now;
    if (now - moved > give_up) throw std::runtime_error("nothing was answered for " + std::to_string(give_up / 1'000'000) + " ms, after " + std::to_string(answered) + " of " + std::to_string(tape.head.lines) + " lines");
    for (size_t a = 0; a < links.size(); a++) {
      if (links[a].fd >= 0 && !player.still_open(a)) links[a].end();
      if (!player.wants_connection(a, now)) continue;
      links[a].dial(ports[player.opening(a, now)]);
      if (links[a].fd < 0) player.broken(a, now);
    }
    // The system wakes us up to a millisecond late, so the last one is waited for awake.
    const int ms = int(std::clamp<i64>((player.alarm() - now) / 1'000'000, 0, 50));
    waited = ms * 1'000'000;
    for (size_t a = 0; a < links.size(); a++) polls[a] = {links[a].fd, short((links[a].there ? POLLIN : 0) | (!links[a].there || !player.output(a).empty() ? POLLOUT : 0)), 0};
    if (poll(polls.data(), nfds_t(polls.size()), ms) < 0 && errno != EINTR) fail("poll");
    now = now_ns();
    for (size_t a = 0; a < links.size(); a++) {  // First what was heard. It may make sending needless.
      Link& l = links[a];
      if (l.fd < 0 || !polls[a].revents) continue;
      if (!l.there && !l.dialed()) {
        l.end(), player.broken(a, now);
        continue;
      }
      while (player.still_open(a)) {
        const ssize_t n = recv(l.fd, buffer.data(), buffer.size(), 0);
        if (n > 0) player.heard(a, now_ns(), {buffer.data(), size_t(n)});
        else if (!n || (errno != EAGAIN && errno != EINTR)) player.broken(a, now_ns());
        if (n < ssize_t(buffer.size())) break;
      }
    }
    player.tick(now_ns());
    for (size_t a = 0; a < links.size(); a++) {
      Link& l = links[a];
      if (!l.there || !player.still_open(a)) continue;
      const std::string_view out = player.output(a);
      size_t took = 0;
      bool fine = true;
      while (fine && took < out.size()) {
        const ssize_t n = ::send(l.fd, out.data() + took, out.size() - took, 0);
        if (n >= 0) took += size_t(n);
        else if (errno == EAGAIN || errno == EINTR || errno == ENOBUFS) break;
        else fine = false;
      }
      if (took) player.took(a, now_ns(), took);
      if (!fine) player.broken(a, now_ns());
    }
  }
  const bool whole = player.finished();
  for (auto* rows : {&player.ready_at, &player.sent_at, &player.answered_at}) rows->end(tape.head.lines);
  player.book.end();
  const auto n = [](u64 x) { return static_cast<unsigned long long>(x); };
  printf("{\"finished\":%s,\"lines\":%llu,\"answered\":%llu,\"heard\":%llu,\"start\":%lld,\"accounts\":%zu,\"opened\":%llu,\"sent_again\":%llu,\"stood_still_ms\":%.3f,\"enter\":%llu,\"replace\":%llu,\"cancel\":%llu,\"silent\":%llu,\"queries\":%llu,\"waited\":%llu,\"ready\":%s,\"late\":%s,\"answer\":%s}\n",
         whole ? "true" : "false", n(tape.head.lines), n(player.answered()), n(player.book.count()), (long long)player.began_at(), player.accounts(), n(player.opened()), n(player.again()), double(stood_still) / 1e6,
         n(player.count(NasdaqPlayer::Way::Enter)), n(player.count(NasdaqPlayer::Way::Swap)), n(player.count(NasdaqPlayer::Way::Less)), n(player.silent()), n(player.queries()), n(player.waited()),
         player.ready.json().c_str(), player.late.json().c_str(), player.answer.json().c_str());
  return whole ? 0 : 1;
} catch (const std::exception& e) {
  fprintf(stderr, "player: %s\n", e.what());
  return 1;
}
