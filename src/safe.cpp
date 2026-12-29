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
//
// So that it can run all day, a thread takes snapshots as in venue.cpp, and what they cover
// is forgotten. What stays, give or take a file or two:
//   in memory  the orders since the last snapshot, or --behind-mb of them (at most 7/8 of
//              --max-mb) while the other machine lacks some. If it lacks more it gets a snapshot. --keep-reports for
//              each trader and --keep-changes.
//   on disk    two snapshots, and the journal and R since the older one. And --keep-mb of R
//              before that, for programs that read it from outside. And empty files that R goes on in: three, or
//              with --store memory about --tail-mb of them, but at most 33.
//   in both    with --store memory --tail-mb: what of the journal waits for the disk. 100,000 orders are about 15 MB.
// Both machines should have the same options.
#include <mutex>
#include <random>

#include "pair_net.hpp"
#include "safe.hpp"
#include "safe_files.hpp"
#include "venue_io.hpp"
using namespace flux;

namespace {
struct Real : pair::Outside {
  Door door;
  Shelf shelf;
  PriceLines prices;
  i64 due = 0;
  bool trading = false;
  std::future<void> tidying;  // Last, so that it is over before the shelf goes.

  Real(NodeId me, pair::Journal& journal, const Args& a)
      : Outside(me, journal, a.str("listen"), a.str("peers")), door(int(a.num("port")), command_size, false), shelf(a.str("dir"), u64(a.num("keep-mb")) << 20), prices(int(a.num("feed-port-a")), int(a.num("feed-port-b"))) {}
  void keep(u64 seq, std::string_view whole) override { shelf.keep(seq, whole); }
  std::string kept(u64 seq, size_t from, size_t most) override { return shelf.kept(seq, from, most); }
  // To delete a file waits for a busy disk too, so not on this thread once we trade. If the last time is not over
  // yet, the next snapshot does it: what was needed since then is newer, and nothing newer ever goes.
  void keep_only(const std::vector<u64>& needed) override {
    if (tidying.valid() && tidying.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    if (tidying.valid()) tidying.get();
    if (!trading) return shelf.keep_only(needed);
    tidying = aside([this, needed] { shelf.keep_only(needed); });
  }
  void wake_at(i64 t) override { Outside::wake_at(due = t); }
  void flush() override {
    door.flush();  // Answers do not wait for the disk.
    Outside::flush();
  }
  void send(NodeId to, std::string_view m) override {
    if (to >= kExchange && to <= kExchange + pair::kWitness) return Outside::send(to - kExchange, m);
    if (to != kLineA && to != kLineB) return door.send(to, m);
    if (to == kLineA) door.flush();  // Answers to traders are ahead of this in line.
    prices.send(int(to - kLineA), m);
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
// Snapshots on their way from the thread that takes them to the one that runs the pair.
struct Finished {
  std::mutex m;
  std::vector<snapshot::Written> all;
  void add(const snapshot::Written& w) {
    const std::lock_guard g(m);
    all.push_back(w);
  }
  std::vector<snapshot::Written> take() {
    const std::lock_guard g(m);
    return std::exchange(all, {});
  }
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
    lost = text != now && !pair::journal_parts(journal).empty();
  }
  if (lost) {  // Before the new note, or a kill between the two would hide it.
    pair::Tail::remove(journal);  // First: without the parts nothing would show that it is as old as they are.
    std::vector<std::filesystem::path> older;
    for (auto& e : std::filesystem::directory_iterator(dir))
      if (const std::string f = e.path().filename().string(); f.starts_with("journal") && f.find("-before-") != f.npos && !f.ends_with("-before-" + now)) older.push_back(e.path());
    for (auto& f : older) std::filesystem::remove(f);  // One is enough to look at.
    for (u64 part : pair::journal_parts(journal)) std::filesystem::rename(pair::journal_path(journal, part), pair::journal_path(journal, part) + "-before-" + now);
  }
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

// One life of the machine. It ends when somebody stops it, or with StartAgain,
// when a snapshot came from the other machine. Then the next one begins with what is on the disk, as always.
void live(const Args& args, bool blank_ok, pair::Config config) {
  const NodeId me = NodeId(args.num("id"));
  const bool memory = args.str("store") == "memory";
  const std::string dir = args.str("dir");
  // Without syncs a busy disk must not hold up trading, so the journal has a tail.
  pair::Journal journal(dir + "/journal", blank_ok, !memory, memory ? u64(args.num("tail-mb")) << 20 : 0);
  Real world(me, journal, args);
  SafeVenue venue(me, config, kMaxOrders, 10'000, u64(args.num("keep-reports")));
  venue.start(world, journal.stored);
  journal.stored = {};
  if (const std::string note = dir + "/not-synced"; !memory && std::filesystem::exists(note)) {
    sync_all(dir);  // The older parts of the journal and the snapshots it names were not forced either.
    std::filesystem::remove(note);
  }
  const u64 file_bytes = u64(args.num("file-mb")) << 20;
  auto saved = venue.take_saved();
  const Place from = saved ? saved->at : Place{};
  drop_spares(dir, 'R');  // Or each old R that is kept would have up to 33 empty files too.
  pair::mend_released_log(dir, venue.pair(), file_bytes, from, saved ? saved->last : "");
  // R may be as far behind the disk as the journal, or each new file of it would hold up trading.
  LogWriter log(dir, 'R', file_bytes, from, u64(memory ? args.num("tail-mb") : 0) << 20);
  venue.known_released(log.seq());
  // The session this program began, for the repair service: it answers for no other.
  std::atomic<i64> mine{0};
  const size_t changes = size_t(args.num("keep-changes"));
  Repair helper(int(args.num("repair-port")), dir, 'R', [&](const Rec&, const Command& c) { return c.t == mine; }, saved, changes);
  Finished finished;
  std::atomic<bool> hurry{false};
  std::vector<snapshot::Written> offered;
  snapshot::Choice choice{u64(args.num("keep-reports")), changes, args.num("snapshot-ms") * 1'000'000, false};
  choice.hand_over = [&](const snapshot::Written& w) { finished.add(w); };
  choice.hurry = &hurry;
  choice.log_most = config.max_bytes / 8;  // In memory the log takes about twice that, and it must never fill up while it waits for one.
  fprintf(stderr, "safe %u: started with %llu records, %llu of them from a snapshot\n", me, (unsigned long long)venue.pair().last(), (unsigned long long)venue.pair().begin());
  Snapshots snapshots(dir, 'R', std::move(saved), choice, helper, [](const char*) {});

  // A connection is logged in, or about to be, or it is told why not and closed.
  auto take = [&](NodeId from_whom, std::string_view m) {
    Command c;
    memcpy(&c, m.data(), sizeof c);
    venue.receive(world, from_whom, m);
    if (!venue.keeps(from_whom, c)) throw std::invalid_argument("not logged in");
  };
  Peers peers(venue);
  pair::Status status;
  world.trading = true;
  while (!stopping) {
    const bool on_its_way = venue.applied() < venue.pair().last();
    const bool at_peers = !venue.speaks() || on_its_way;
    world.door.serve(at_peers ? 0 : until(world.due), take);
    world.turn(peers, at_peers ? 50 : 0);
    if (venue.take_lost_lead()) world.door.hang_up();
    mine = venue.mine();  // Before the log below has its mark.
    while (log.seq() < venue.applied()) pair::add_released(log, venue.pair());
    venue.tell_gate(world);
    log.tidy();
    world.door.flush();
    world.shelf.reads = helper.file();
    for (auto& w : finished.take()) offered.push_back(w);  // After R has all that happened: now the pair may forget it.
    std::erase_if(offered, [&](auto& w) { return venue.have_snapshot(world, w.at.seq, w.size, w.sum); });
    hurry = venue.pair().uncovered() > config.max_bytes / 2;
    status.look(venue.pair(), config.quiet);
    if (std::string what = venue.take_refusal(); !what.empty()) world.complain(what);
  }
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv,
            {{"id", ""}, {"dir", ""}, {"listen", ""}, {"peers", ""}, {"new", "no"}, {"rejoin", "no"}, {"beat-ms", "20"}, {"quiet-ms", "200"}, {"store", "disk"}, {"file-mb", "64"}, {"max-mb", "4096"},
             {"port", "7101"}, {"repair-port", "7102"}, {"feed-port-a", "7103"}, {"feed-port-b", "7104"},
             {"keep-reports", "100000"}, {"keep-changes", "1048576"}, {"snapshot-ms", "1000"}, {"keep-mb", "1024"}, {"behind-mb", "1024"}, {"tail-mb", "128"}});
  stop_on_signals();
  const NodeId me = NodeId(args.num("id"));
  if (me > 1) throw std::runtime_error("--id is 0 or 1. The witness is another program: pair --id 2");
  pair::Config config;
  config.beat = args.num("beat-ms") * 1'000'000;
  config.quiet = args.num("quiet-ms") * 1'000'000;
  config.max_bytes = size_t(args.num("max-mb")) << 20;
  config.keep_bytes = size_t(args.num("behind-mb")) << 20;
  config.part_bytes = size_t(args.num("file-mb")) << 20;  // As R: a snapshot is taken for each file of that.
  if (args.num("keep-reports") < 1 || args.num("keep-changes") < 1) throw std::runtime_error("at least 1 has to be kept");
  if (args.num("max-mb") < 4 * args.num("file-mb")) fprintf(stderr, "safe %u: --max-mb is small. Snapshots will come in the middle of log files, and orders can be refused until one is stored\n", me);
  const bool memory = args.str("store") == "memory";
  if (!memory && args.str("store") != "disk") throw std::runtime_error("--store is disk or memory");

  need_files(2 * Door::kMost + 64 + 2 * LogWriter::kMostAhead);
  const std::string dir = args.str("dir");
  std::filesystem::create_directories(dir);
  const Lock only(dir, "safe", "another program runs in " + dir);  // Before anything in there is changed.
  auto journal = pair::lock_of(dir + "/journal");                  // `pair` has no other lock. Each life of ours takes it anew.
  refuse_old_log(dir, 'R');
  const bool lost = lost_its_end(dir, memory), rejoin = args.yes("rejoin") || lost;
  if (lost) fprintf(stderr, "safe %u: this machine was restarted, and its journal was not synced. It starts with a blank one. The old one is kept\n", me);
  // The note is on the disk now. If the machine goes down, the journal counts as lost, and then nothing here is
  // read again: the snapshots only count if the journal names them, and R is written anew from the journal.
  forced = !memory;
  std::random_device random;
  while (rejoin && !config.blank) config.blank = u64(random()) << 32 | random();
  journal.reset();
  for (bool blank_ok = args.yes("new") || rejoin;; blank_ok = false, config.blank = 0) try {
      live(args, blank_ok, config);
      break;
    } catch (const StartAgain& s) {
      fprintf(stderr, "safe %u: %s, and starts again\n", me, s.why);
    }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "safe: %s\n", e.what());
  return 1;
}
