// The exchange program: real sockets and a real log around the two Nodes.
//
// This thread takes orders, logs, matches and sends. A second thread follows the
// log and answers repair requests, so no request can hold up an order. A third
// follows it to take snapshots, from which a restart begins.
// Everything binds to 127.0.0.1. There are no passwords: whoever can connect can
// claim to be any trader.
#include <optional>

#include "venue_io.hpp"
using namespace flux;

namespace {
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

// Rebuilds everything from the whole log and writes it out, for tests to compare.
// Then does the same from each snapshot and the rest of the log. All must agree.
// If the start of the log is gone, all of this begins with the oldest snapshot instead.
void audit(const std::string& dir, const std::string& out, u64 reports_kept, size_t changes_kept) {
  const Lock reading(dir, "", "", LOCK_SH);  // Nobody may delete files meanwhile.
  const char name = log_files(dir, 'R').empty() ? 'V' : 'R';  // R: the released log of a pair.
  auto open = [&](const char* what) {
    FILE* f = fopen((out + what).c_str(), "wb");
    if (!f) fail("write audit");
    return f;
  };
  // The state at the end of the log. All replays end at the same record, because the exchange may be at work.
  auto replay = [&](VenueNode& venue, RepairNode* repair, const Place& from, u64 until) {
    LogReader log(dir, name, from);
    Rec r;
    const char* p;
    while (log.seq() < until && log.next(r, p)) {
      const Command c = command_in(r, p);
      venue.restore(c);
      if (repair) repair->follow(c, true);
    }
    return log.seq();
  };
  FILE *all = open(".commands"), *changes = open(".md"), *reports = open(".reports"), *levels = open(".book");
  struct Both {
    VenueNode venue;
    RepairNode repair;
    std::string state() { return snapshot::state_of(venue) + snapshot::state_of(repair); }
    void take(const snapshot::Saved& s) { snapshot::put_into(venue, s.venue), snapshot::put_into(repair, s.repair); }
  };
  const Both nothing{VenueNode(kMaxOrders, reports_kept), RepairNode(changes_kept)};
  const auto snapshots = snapshot::all(dir, name);
  size_t unused = 0;
  std::map<u64, snapshot::Saved> good;
  for (u64 seq : snapshots) try {
      good.emplace(seq, snapshot::load(dir, name, seq));
    } catch (const std::exception& e) {  // No start would use it either.
      fprintf(stderr, "the snapshot at record %llu is not used: %s\n", (unsigned long long)seq, e.what()), unused++;
    }
  VenueNode venue;
  RepairNode again;
  Place begin;
  if (const auto files = log_files(dir, name); !files.empty() && (files.front() > 1 || !map_log(log_path(dir, name, 1)).word(0))) {
    if (good.empty()) throw std::runtime_error("the start of the log is gone, and there is no snapshot that it goes on from");
    begin = good.begin()->second.at;
    snapshot::put_into(venue, good.begin()->second.venue), snapshot::put_into(again, good.begin()->second.repair);
  }
  const i64 began = now_ns();
  const u64 commands = replay(venue, nullptr, begin, ~u64(0));
  const double seconds = double(now_ns() - began) / 1e9;
  LogReader second(dir, name, begin);
  Rec r;
  const char* p;
  while (second.seq() < commands && second.next(r, p)) {
    Command c = command_in(r, p);
    fwrite(&c, sizeof c, 1, all);
    if (is_session_mark(c)) continue;
    again.follow(c);
    fwrite(again.last_changes().data(), sizeof(Md), again.last_changes().size(), changes);
  }
  for (u16 t = 1; t < kTraders; t++)
    for (auto& x : venue.reports(t)) fwrite(&x, sizeof x, 1, reports);
  venue.book().each_level_from(0, [&](u16 stock, u8 s, u32 price, u64 qty, u32) { return fprintf(levels, "%u %u %u %llu\n", stock, s, price, (unsigned long long)qty) > 0; });
  for (FILE* f : {all, changes, reports, levels}) fclose(f);

  Both whole = nothing;
  if (begin.seq) whole.take(good.begin()->second);
  if (!snapshots.empty()) replay(whole.venue, &whole.repair, begin, commands);
  for (auto& [seq, saved] : good) {
    if (seq > commands) continue;  // Made since we began.
    Both jumped = nothing, same = whole;
    jumped.take(saved);
    replay(jumped.venue, &jumped.repair, saved.at, commands);
    // What was forgotten before the snapshot can not be compared: perhaps we keep more now.
    same.venue.forget_as(jumped.venue), same.repair.forget_as(jumped.repair);
    if (jumped.state() != same.state()) throw std::runtime_error("the snapshot at record " + std::to_string(seq) + " does not lead to what the whole log says");
  }
  printf("{\"commands\":%llu,\"changes\":%llu,\"resting\":%zu,\"replay_per_second\":%.0f,\"snapshots\":%zu,\"unused\":%zu}\n", (unsigned long long)commands,
         (unsigned long long)venue.changes(), venue.book().resting(), double(commands) / seconds, snapshots.size(), unused);
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"dir", ""}, {"port", "7101"}, {"repair-port", "7102"}, {"feed-port-a", "7103"}, {"feed-port-b", "7104"}, {"file-mb", "64"}, {"sync-ms", "1000"},
                         {"spin", "0"}, {"die-at", ""}, {"die-on", "0"}, {"audit", ""}, {"snapshots", "yes"}, {"snapshot-ms", "1000"}, {"delete-logs", "no"}, {"keep-mb", "1024"},  // Of old log files, for nasdaq_gate and others.
                         // How many of each trader's reports a program that comes back can ask for, and how many
                         // price changes a follower can. They are 88 and 32 bytes each, in memory and in a snapshot.
                         // More than before counts from now on: what a snapshot no longer has does not come back.
                         {"keep-reports", "100000"}, {"keep-changes", "1048576"}});
  stop_on_signals();
  const std::string dir = args.str("dir");
  if (dir.empty()) throw std::runtime_error("--dir is needed");
  if (args.num("keep-reports") < 1 || args.num("keep-changes") < 1) throw std::runtime_error("at least 1 has to be kept");
  const snapshot::Choice keep{u64(args.num("keep-reports")), size_t(args.num("keep-changes")), args.num("snapshot-ms") * 1'000'000, args.yes("delete-logs"), kMaxOrders, u64(args.num("keep-mb")) << 20};
  if (!args.str("audit").empty()) return audit(dir, args.str("audit"), keep.reports, keep.changes), 0;

  need_files(2 * Door::kMost + 64);  // The 64 are for the log and its readers, the price lines and the doors.
  std::filesystem::create_directories(dir);
  refuse_old_log(dir, 'V');
  auto saved = args.yes("snapshots") ? snapshot::newest(dir, 'V') : nullptr;
  // Also cuts off a half-written last record, or all from the first damage after the snapshot.
  LogWriter log(dir, 'V', u64(args.num("file-mb")) << 20, saved ? saved->at : Place{});
  Real world(int(args.num("port")), log, int(args.num("feed-port-a")), int(args.num("feed-port-b")), args.num("sync-ms") * 1'000'000);
  // Started before our own replay, so that both catch up at the same time.
  Repair helper(int(args.num("repair-port")), dir, 'V', [old = log.seq()](const Rec& r, const Command&) { return r.seq > old; }, saved, keep.changes);
  VenueNode venue(kMaxOrders, keep.reports);
  const u64 begin = saved ? saved->at.seq : 0;
  {
    if (saved) snapshot::put_into(venue, saved->venue);
    LogReader old(dir, 'V', saved ? saved->at : Place{});
    Rec r;
    const char* p;
    while (old.next(r, p)) venue.restore(command_in(r, p));
    if (old.seq() != log.seq()) throw std::runtime_error("the log could not be read to its end");
  }
  venue.start(world, "");
  world.die_at = args.str("die-at"), world.die_on = u64(args.num("die-on")), world.logged = 0;
  std::optional<Snapshots> snapshots;
  if (args.yes("snapshots"))
    snapshots.emplace(dir, 'V', std::move(saved), keep, helper, [&, n = u64(0)](const char* point) mutable {
      if (world.die_at == point && ++n >= world.die_on) kill(getpid(), SIGKILL);
    });
  fprintf(stderr, "venue: ready after %llu records, %llu of them from a snapshot%s%s\n", (unsigned long long)log.seq(), (unsigned long long)begin, log.damage().empty() ? "" : ". DAMAGED log cut, copy kept at ", log.damage().c_str());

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
    venue.tell_gate(world);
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
