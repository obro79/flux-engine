// The exchange program: real sockets and a real log around the two Nodes.
//
// This thread takes orders, logs, matches and sends. A second thread follows the
// log and answers repair requests, so no request can hold up an order.
// Everything binds to 127.0.0.1. There are no passwords: whoever can connect can
// claim to be any trader.
#include <thread>

#include "venue.hpp"
#include "venue_net.hpp"
using namespace flux;

namespace {
size_t command_size(const char* p, size_t have) {
  if (have < sizeof(Command)) return 0;
  Command c;
  memcpy(&c, p, sizeof c);
  if (c.magic != kCommandMagic) throw std::invalid_argument("not a command");
  return sizeof c;
}
size_t ask_size(const char* p, size_t have) {
  Packet h;
  std::string_view body;
  if (have < sizeof h) return 0;
  if (!read_packet({p, sizeof h}, h, body)) throw std::invalid_argument("not a request");
  return sizeof h;
}
int until(i64 wake) { return int(std::clamp<i64>((wake - now_ns()) / 1'000'000, 0, 1000)); }

struct Real : World {
  Door door;
  LogWriter& log;
  int port_a, port_b, udp = multicast_sender();
  i64 alarm = 0, sync_ns, saved = 0;
  u64 logged = 0, unsent = 0;
  // For the crash tests: die by SIGKILL at an exact point, from the Nth command on.
  std::string die_at;
  u64 die_on = 0;

