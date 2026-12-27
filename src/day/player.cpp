// Plays a tape into the exchange, on the tape's own clock or faster:
//
//   player --tape day.tape --notes DIR --port 7101 --speed 10
//   player --tape day.tape --notes DIR --port 7101,7111          two machines
//   player --tape day.tape --notes DIR --connections 40          the order between traders is not fixed
//   --speed 0: everything at once
//
// The rules are in player.hpp. This gives them sockets, a clock, and notes for the judge:
//
//   DIR/sent   for each line of the tape an i64: when it was first sent, or 0. It is
//              written BEFORE the line is handed to the network. So an order in the log
//              that is not in here is one that nobody sent.
//   DIR/ready  the same for when the player came to it. That less the time it was due is our
//              own lateness, also if we had too much to send at once. From then until it was
//              sent, it waited for the exchange.
//   DIR/heard  rows of 96 bytes: an i64, when it was heard, then the 88 bytes of the
//              Report as they came. Repeats, welcomes and refusals too.
//
// Times are now_ns(), which all programs on one machine share. The files are mapped into
// memory, so they survive if this program is killed. Then `heard` ends in zeros, because
// the time of a row is written last. A power cut may take the end of both.
//
// "Sent" means given to the connection. If the exchange reads slowly, it waits there. That
// is counted all the same, because a delay counts from when the line was due.
#include "player.hpp"

#include <atomic>
#include <memory>
#include <thread>

#include "../venue_net.hpp"
using namespace flux;
using namespace flux::day;

namespace {
// A file of rows that grows, with its space really set aside. The first write to a page of it can wait
// for the disk, and while the exchange writes a lot that can be long. Meanwhile we would send nothing and
// hear nothing. So a thread does that first write, a little ahead of us.
template <class T>
class Rows {
  std::string path_;
  std::unique_ptr<File> file_;
  Map map_;
  size_t room_ = 0, used_ = 0;
  std::atomic<size_t> reached_{0};
  std::atomic<bool> over_{false};
  std::thread ahead_;

  void walk_ahead(const Map& own) const {
    for (size_t done = 0; !over_; usleep(1000))
      for (const size_t end = std::min(own.size() & ~size_t(7), reached_ * sizeof(T) + (32 << 20)); done < end && !over_; done += 4096)
        __atomic_fetch_or(reinterpret_cast<volatile u64*>(own.data() + done), 0, __ATOMIC_RELAXED);  // Changes nothing.
  }
  void stop() {
    over_ = true;
    if (ahead_.joinable()) ahead_.join();
  }

 public:
  Rows(const std::string& path, size_t room) : path_(path), file_(std::make_unique<File>(path, O_RDWR | O_CREAT | O_EXCL)) {
    grow(room);
    // It has a view of its own, because ours is replaced when the file grows. Then it has nothing more to do.
    ahead_ = std::thread([this, own = Map(dup(file_->fd), room * sizeof(T), true)] { walk_ahead(own); });
  }
  ~Rows() { stop(); }
  T* at(size_t i) {
    if (i > reached_.load(std::memory_order_relaxed)) reached_.store(i, std::memory_order_relaxed);
    return reinterpret_cast<T*>(map_.data()) + i;
  }
  size_t used() const { return used_; }
  void grow(size_t room) {
    reserve(file_->fd, room_ * sizeof(T), room * sizeof(T));
    map_ = Map(dup(file_->fd), room * sizeof(T), true);
    room_ = room;
  }
  T* next() {
    if (used_ == room_) grow(room_ + std::max<size_t>(room_ / 2, 1024));
    return at(used_++);
  }
  // Gives back what was not needed.
  void end(size_t rows) {
    stop();
    map_ = Map();
    if (ftruncate(file_->fd, off_t(rows * sizeof(T)))) fail("shorten " + path_);
  }
};
struct Heard {
  i64 when;
  char report[sizeof(Report)];
};
static_assert(sizeof(Heard) == 96);

struct Notes {
  Rows<i64> ready, sent;
  Rows<Heard> heard;
  Notes(const std::string& dir, size_t lines) : ready(dir + "/ready", lines), sent(dir + "/sent", lines), heard(dir + "/heard", 1024 + lines * 5 / 2) {}
  void hear(std::string_view m, i64 now) {
    Heard* row = heard.next();
    memcpy(row->report, m.data(), sizeof row->report);
    __atomic_store_n(&row->when, now, __ATOMIC_RELEASE);  // Last: now it counts.
  }
};

struct Tape {
  Map map;
  TapeHead head;
  std::span<const TapeLine> lines;
  explicit Tape(const std::string& path) {
    const File file(path, O_RDONLY);
    struct stat s;
    if (fstat(file.fd, &s)) fail("look at " + path);
    if (size_t(s.st_size) < sizeof head) errno = 0, fail(path + " is not a tape");
    map = Map(dup(file.fd), size_t(s.st_size), false);
    memcpy(&head, map.data(), sizeof head);
    const size_t body = map.size() - sizeof head;
    if (head.magic != kTapeMagic || head.lines > body / sizeof(TapeLine) || head.trades > body / sizeof(TapeTrade) || body != head.lines * sizeof(TapeLine) + head.trades * sizeof(TapeTrade))
      errno = 0, fail(path + " is not a tape, or not all of it");
    if (crc32(map.data() + sizeof head, body) != head.crc) errno = 0, fail(path + " is damaged");
    lines = {reinterpret_cast<const TapeLine*>(map.data() + sizeof head), head.lines};
  }
};

struct Desk : Player {
  Notes& notes;
  i64 heard_at = 0;               // The time in the notes of the report at hand.
  Histogram ready, late, answer;  // Came to it, sent it and got the answer, each less when it was due.
  Desk(const Tape& tape, const Config& c, Notes& n) : Player(tape.head, tape.lines, c), notes(n), timed_(tape.head.standing) {}
  void on_ready(World& w, size_t line) override {
    const i64 now = w.now();
    __atomic_store_n(notes.ready.at(line), now, __ATOMIC_RELEASE);
    if (line >= timed_) ready.add(now - due(line));
  }
  void on_first_send(World& w, size_t line) override {
    const i64 now = w.now();
    __atomic_store_n(notes.sent.at(line), now, __ATOMIC_RELEASE);
    if (line >= timed_) late.add(now - due(line));
  }
  void on_report(World&, const Report& r, bool fresh) override {
    if (!fresh || !r.request) return;
    if (const size_t line = line_of(r.trader, r.request); line >= timed_) answer.add(heard_at - due(line));
  }
  void on_begin(World&, i64 start) override { fprintf(stderr, "player: the first timed line is due at %lld\n", (long long)start); }

