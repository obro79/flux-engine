// One machine of the exchange that runs on two: real sockets and files around
// SafeVenue. The witness is the program `pair --id 2`.
//
//   safe --id 0 --dir d0 --new yes --port 7111 --repair-port 7112 --listen 127.0.0.1:7200
//        --peers 127.0.0.1:7200,127.0.0.1:7201,127.0.0.1:7202
//
// Both machines send prices to the same two multicast groups, but only the one
// that leads sends any. Each has its own port for orders and for repair. The one
// that follows refuses traders and does not answer questions.
//
// One thread does everything but repair. It has two sets of connections and can
// wait at only one of them, so it waits where the next useful thing must come from:
// at the other machine while something of ours is on its way there, or if we
// follow, and at the traders otherwise. This holds up no order. The pair has one
// batch on its way at a time, so an order that came meanwhile could not leave.
//
// --store disk     An answer waits until both machines have the order on their disks.
//                  Survives the loss of either machine, and of power everywhere.
// --store memory   It waits until both have it in memory that outlives the program.
//                  Much faster. Survives the loss of either machine, but not of both
//                  at once: then the exchange stays down, rather than forget quietly.
#include <random>

#include "pair_net.hpp"
#include "safe.hpp"
#include "venue_io.hpp"
using namespace flux;

namespace {
struct Real : pair::Outside {
  Door door;
  int port_a, port_b, udp = multicast_sender();
  i64 due = 0;
  u64 unsent = 0;

  Real(NodeId me, pair::Journal& journal, const Args& a)
      : Outside(me, journal, a.str("listen"), a.str("peers")), door(int(a.num("port")), command_size, false), port_a(int(a.num("feed-port-a"))), port_b(int(a.num("feed-port-b"))) {}
  void wake_at(i64 t) override { Outside::wake_at(due = t); }
  void flush() override {
    door.flush();  // Answers do not wait for the disk.
    Outside::flush();
  }
  void send(NodeId to, std::string_view m) override {
    if (to >= kExchange && to <= kExchange + pair::kWitness) return Outside::send(to - kExchange, m);
    if (to != kLineA && to != kLineB) return door.send(to, m);
    if (to == kLineA) door.flush();  // Answers to traders are ahead of this in line.
    auto at = group(int(to - kLineA), to == kLineA ? port_a : port_b);
    // A full buffer loses the packet, exactly as a network would. Repair covers it.
    if (sendto(udp, m.data(), m.size(), 0, reinterpret_cast<sockaddr*>(&at), sizeof at) < 0) unsent++;
  }
};
// Outside knows the three nodes as 0 to 2. The exchange knows them as kExchange and up.
struct Peers : Node {
  SafeVenue& venue;
  explicit Peers(SafeVenue& v) : venue(v) {}
  void start(World&, std::string_view) override {}
  void receive(World& w, NodeId from, std::string_view m) override {
    if (from <= pair::kWitness) venue.receive(w, kExchange + from, m);
  }
  void wake(World& w) override { venue.wake(w); }
};
// Without syncs, a machine that has restarted may lack the end of its journal, and
// nothing shows how much. So it must not use it, and starts as if its disk were new:
// it may not vote or lead until the other machine has filled it. (Rule 7 of the
// pair.) That works because the witness always syncs. A file says in which start of
// the machine the journal was written that way. It is there before the journal is.
bool lost_its_end(const std::string& dir, bool memory) {
  const std::string note = dir + "/not-synced", journal = dir + "/journal", now = std::to_string(boot_number(dir));
  bool lost = false;
  if (std::filesystem::exists(note)) {
    char text[32]{};
    if (read(File(note, O_RDONLY).fd, text, sizeof text - 1) < 0) fail("read " + note);
    lost = text != now && std::filesystem::exists(journal);
  }
  if (lost) std::filesystem::rename(journal, journal + "-before-" + now);  // Before the new note, or a kill between the two would hide it.
  if (memory) {
    const std::string made = note + ".new";
    {
      const File f(made, O_RDWR | O_CREAT | O_TRUNC);
      if (write(f.fd, now.data(), now.size()) != ssize_t(now.size())) fail("write " + note);
      sync_disk(f.fd);
    }
    put_in_place(made, note);
  }
  return lost;
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv,
            {{"id", ""}, {"dir", ""}, {"listen", ""}, {"peers", ""}, {"new", "no"}, {"rejoin", "no"}, {"beat-ms", "20"}, {"quiet-ms", "200"}, {"store", "disk"}, {"file-mb", "64"}, {"max-mb", "4096"},
             {"port", "7101"}, {"repair-port", "7102"}, {"feed-port-a", "7103"}, {"feed-port-b", "7104"}});
  stop_on_signals();
  const NodeId me = NodeId(args.num("id"));
  if (me > 1) throw std::runtime_error("--id is 0 or 1. The witness is another program: pair --id 2");
  pair::Config config;
  config.beat = args.num("beat-ms") * 1'000'000;
  config.quiet = args.num("quiet-ms") * 1'000'000;
  config.max_bytes = size_t(args.num("max-mb")) << 20;
  const bool memory = args.str("store") == "memory";
  if (!memory && args.str("store") != "disk") throw std::runtime_error("--store is disk or memory");