  Real(int port, LogWriter& l, int a, int b, i64 sync) : door(port, command_size, false), log(l), port_a(a), port_b(b), sync_ns(sync) {}
  void die(const char* point) {
    if (die_on && logged >= die_on && die_at == point) kill(getpid(), SIGKILL);
  }
  i64 now() override { return now_ns(); }
  void wake_at(i64 t) override { alarm = t; }
  void flush() override { log.sync(true); }  // Waits until all of it is on the disk.
  // The same without waiting, for while people trade. Call it often. A finished
  // file goes to the disk at once. In the file in use, the page being written has
  // to wait for the next time, so twice in sync_ns makes sure that nothing waits
  // longer than that.
  void save() {
    log.tidy();
    if (!sync_ns || now() - saved < sync_ns / 2) return;
    saved = now();
    log.sync();
  }
  void append(std::string_view record) override {
    logged++;
    die("before-log");
    Rec r{};
    r.len = u32(record.size());
    r.kind = Frame;
    r.t = now_ns();
    log.add(r, record.data());
    die("after-log");
  }
  void send(NodeId to, std::string_view m) override {
    if (to != kLineA && to != kLineB) return door.send(to, m);
    if (to == kLineA) door.flush();  // Answers to traders are ahead of this in line.
    auto at = group(int(to - kLineA), to == kLineA ? port_a : port_b);
    // A full buffer loses the packet, exactly as a network would. Repair covers it.
    if (sendto(udp, m.data(), m.size(), 0, reinterpret_cast<sockaddr*>(&at), sizeof at) < 0) unsent++;
  }
};

struct RepairWorld : World {
  Door door;
  explicit RepairWorld(int port) : door(port, ask_size, true) {}
  i64 now() override { return now_ns(); }
  void wake_at(i64) override {}
  void flush() override {}
  void append(std::string_view) override {}
  void send(NodeId to, std::string_view m) override { door.send(to, m); }
};

Command command_in(const Rec& r, const char* payload) {
  Command c;
  if (r.len != sizeof c) throw std::runtime_error("this log does not hold exchange commands");
  memcpy(&c, payload, sizeof c);
  return c;
}
void repair(const std::string& dir, RepairWorld& world, u64 old, const std::atomic<bool>& done) {
  RepairNode node;
  LogReader log(dir, 'V');
  Rec r;
  const char* p;
  while (!done) {
    int n = 0;
    while (n < 10'000 && log.next(r, p)) node.follow(command_in(r, p), r.seq <= old), n++;
    world.door.serve(n ? 0 : 1, [&](NodeId from, std::string_view m) { node.receive(world, from, m); });
    world.door.flush();
  }
}

// Rebuilds everything from the log and writes it out, for tests to compare.
void audit(const std::string& dir, const std::string& out) {
  VenueNode venue;
  std::vector<Md> md;
  std::vector<Event> events;
  Matcher again;
  LogReader log(dir, 'V');
  Rec r;
  const char* p;
  u64 commands = 0;
  auto open = [&](const char* name) {
    FILE* f = fopen((out + name).c_str(), "wb");
    if (!f) fail("write audit");
    return f;
  };
  FILE *all = open(".commands"), *changes = open(".md"), *reports = open(".reports"), *levels = open(".book");
  i64 began = now_ns();
  while (log.next(r, p)) commands++, venue.restore(command_in(r, p));
  double seconds = double(now_ns() - began) / 1e9;
  LogReader second(dir, 'V');
  while (second.next(r, p)) {
    Command c = command_in(r, p);
    fwrite(&c, sizeof c, 1, all);
    if (is_session_mark(c)) continue;
    events.clear(), md.clear();
    again.apply(c, events);
    add_market_data(events, c.t, md);
    fwrite(md.data(), sizeof(Md), md.size(), changes);
  }
  for (u16 t = 1; t < kTraders; t++)
    for (auto& x : venue.reports(t)) fwrite(&x, sizeof x, 1, reports);
  venue.book().each_level([&](u8 s, u32 price, u64 qty, u32) { fprintf(levels, "%u %u %llu\n", s, price, (unsigned long long)qty); });
  for (FILE* f : {all, changes, reports, levels}) fclose(f);
  printf("{\"commands\":%llu,\"changes\":%llu,\"resting\":%zu,\"replay_per_second\":%.0f}\n", (unsigned long long)commands, (unsigned long long)venue.changes(),
         venue.book().resting(), double(commands) / seconds);
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"dir", ""}, {"port", "7101"}, {"repair-port", "7102"}, {"feed-port-a", "7103"}, {"feed-port-b", "7104"}, {"file-mb", "64"}, {"sync-ms", "1000"},
                         {"spin", "0"}, {"die-at", ""}, {"die-on", "0"}, {"audit", ""}});
  stop_on_signals();
  const std::string dir = args.str("dir");
  if (dir.empty()) throw std::runtime_error("--dir is needed");
  if (!args.str("audit").empty()) return audit(dir, args.str("audit")), 0;

  need_files(2 * Door::kMost + 64);  // The 64 are for the log and its readers, the price lines and the doors.
  LogWriter log(dir, 'V', u64(args.num("file-mb")) << 20);  // Also cuts off a half-written last record.
  Real world(int(args.num("port")), log, int(args.num("feed-port-a")), int(args.num("feed-port-b")), args.num("sync-ms") * 1'000'000);
  RepairWorld helper(int(args.num("repair-port")));
  // Started before our own replay, so that both catch up at the same time.
  std::atomic<bool> done{false};
  std::thread second([&, old = log.seq()] {
    try {
      repair(dir, helper, old, done);
    } catch (const std::exception& e) {
      fprintf(stderr, "venue repair: %s\n", e.what());
      _exit(1);  // Never run on without a repair service.
    }
  });
  struct Finish {  // However this function ends, the thread ends first.
    std::atomic<bool>& done;
    std::thread& thread;
    ~Finish() {
      done = true;
      thread.join();
    }
  } finish{done, second};
  VenueNode venue;
  {
    LogReader old(dir, 'V');
    Rec r;
    const char* p;
    while (old.next(r, p)) venue.restore(command_in(r, p));
    if (old.seq() != log.seq()) throw std::runtime_error("the log could not be read to its end");
  }
  venue.start(world, "");
  world.die_at = args.str("die-at"), world.die_on = u64(args.num("die-on")), world.logged = 0;
  fprintf(stderr, "venue: ready after %llu records%s%s\n", (unsigned long long)log.seq(), log.damage().empty() ? "" : ". DAMAGED log cut, copy kept at ", log.damage().c_str());

  // A connection is logged in, or it is told why not and closed. So those who
  // never log in get no turns that an honest trader has to wait for.
  auto take = [&](NodeId from, std::string_view m) {
    Command c;
    memcpy(&c, m.data(), sizeof c);
    venue.receive(world, from, m);
    if (!venue.logged_in(from, c)) throw std::invalid_argument("not logged in");
  };
  const bool spin = args.num("spin");
  while (!stopping) {
    world.door.serve(spin ? 0 : until(world.alarm), take);
    if (now_ns() >= world.alarm) venue.wake(world), world.save();
    world.door.flush();
    world.die("after-send");
  }
  world.flush();
  printf("{\"commands\":%llu,\"changes\":%llu,\"unsent\":%llu,\"kicked\":%llu}\n", (unsigned long long)world.logged, (unsigned long long)venue.changes(),
         (unsigned long long)world.unsent, (unsigned long long)world.door.kicked);
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "venue: %s\n", e.what());
  return 1;
}