 private:
  const size_t timed_;
};

size_t report_size(const char* p, size_t have) {
  if (have < sizeof(Report)) return 0;
  Report r;
  memcpy(&r, p, sizeof r);
  if (r.magic != kReportMagic) throw std::invalid_argument("not a report");
  return sizeof r;
}

// One connection at a time. An exchange that is frozen does not take new ones, and with 40
// of them we can not wait for each. So it is begun, and what is sent meanwhile is kept.
struct Connection {
  NodeId number = 0;  // 0: none was ever asked for.
  int dialing = -1;
  std::string early;
  std::unique_ptr<Pipe> pipe;

  void end() {
    pipe.reset(), early.clear();
    if (dialing >= 0) close(std::exchange(dialing, -1));
  }
  void dial(NodeId as, int port) {
    end(), number = as;
    const auto to = local(port);
    if ((dialing = socket(AF_INET, SOCK_STREAM, 0)) < 0) fail("open a socket");
    fcntl(dialing, F_SETFL, O_NONBLOCK);
    if (connect(dialing, reinterpret_cast<const sockaddr*>(&to), sizeof to) && errno != EINPROGRESS) end();
  }
  void put(std::string_view m) { pipe ? pipe->put(m) : void(early.append(m)); }
  bool there() const { return pipe || dialing >= 0; }
  pollfd ask() const {
    if (dialing >= 0) return {dialing, POLLOUT, 0};
    return {pipe ? pipe->fd() : -1, short(POLLIN | (pipe && pipe->held() ? POLLOUT : 0)), 0};
  }
  void dialed() {  // Something has become of it.
    int bad = 0;
    socklen_t n = sizeof bad;
    if (getsockopt(dialing, SOL_SOCKET, SO_ERROR, &bad, &n) || bad) return end();
    pipe = std::make_unique<Pipe>(std::exchange(dialing, -1));
    pipe->put(std::exchange(early, {}));
  }
};
struct Real : World {
  std::vector<int> ports;
  const Player* player = nullptr;
  std::vector<Connection> ways;
  i64 alarm = 0;