  need_files(2 * Door::kMost + 64);
  const std::string dir = args.str("dir");
  std::filesystem::create_directories(dir);
  const Lock only(dir, "safe", "another program runs in " + dir);  // Before anything in there is changed.
  refuse_old_log(dir, 'R');
  const bool lost = lost_its_end(dir, memory), rejoin = args.yes("rejoin") || lost;
  if (lost) fprintf(stderr, "safe %u: this machine was restarted, and its journal was not synced. It starts with a blank one. The old one is kept\n", me);
  std::random_device random;
  while (rejoin && !config.blank) config.blank = u64(random()) << 32 | random();
  pair::Journal journal(dir + "/journal", args.yes("new") || rejoin, !memory);
  Real world(me, journal, args);
  SafeVenue venue(me, config);
  venue.start(world, journal.stored);
  journal.stored = {};
  if (!memory) std::filesystem::remove(dir + "/not-synced");  // It is now.
  const u64 file_bytes = u64(args.num("file-mb")) << 20;
  pair::mend_released_log(dir, venue.pair(), file_bytes);
  LogWriter log(dir, 'R', file_bytes);
  venue.known_released(log.seq());
  // The session this program began, for the repair service: it answers for no other.
  std::atomic<i64> mine{0};
  Repair helper(int(args.num("repair-port")), dir, 'R', [&](const Rec&, const Command& c) { return c.t == mine; });
  fprintf(stderr, "safe %u: started with %llu records\n", me, (unsigned long long)venue.pair().last());

  // A connection is logged in, or about to be, or it is told why not and closed.
  auto take = [&](NodeId from, std::string_view m) {
    Command c;
    memcpy(&c, m.data(), sizeof c);
    venue.receive(world, from, m);
    if (!venue.keeps(from, c)) throw std::invalid_argument("not logged in");
  };
  Peers peers(venue);
  pair::Status status;
  while (!stopping) {
    const bool on_its_way = venue.applied() < venue.pair().last();
    const bool at_peers = !venue.speaks() || on_its_way;
    world.door.serve(at_peers ? 0 : until(world.due), take);
    world.turn(peers, at_peers ? 50 : 0);
    mine = venue.mine();  // Before the log below has its mark.
    while (log.seq() < venue.applied()) pair::add_released(log, venue.pair());
    log.tidy();
    world.door.flush();
    status.look(venue.pair(), config.quiet);
    if (std::string what = venue.take_refusal(); !what.empty()) world.complain(what);
  }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "safe: %s\n", e.what());
  return 1;
}