  explicit Real(const std::string& list) {
    for (size_t at = 0; at <= list.size();) {
      const size_t end = std::min(list.find(',', at), list.size());
      ports.push_back(std::stoi(list.substr(at, end - at)));
      at = end + 1;
    }
  }
  i64 now() override { return now_ns(); }
  void wake_at(i64 t) override { alarm = t; }
  void append(std::string_view) override {}
  void flush() override {}
  void send(NodeId to, std::string_view m) override {
    Connection& c = ways[player->way_of(to)];
    if (c.number != to) c.dial(to, ports[Player::machine_of(to)]);  // Ends the old one first, so that we never have two.
    if (c.there()) c.put(m);  // Or it is lost, and the loop below says so.
  }
};
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"tape", ""}, {"notes", ""}, {"port", "7101"}, {"speed", "1"}, {"connections", "1"}, {"most", "65536"}, {"quiet-ms", "50"}, {"pause-ms", "100"}, {"give-up-ms", "60000"}});
  stop_on_signals();
  if (args.str("tape").empty() || args.str("notes").empty()) throw std::runtime_error("--tape and --notes are needed");
  const Tape tape(args.str("tape"));
  Real world(args.str("port"));
  Player::Config config;
  const double speed = std::stod(args.str("speed"));
  config.speed = u64(speed * 1000 + 0.5);
  if (!(speed >= 0 && speed <= 1e6) || (speed > 0 && !config.speed)) throw std::runtime_error("--speed is 0, or from 0.001 to a million");
  config.ways = u32(args.num("connections")), config.machines = u32(world.ports.size()), config.most = u64(args.num("most"));
  config.quiet = args.num("quiet-ms") * 1'000'000, config.pause = args.num("pause-ms") * 1'000'000;
  if (config.quiet <= 0 || config.pause < 0) throw std::runtime_error("--quiet-ms is more than 0, --pause-ms at least 0");
  const i64 give_up = args.num("give-up-ms") * 1'000'000;

  const std::string dir = args.str("notes");
  std::filesystem::create_directories(dir);
  // A full disk would end the exchange too, which writes to the same one. So leave it something.
  const u64 need = tape.head.lines * (2 * sizeof(i64) + sizeof(Heard) * 5 / 2);
  if (std::filesystem::space(dir).available < need + (u64(1) << 30)) throw std::runtime_error("the notes need " + std::to_string(need >> 20) + " MB, and less than 1 GB would be left on the disk");
  Notes notes(dir, tape.head.lines);
  Desk player(tape, config, notes);
  need_files(player.ways() + 64);
  world.player = &player, world.ways.resize(player.ways());

  player.start(world, "");
  // If this program itself stood still, the run says nothing about the exchange.
  i64 stood_still = 0, top = now_ns(), waited = 0, moved = top;
  u64 answered = 0;
  std::vector<pollfd> polls;
  while (!stopping && !player.finished()) {
    const i64 now = now_ns();
    const i64 stood = now - top - waited;
    stood_still = std::max(stood_still, stood);
    if (stood > 10'000'000) moved += stood;  // We could not have heard an answer meanwhile. It may be here already.
    top = now;
    if (answered != player.answered() || !player.owed()) answered = player.answered(), moved = now;
    if (now - moved > give_up) throw std::runtime_error("nothing was answered for " + std::to_string(give_up / 1'000'000) + " ms, after " + std::to_string(answered) + " of " + std::to_string(tape.head.lines) + " lines");
    // The system wakes us up to a millisecond late, so the last one is waited for awake.
    const int ms = int(std::clamp<i64>((world.alarm - now) / 1'000'000, 0, 50));
    waited = ms * 1'000'000;
    polls.clear();
    for (auto& c : world.ways) polls.push_back(c.ask());
    if (poll(polls.data(), nfds_t(polls.size()), ms) < 0 && errno != EINTR) fail("poll");
    for (size_t k = 0; k < polls.size(); k++) {  // First what was heard. It may make sending needless.
      Connection& c = world.ways[k];
      if (!c.number) continue;
      if (c.dialing >= 0 && polls[k].revents) c.dialed();
      const auto take = [&](std::string_view m) {
        notes.hear(m, player.heard_at = now_ns());
        player.receive(world, c.number, m);
      };
      if (c.pipe && !c.pipe->read(report_size, [] { return true; }, take)) c.end();
      if (!c.there()) player.broken(world, c.number);
    }
    if (now_ns() >= world.alarm) player.wake(world);
    for (auto& c : world.ways)
      if (c.pipe && !c.pipe->flush()) c.end();
  }
  const bool whole = player.finished();
  notes.ready.end(tape.head.lines), notes.sent.end(tape.head.lines);
  notes.heard.end(notes.heard.used());
  printf("{\"finished\":%s,\"lines\":%llu,\"answered\":%llu,\"heard\":%zu,\"start\":%lld,\"program\":%lld,\"connections\":%zu,\"opened\":%llu,\"sent_again\":%llu,\"stood_still_ms\":%.3f,\"ready\":%s,\"late\":%s,\"answer\":%s}\n",
         whole ? "true" : "false", (unsigned long long)tape.head.lines, (unsigned long long)player.answered(), notes.heard.used(), (long long)player.began_at(), (long long)player.program(), player.ways(),
         (unsigned long long)player.opened(), (unsigned long long)player.again(), double(stood_still) / 1e6, player.ready.json().c_str(), player.late.json().c_str(), player.answer.json().c_str());
  return whole ? 0 : 1;
} catch (const std::exception& e) {
  fprintf(stderr, "player: %s\n", e.what());
  return 1;
}
