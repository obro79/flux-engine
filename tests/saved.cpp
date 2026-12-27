// What a gateway keeps on its disk (src/nasdaq/saved.hpp and gate_files.hpp), and the ways to
// begin with it. The truth is always a gateway that read the log from its first record, with
// everything in memory. And those parts of the program itself (src/nasdaq_gate.cpp) that save in a
// copy of it, look whether the log has a record, and talk to the other gateway.
//
//   build/saved
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Every sync from here on is written down: the name of the file, or "folder".
inline std::vector<std::string> synced;
inline void note_sync(int fd) {
  char path[1024]{};
#if defined(__APPLE__)
  fcntl(fd, F_GETPATH, path);
#else
  if (readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), path, sizeof path - 1) < 0) return;
#endif
  struct stat s;
  if (fstat(fd, &s)) return;
  const std::string all = path;
  static std::mutex one;  // Who writes a log saves it on other threads.
  const std::lock_guard alone(one);
  synced.push_back(S_ISDIR(s.st_mode) ? "folder" : all.substr(all.rfind('/') + 1));
}
inline int noted_fsync(int fd) { return note_sync(fd), fsync(fd); }
#define fsync noted_fsync
#if defined(__APPLE__)
template <class... Rest>
int noted_fcntl(int fd, int what, Rest... rest) {
  if (what == F_FULLFSYNC) note_sync(fd);
  return fcntl(fd, what, rest...);
}
#define fcntl noted_fcntl
#endif

#include "gate_disk.hpp"
#include "nasdaq/gate_files.hpp"
#include "outside_flow.hpp"
#define main gate_main
#include "../src/nasdaq_gate.cpp"
#undef main
using namespace flux;
using nasdaq::Beginning, nasdaq::Edge, nasdaq::Finder, nasdaq::Question, nasdaq::Tape;

namespace {
constexpr u32 kFew = 300;  // Orders at once.
constexpr u64 kEach = 8;   // Messages in a block.
constexpr i64 kMs = 1'000'000, kHour = 3'600'000 * kMs;

Edge::Make in_memory() {
  return [](const std::string& s, u16) { return std::make_unique<soup::Stream>(s); };
}
// A day in a log: record n is log[n - 1]. Four accounts who send OUCH, others in our own format, and sessions that change.
struct Record {
  Command c;
  std::string tails;
};
struct Day {
  std::vector<Record> log;
  Edge edge{in_memory(), kFew};
  Random rnd;
  u64 sent = 0;
  u32 ref[5]{};
  void put(Command c, std::string_view text) {
    c.t = i64(log.size() + 1) * 1000;
    const std::string whole = from_outside(c) ? with_text(c, text) : std::string(bytes(c));
    memcpy(&c, whole.data(), sizeof c);
    log.push_back({c, whole.substr(sizeof c)});
    edge.follow(c, log.back().tails);
  }
  void outside(Act act, u16 trader, u16 stock, std::string_view text) {
    Command c{};
    c.act = act, c.trader = trader, c.stock = stock, c.magic = kOutsideMagic;
    put(c, nasdaq::stamped({i64(log.size()) * 1'000'000 + 40'000'000'000'000, 1, ++sent}, text));
  }
  void ask(u16 trader, const ouch::Inbound& m) {
    std::string text;
    ouch::write(text, m);
    const auto t = nasdaq::to_command(text, trader, ouch::Firm(std::string_view("FRM" + std::to_string(trader))), [&](const ouch::Symbol& s) { return edge.stock(s.view()); });
    if (!t.ignored) put(t.c, nasdaq::stamped({i64(log.size()) * 1'000'000 + 40'000'000'000'000, 1, ++sent}, text));
  }
  Day(u64 luck, size_t records) : rnd{luck * 2654435769 + 1} {
    put(session_mark(1), "");
    outside(Act::Day, 0, 0, bytes(nasdaq::DayText{0, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'}, {}}));
    outside(Act::List, 0, 1, "AAPL"), outside(Act::List, 0, kStocks - 1, "LAST");
    for (u16 t = 1; t <= 4; t++) outside(Act::Account, t, 0, soup::pad_right("USER" + std::to_string(t), 6) + "FRM" + std::to_string(t));
    outside(Act::OpenDay, 0, 0, "");
    static constexpr const char* kName[]{"AAPL", "LAST", "#7"};
    while (log.size() < records) {
      const u16 trader = u16(1 + rnd.below(4));
      const u64 roll = rnd.below(1000), price = 1'000'000 + 100 * rnd.below(12);
      u32& last = ref[trader];
      const u32 old = last - u32(rnd.below(std::min<u32>(last + 1, 20)));
      if (roll < 3) put(session_mark(1), "");
      else if (log.size() == records / 10 * 9) outside(Act::EndDay, 0, 0, "");
      else if (roll < 100) {
        Command c{};
        c.act = Act::Limit, c.trader = 9, c.stock = u16(rnd.below(2) ? 1 : 7), c.id = log.size(), c.side = u8(rnd.below(2)), c.price = 10'000 + u32(rnd.below(12)), c.qty = 1 + u32(rnd.below(50)), c.magic = kCommandMagic;
        put(c, "");
      } else if (roll < 600)
        ask(trader, ouch::EnterOrder{++last, rnd.below(2) ? ouch::Side::Buy : ouch::Side::Sell, 1 + u32(rnd.below(50)), kName[rnd.below(3)], price, rnd.below(4) ? ouch::TimeInForce::Day : ouch::TimeInForce::Ioc,
                                     rnd.below(5) ? ouch::Display::Visible : ouch::Display::Attributable, ouch::Capacity::Agency, ouch::YesNo::No, ouch::CrossType::Continuous, "", {}});
      else if (roll < 750) ask(trader, ouch::ReplaceOrder{old, ++last, 1 + u32(rnd.below(80)), price, ouch::TimeInForce::Day, ouch::Display::Visible, ouch::YesNo::No, "", {}});
      else ask(trader, ouch::CancelOrder{old, u32(rnd.below(30)), {}});
    }
  }
};

// Whether an edge tells what the truth tells, from message `from` of each stream on.
void same(Edge& a, Edge& truth, u64 back = ~u64(0)) {
  auto both = [&](const soup::Messages& x, const soup::Messages& y) {
    CHECK(x.next() == y.next());
    for (u64 n = x.next() > back ? x.next() - back : 1; n < y.next(); n++) CHECK(x.at(n) == y.at(n));
  };
  CHECK(a.begun() == truth.begun() && a.accounts().size() == truth.accounts().size());
  if (truth.begun()) both(a.prices(), truth.prices());
  for (auto& [trader, x] : truth.accounts()) {
    CHECK(*a.find(trader) == x);
    both(*a.find(trader)->stream, *x.stream);
  }
}

// One gateway without its sockets: the disk, and what it has in memory.
struct Gateway {
  nasdaq::Disk& disk;
  Tape tape;
  Edge edge;
  u64 read;
  Gateway(nasdaq::Disk& d, const Beginning& b) : disk(d), tape(d, kEach), edge(tape.make(), kFew), read(b.at.seq) { nasdaq::put_into(tape, edge, b); }
  void follow(const Day& day, u64 to) {
    for (; read < to; read++) edge.follow(day.log[read].c, day.log[read].tails);
  }
  Place place() const { return {1, 0, read, 77}; }
  std::string state() { return nasdaq::pack(place(), tape, edge); }
  void save() { disk.keep(read, state()); }
};
Edge truth_at(const Day& day, u64 to) {
  Edge e(in_memory(), kFew);
  for (u64 n = 0; n < to; n++) e.follow(day.log[n].c, day.log[n].tails);
  return e;
}

// A stream in the file against one in memory.
void streams() {
  PretendDisk disk;
  Tape tape(disk, 256);
  auto make = tape.make();
  const auto a = make("ABC", 1), b = make("ABC", 2);
  soup::Stream x("ABC"), y("ABC");
  Random rnd{3};
  for (int i = 0; i < 40'000; i++) {
    auto [f, m] = rnd.below(3) ? std::pair<soup::Messages*, soup::Messages*>{a.get(), &x} : std::pair<soup::Messages*, soup::Messages*>{b.get(), &y};
    std::string s(rnd.below(rnd.below(100) ? 60 : 3000), char(i));
    f->add(s), m->add(s);
    const u64 n = 1 + rnd.below(m->next() - 1);
    CHECK(f->next() == m->next() && f->at(n) == m->at(n) && f->at(m->next() - 1) == s);
  }
  for (u64 n = 1; n < x.next(); n++) CHECK(a->at(n) == x.at(n));
  for (u64 bad : {u64(0), x.next()}) {
    bool thrown = false;
    try {
      a->at(bad);
    } catch (const std::out_of_range&) {
      thrown = true;
    }
    CHECK(thrown);
  }
  // After the end it takes more, and tells nobody.
  const std::string last(a->at(a->next() - 1));
  const u64 next = a->next();
  a->end();
  for (int i = 0; i < 1000; i++) a->add("late");
  CHECK(a->over() && a->next() == next && a->at(next - 1) == last);
  printf("ok   a stream in a file has what one in memory has\n");
}

// Saved after any record, and gone on from there, it says and saves the same as one that never stopped.
void goes_on() {
  for (seed = 1; seed <= 20; seed++) {
    Day day(seed, 2000);
    PretendDisk one, two;
    Gateway whole(one, {});
    for (u64 at = 0; at < day.log.size();) {
      const u64 to = std::min<u64>(day.log.size(), at + 1 + day.rnd.below(day.rnd.below(3) ? 20 : 600));
      const std::string before = at ? two.state(at, 0, ~size_t(0)) : "";
      CHECK(!at || nasdaq::good_state(before));
      Gateway part(two, {at ? *nasdaq::place_of(before) : Place{}, before});
      CHECK(part.read == at);
      // The session can end before the log does, on each machine at another moment. What is kept stays the same.
      if (part.edge.over() && day.rnd.below(2)) part.edge.prices().end(), part.edge.find(1)->stream->end();
      part.follow(day, to), whole.follow(day, to);
      CHECK(part.state() == whole.state());
      part.save(), at = to;
    }
    CHECK(one.messages == two.messages && two.kept.size() == 2);
    Gateway last(two, {{1, 0, day.log.size(), 77}, two.kept.rbegin()->second});
    same(last.edge, day.edge);
    CHECK(day.edge.over() && day.edge.prices().next() > 500);
  }
  printf("ok   a gateway that goes on from what it saved tells and saves the same\n");
}

// The log of one machine: it has the records after `begin`, up to `end`.
struct Log {
  u64 begin = 0, end = 0;
  bool has(const Place& p) const { return p.seq ? p.seq > begin && p.seq <= end && p.head == 77 : !begin; }
};
// Until there is a way to begin, or `most` ms. `other`: the disk of the other gateway, or null if it is dead.
std::optional<Beginning> find(Finder& f, i64& now, Gateway* other, int most = 5000, Random* luck = nullptr) {
  std::vector<std::string> late;
  for (int i = 0; i < most; i++, now += kMs) {
    if (auto b = f.find(now)) return b;
    const auto q = f.ask(now);
    if (!q || !other) continue;
    bool save = false;
    std::string answer = nasdaq::give(other->disk, *q, other->read, save, luck ? 1 + luck->below(3000) : nasdaq::kPiece);
    if (save) other->save();
    if (!luck) f.hear(now, answer);
    else if (luck->below(4)) late.push_back(std::move(answer));  // Lost, late, twice, and out of order.
    while (luck && !late.empty() && luck->below(3)) {
      const size_t k = luck->below(late.size());
      f.hear(now, late[k]);
      if (luck->below(5)) late.erase(late.begin() + long(k));
    }
  }
  return {};
}

void own_ways() {
  seed = 7;
  Day day(seed, 600);
  PretendDisk disk;
  {
    Gateway g(disk, {});
    for (u64 at : {200, 400}) g.follow(day, at), g.save();
  }
  const auto kept = disk.kept;
  Log log{100, 600};
  i64 now = 1;
  auto begin = [&](bool again = false) {
    Finder f(disk, [&](const Place& p) { return log.has(p); }, false, again);
    const auto b = f.find(now);
    CHECK(bool(b) == f.complaint.empty());
    return b;
  };
  CHECK(begin()->at.seq == 400 && disk.kept.size() == 2);
  log.end = 399;  // The end of the log was lost, and with it the record of the newest one.
  CHECK(begin()->at.seq == 200 && disk.kept.size() == 1);
  disk.kept = kept, log.end = 600;
  disk.kept[400].back() ^= 1;
  CHECK(begin()->at.seq == 200 && disk.kept.size() == 1);
  disk.kept = kept, disk.kept[400].resize(10);
  CHECK(begin()->at.seq == 200);
  disk.kept = kept;
  for (auto& [seq, s] : disk.kept) s[sizeof(u32)] ^= 1;  // Of another version of this program, as its checksum is right.
  for (auto& [seq, s] : disk.kept) {
    const u32 sum = crc32(s.data() + sizeof sum, s.size() - sizeof sum);
    memcpy(s.data(), &sum, sizeof sum);
  }
  CHECK(!begin() && disk.kept.size() == 2);
  log.begin = 0;
  CHECK(begin()->whole.empty() && disk.kept.empty());
  disk.kept = kept;
  CHECK(begin()->at.seq == 400);
  CHECK(begin(true)->whole.empty() && disk.kept.empty());  // Something was wrong with it. The first record is better.
  disk.kept = kept, log.begin = 400;
  CHECK(!begin() && !begin(true));
  printf("ok   it begins with its newest good state that fits the log, or with the first record, or not at all\n");
}

void from_the_other() {
  for (seed = 1; seed <= 60; seed++) {
    Day day(seed, 1200);
    Random& rnd = day.rnd;
    PretendDisk mine, theirs;
    Gateway other(theirs, {});
    const u64 at = 300 + rnd.below(500), saved = 100 + rnd.below(at - 100), gone = rnd.below(3) ? 100 + rnd.below(at - 100) : at - 1;
    if (rnd.below(4)) other.follow(day, saved), other.save();
    other.follow(day, at);
    // Ours was away since record 100, or its disk is new. Or it has all, and some of it is damaged.
    const u64 kind = rnd.below(3);
    if (kind) {
      Gateway g(mine, {});
      g.follow(day, kind == 1 ? 100 : at);
      if (kind == 1) g.save();
      for (int i = 0; i < 3 && !mine.messages.empty(); i++) mine.messages[rnd.below(mine.messages.size())] ^= 1;
    }
    Log log{gone, at};
    i64 now = 1;
    Finder f(mine, [&](const Place& p) { return log.has(p); }, true, rnd.below(2));
    CHECK(!find(f, now, nullptr, 3000));  // The other one is dead, and there is no way.
    if (rnd.below(2)) {                   // It is killed half way, and begins the search anew.
      Finder g(mine, [&](const Place& p) { return log.has(p); }, true, false);
      int steps = int(rnd.below(20));
      mine.dies = [&] { if (!steps--) throw 1; };
      try {
        find(g, now, &other);
      } catch (int) {
      }
      mine.dies = [] {};
    }
    const auto b = find(f, now, &other, 20'000, &rnd);
    CHECK(b && b->at.seq > gone && b->at.seq <= at);
    if (kind == 2) CHECK(f.fetched <= 3);  // Only what was damaged.
    Gateway g(mine, *b);
    g.follow(day, at);
    CHECK(g.state() == other.state());
    CHECK(mine.messages.substr(0, g.tape.end()) == theirs.messages);
    g.follow(day, day.log.size());
    same(g.edge, day.edge);
    // It is on our own disk now.
    i64 later = now;
    Finder again(mine, [&](const Place& p) { return log.has(p); }, false, false);
    CHECK(find(again, later, nullptr)->at.seq == b->at.seq);
  }
  printf("ok   a gateway that is too far behind gets all from the other one, and only what it lacks\n");
}
// The state of the other one is ahead of our log for so long that a newer one was asked for. There is none, and later this
// one is just right. This fails until Finder asks for it again. So it is the last one here, or the others would not run.
void right_later() {
  seed = 5;
  Day day(seed, 900);
  PretendDisk mine, theirs;
  Gateway other(theirs, {});
  other.follow(day, 800), other.save();
  Log log{600, 700};
  i64 now = 1;
  Finder f(mine, [&](const Place& p) { return log.has(p); }, true, false);
  CHECK(!find(f, now, &other, 3000));
  log.end = 800;
  const auto b = find(f, now, &other, 3000);
  CHECK(b && b->at.seq == 800);
  printf("ok   a state that was too new for some seconds is taken when the log has it\n");
}
// The state of the other one can be ahead of our log for a moment. And its messages can be damaged too.
void not_yet() {
  seed = 5;
  Day day(seed, 900);
  PretendDisk mine, theirs;
  Gateway other(theirs, {});
  other.follow(day, 800), other.save();
  Log log{600, 700};
  i64 now = 1;
  Finder f(mine, [&](const Place& p) { return log.has(p); }, true, false);
  CHECK(!find(f, now, &other, 100));
  log.end = 800;
  CHECK(find(f, now, &other, 10)->at.seq == 800);
  mine = {}, theirs.messages[50] ^= 1;
  Finder g(mine, [&](const Place& p) { return log.has(p); }, true, false);
  CHECK(!find(g, now, &other, 3000) && g.complaint == "the other gateway has damaged messages" && mine.kept.empty());
  theirs.messages[50] ^= 1;
  CHECK(find(g, now, &other)->at.seq == 800);
  // Two of its states are damaged. A new one is not.
  mine = {}, theirs.kept.begin()->second.back() ^= 1, other.follow(day, 850), log.end = 900;
  Finder h(mine, [&](const Place& p) { return log.has(p); }, true, false);
  CHECK(find(h, now, &other)->at.seq == 850);
  // Ours is damaged and the other gateway is dead: after a second it goes on with what it has.
  Finder k(mine, [&](const Place& p) { return log.has(p); }, true, true);
  const i64 began = now;
  CHECK(find(k, now, nullptr)->at.seq == 850 && now - began >= Finder::kPatience && now - began < 2 * Finder::kPatience);
  // With the other one alive it gets a newer one.
  other.follow(day, 880), other.save();
  Finder m(mine, [&](const Place& p) { return log.has(p); }, true, true);
  CHECK(find(m, now, &other)->at.seq == 880);
  printf("ok   it waits for its log, asks for a newer state, and never takes a damaged one\n");
}

// Our log was cut, and our own states are of records that it does not have any more. What comes from the other
// gateway is older than they are. Only two states stay, so ours have to go, or the copied one would.
void newer_ones_of_ours() {
  seed = 6;
  Day day(seed, 900);
  PretendDisk mine, theirs;
  {
    Gateway before(mine, {});
    for (u64 at : {700, 800}) before.follow(day, at), before.save();
  }
  Gateway other(theirs, {});
  other.follow(day, 600), other.save();
  const Log log{100, 650};
  const auto has = [&](const Place& p) { return log.has(p); };
  i64 now = 1;
  Finder f(mine, has, true, false);
  const auto b = find(f, now, &other);
  CHECK(b && b->at.seq == 600);
  CHECK(mine.states() == std::vector<u64>{600});
  // It goes on from there and saves. Killed after that, it needs nobody.
  Gateway g(mine, *b);
  g.follow(day, 650), g.save();
  Finder alone(mine, has, false, false);
  const auto again = find(alone, now, nullptr, 1);
  CHECK(again && again->at.seq == 650);
  printf("ok   its own states of records that are gone do not push out the one it has copied\n");
}

struct Dir {
  std::string path;
  Dir() {
    char name[] = "/tmp/flux-saved-XXXXXX";
    if (!mkdtemp(name)) fail("make a folder");
    path = name;
  }
  ~Dir() { std::filesystem::remove_all(path); }
};
// On real files, killed between any two steps.
void files() {
  seed = 11;
  Day day(seed, 1500);
  const std::vector<const char*> steps{"messages-saved", "written", "saved", "named", "dropped"};
  for (const char* step : steps)
    for (int nth = 1; nth <= 4; nth++) {
      Dir d;
      const pid_t child = fork();
      if (!child) {
        nasdaq::Folder disk(d.path, [&, n = 0](const char* s) mutable { if (s == std::string(step) && ++n == nth) _exit(9); });
        Gateway g(disk, {});
        for (u64 at = 200; at <= 1400; at += 200) g.follow(day, at), g.save();
        _exit(0);
      }
      int how = 0;
      waitpid(child, &how, 0);
      CHECK(WIFEXITED(how) && WEXITSTATUS(how) == 9);
      nasdaq::Folder disk(d.path, [](const char*) {});
      const bool named = step == steps[3] || step == steps[4];
      const u64 expected = 200 * u64(nth - 1 + named + (step == steps[4] ? 2 : 0));
      Finder f(disk, [](const Place&) { return true; }, false, false);
      const auto b = f.find(1);
      CHECK(b && b->at.seq == expected);
      Gateway g(disk, *b);
      g.follow(day, day.log.size());
      same(g.edge, day.edge);
    }
  Dir d;
  nasdaq::Folder disk(d.path, [](const char*) {});
  Gateway g(disk, {});
  g.follow(day, 700), synced.clear(), g.save();
  // The messages first, then the state, and its name last.
  CHECK((synced == std::vector<std::string>{"messages", "state.new", "folder"}));
  CHECK(disk.states() == std::vector<u64>{700} && disk.size_of(700) == g.state().size() && !disk.size_of(1) && disk.state(1, 0, 10).empty() && disk.state(700, disk.size_of(700), 10).empty());
  g.follow(day, 800), g.save(), g.follow(day, 900), g.save();
  CHECK((disk.states() == std::vector<u64>{800, 900}));
  // Killed while it saved a longer one, as after a log that was cut. Nothing of that gets into the next one.
  write_all(File(d.path + "/state.new", O_RDWR | O_CREAT | O_TRUNC).fd, std::string(2 * disk.size_of(900), 'x'), "state.new");
  const std::string right = disk.state(900, 0, ~size_t(0));
  g.save();
  CHECK(disk.state(900, 0, ~size_t(0)) == right && nasdaq::good_state(right));
  // A bad place among the messages is noticed when somebody wants them, and not told to him.
  char x;
  const int fd = ::open((d.path + "/messages").c_str(), O_RDWR);
  CHECK(pread(fd, &x, 1, 40) == 1);
  x ^= 4;
  CHECK(pwrite(fd, &x, 1, 40) == 1);
  close(fd);
  Edge truth = truth_at(day, 900);
  int bad = 0;
  for (auto& [trader, a] : truth.accounts())
    for (u64 n = 1; n < a.stream->next(); n++) try {
        CHECK(g.edge.find(trader)->stream->at(n) == a.stream->at(n));
      } catch (const StartAgain&) {
        bad++;
      }
  for (u64 n = 1; n < truth.prices().next(); n++) try {
      CHECK(g.edge.prices().at(n) == truth.prices().at(n));
    } catch (const StartAgain&) {
      bad++;
    }
  CHECK(bad == int(kEach));
  printf("ok   a kill between any two steps leaves a state to go on from, and a bad place is noticed\n");
}
// What a state has to know of an order that waits. Some of it is told again only when the order is replaced.
void orders_in_a_state() {
  using ouch::Side, ouch::Display, ouch::Capacity;
  Day day(1, 0);
  const auto order = [&](u32 number, Side side, Display shown, Capacity who, u16 group) {
    ouch::EnterOrder m{number, side, 50, "AAPL", side == Side::Buy ? 1000u : 1100u, ouch::TimeInForce::Day, shown, who, ouch::YesNo::No, ouch::CrossType::Continuous, "", {}};
    if (group) m.options.set<ouch::Tag::GroupId>(group);
    day.ask(1, m);
  };
  order(1, Side::Buy, Display::Attributable, Capacity::Agency, 1), order(2, Side::Sell, Display::Visible, Capacity::Riskless, 2);
  order(3, Side::SellShort, Display::Attributable, Capacity::Other, 1), order(4, Side::SellShortExempt, Display::Visible, Capacity::Principal, 0);
  day.ask(2, ouch::DisableEntryRequest{1, "FRM2", {}});
  PretendDisk disk;
  Gateway before(disk, {});
  before.follow(day, day.log.size());
  Gateway after(disk, {before.place(), before.state()});
  // Each is replaced as it is, then those of one group go, and somebody who is blocked asks for something.
  for (u32 n = 1; n <= 4; n++)
    day.ask(1, ouch::ReplaceOrder{n, 10 + n, 40, n == 1 ? 1000u : 1100u, ouch::TimeInForce::Day, n % 2 ? Display::Attributable : Display::Visible, ouch::YesNo::No, "", {}});
  ouch::MassCancelRequest some{20, "", "", {}};
  some.options.set<ouch::Tag::GroupId>(1), some.options.set<ouch::Tag::Side>(Side::SellShort), day.ask(1, some);
  day.ask(2, ouch::EnterOrder{2, Side::Buy, 50, "AAPL", 1100, ouch::TimeInForce::Day, Display::Visible, Capacity::Agency, ouch::YesNo::No, ouch::CrossType::Continuous, "", {}});
  after.follow(day, day.log.size());
  same(after.edge, day.edge);
  CHECK(day.edge.book().waiting(1) == 3 && day.edge.prices().at(day.edge.prices().next() - 1)[0] == 'D');
  printf("ok   a state knows of each order whose it is, what it is, and what the public was told\n");
}

// ---- The parts of the program itself.
struct TwoEnds {
  int a, b;
  explicit TwoEnds(int kind) {
    int both[2];
    if (socketpair(AF_UNIX, kind, 0, both)) fail("make two sockets");
    a = both[0], b = both[1];
  }
  ~TwoEnds() { close(a), close(b); }
};
// A log on the disk with the records of a day. Gives the place of each.
std::vector<Place> write_log(const std::string& dir, const Day& day, u64 records) {
  {
    LogWriter log(dir, 'V', 1 << 16);
    for (u64 n = 0; n < records; n++) {
      const std::string all = std::string(bytes(day.log[n].c)) + day.log[n].tails;
      Rec r{};
      r.len = u32(all.size()), r.kind = Frame, r.stream = kStreams, r.t = day.log[n].c.t;
      log.add(r, all.data());
    }
  }
  std::vector<Place> places;
  LogReader log(dir, 'V');
  Rec r;
  const char* p;
  while (log.next(r, p)) places.push_back(log.place());
  CHECK(places.size() == records && places.back().file > 3);
  return places;
}
// Nobody waits longer than this for something to read. It would be for ever, if there is a bug.
bool patient(int fd, int ms) {
  pollfd p{fd, POLLIN, 0};
  return poll(&p, 1, ms) == 1;
}
// The copy of the program that saves. It writes down in which order things are on the disk.
void saver() {
  seed = 12;
  Day day(seed, 1200);
  Dir d;
  const auto places = write_log(d.path, day, 1200);
  const std::string streams = d.path + "/streams";
  std::string stops_at;
  TwoEnds told(SOCK_STREAM), goes_on(SOCK_STREAM);
  nasdaq::Folder disk(streams, [&](const char* step) {
    if (step == std::string("named")) {
      std::string all;
      for (auto& s : synced) all += s + " ";
      write_all(File(d.path + "/order", O_RDWR | O_CREAT | O_TRUNC).fd, all, "order");
    }
    char x = 'x';
    if (step == stops_at && (write(told.b, &x, 1) != 1 || !patient(goes_on.b, 30'000) || read(goes_on.b, &x, 1) != 1)) _exit(7);
  });
  auto order = [&] {
    std::ifstream f(d.path + "/order");
    std::string all;
    return std::getline(f, all), all;
  };
  Gateway g(disk, {});
  // Up to the last record in a file of the log, as the program does.
  auto follow_file = [&](u64 file) {
    while (places[g.read].file <= file) g.follow(day, g.read + 1);
    return places[g.read - 1];
  };
  auto save = [&](Saver& s, const Place& at, u64 full, const std::vector<int>& sockets = {}) { synced.clear(), s.save('V', full, at, disk, g.tape, g.edge, sockets); };
  auto wait_for = [&](Saver& s) {
    for (int i = 0; !s.may(now_ns()); i++) {
      CHECK(i < 10'000);
      usleep(1000);
    }
  };
  {
    Saver s(d.path, 0);
    const Place at = follow_file(1);
    save(s, at, 1), wait_for(s);
    // A state counts if its record is in the log. After a power cut it is only there if it was forced onto the disk before.
    CHECK(disk.states() == std::vector<u64>{at.seq});
    CHECK(order() == "V-00000001.log messages state.new folder ");
    CHECK(*nasdaq::place_of(disk.state(at.seq, 0, nasdaq::kStateHead)) == at && in_log(d.path, 'V', at));
    // One that the other gateway asked for is of a file that is still written to. That one is not waited for.
    save(s, at, 0), wait_for(s);
    CHECK(order() == "messages state.new folder ");
    // Without the full log file nothing may be saved: it would be a state that nobody can go on from.
    const Place next = follow_file(2);
    std::filesystem::rename(log_path(d.path, 'V', 2), d.path + "/away");
    save(s, next, 2), wait_for(s);
    CHECK(disk.states() == std::vector<u64>{at.seq});
    std::filesystem::rename(d.path + "/away", log_path(d.path, 'V', 2));
    save(s, next, 2), wait_for(s);  // And it is no reason to give up saving.
    CHECK((disk.states() == std::vector<u64>{at.seq, next.seq}));
  }
  printf("ok   the full log file is on the disk before the state that needs it, and without it there is no state\n");

  // While the copy still works nobody waits for it, no second one begins, and it holds no connection of ours.
  const Place third = follow_file(3);
  std::optional<Saver> s;
  s.emplace(d.path, 0);
  TwoEnds client(SOCK_STREAM);
  char x;
  stops_at = "written";
  save(*s, third, 3, {client.a});
  CHECK(patient(told.a, 20'000) && read(told.a, &x, 1) == 1);  // It is in the middle of saving now.
  const i64 began = now_ns();
  CHECK(!s->may(began) && !s->may(began + kHour) && now_ns() - began < 1'000'000'000);
  close(std::exchange(client.a, -1));  // As if we were killed.
  CHECK(patient(client.b, 2000) && recv(client.b, &x, 1, 0) == 0);  // The client hears of it now, and not when the copy is done.
  CHECK(disk.states().back() < third.seq);
  // This life of the gateway ends. The next one looks at the states, so the copy has to be done by then.
  std::thread later([&] { usleep(200'000), write_all(goes_on.a, "x", "a socket"); });
  s.reset();
  const auto now = disk.states();
  later.join(), stops_at.clear();
  CHECK(now.back() == third.seq);
  printf("ok   nobody waits for the copy that saves but the next life, and it holds no connection\n");

  // It rests for as long as saving took, and no two begin within --save-ms.
  constexpr i64 kSecond = 1000 * kMs;
  for (i64 every : {i64(0), kHour}) {
    s.emplace(d.path, every);
    const i64 before = now_ns();
    save(*s, third, 0);
    const i64 after = now_ns();
    siginfo_t how{};
    CHECK(!waitid(P_ALL, 0, &how, WEXITED | WNOWAIT) && how.si_status == 0);  // It has ended, and nobody has asked yet.
    const i64 seen = after + 5 * kSecond;  // As if it had taken 5 seconds.
    CHECK(!s->may(seen));
    CHECK(!s->may(std::max(before + every, seen + 5 * kSecond) - 1) && s->may(std::max(after + every, seen + (seen - before))));
  }
  printf("ok   between two saves it rests\n");
}
// Whether the log on the disk can be read from the record after this one.
void looks_in_the_log() {
  seed = 13;
  Day day(seed, 1200);
  Dir d;
  CHECK(!in_log(d.path, 'V', {}) && !in_log(d.path, 'V', {1, 0, 1, 77}));  // Nothing is there at all.
  const auto places = write_log(d.path, day, 1200);
  CHECK(in_log(d.path, 'V', {}));
  for (auto& p : places) CHECK(in_log(d.path, 'V', p));
  Place other = places[700];
  other.head ^= 1;
  CHECK(!in_log(d.path, 'V', other));  // The log of another day, or one that was cut, has something else there.
  CHECK(!in_log(d.path, 'V', {places.back().file + 1, 0, 1201, 5}));
  // The first file has a name and no record, as in a log that came with a snapshot. Its later ones are good.
  {
    Map first = map_log(log_path(d.path, 'V', 1), true);
    memset(first.data(), 0, 4096);
  }
  CHECK(!in_log(d.path, 'V', {}) && in_log(d.path, 'V', places[700]));
  std::filesystem::remove(log_path(d.path, 'V', 1));
  CHECK(!in_log(d.path, 'V', {}) && !in_log(d.path, 'V', places[0]) && in_log(d.path, 'V', places[700]));
  printf("ok   it knows from which records the log can be read on\n");
}
// The two ends of the line between two gateways, with real sockets.
void asks_the_other() {
  Dir d;
  const std::string port = d.path + "/door";
  Random rnd{4};
  PretendDisk disk;
  for (int i = 0; i < 3'000'000; i++) disk.messages += char(rnd.below(256));
  disk.keep(500, std::string(300'000, 's'));
  const Question messages{nasdaq::kGiveMagic, ~u64(0), 0, 1'234'567}, state{nasdaq::kGiveMagic, 0, 0, 1000}, newer{nasdaq::kGiveMagic, 0, 500, 0};
  bool save = false;
  auto right = [&](const Question& q) { return nasdaq::give(disk, q, 900, save); };

  // Whoever asks. The other one is not there, or it hangs: a machine without power says nothing, and does not hang up.
  Socket link;
  CHECK(ask_other(link, port, state).empty());
  Socket door(open_link(port, true));
  for (int kind = 0; kind < 4; kind++) {
    std::atomic<bool> done = false;
    std::thread other([&] {
      for (int i = 0; !kind && !done && i < 1200; i++) usleep(10'000);  // Nobody takes the call, or only after 12 seconds.
      if (done) return;
      const Socket s(accept(door.fd, nullptr, nullptr));
      Question q;
      CHECK(recv(s.fd, &q, sizeof q, MSG_WAITALL) == sizeof q && q == state);
      std::string answer = right(q);
      if (kind == 1) answer.resize(5000);                                                                    // It dies in the middle.
      if (kind == 2) answer = std::string(bytes(nasdaq::AnswerHead{q, 500, 1ull << 62, 1ull << 62}));  // Nonsense. No memory is that large.
      for (size_t at = 0; at < answer.size(); at += 50'000) write_all(s.fd, std::string_view(answer).substr(at, 50'000), "a socket"), usleep(kind == 3 ? 5000 : 0);
      char x;
      if (kind > 1) CHECK(recv(s.fd, &x, 1, 0) == 0);  // Until the one who asked hangs up.
    });
    const i64 began = now_ns();
    const std::string got = ask_other(link, port, state);
    done = !kind;
    CHECK(now_ns() - began < 10'000'000'000);
    // What still comes on a line that failed is no answer to the next question.
    CHECK(kind == 3 ? got == right(state) && link.fd >= 0 : got.empty() && link.fd < 0);
    link = Socket();
    other.join();
    if (!kind) door = Socket();  // With the call that nobody took.
    if (!kind) door = Socket(open_link(port, true));
  }
  printf("ok   another gateway that hangs, dies or talks nonsense costs a second and no more\n");

  // Whoever is asked.
  Giver giver;
  giver.door = std::move(door), fcntl(giver.door.fd, F_SETFL, O_NONBLOCK);
  auto look = [&] {  // As the program does: it asks first who has something to say.
    pollfd p[2] = {{giver.door.fd, POLLIN, 0}, {giver.link.fd, short(giver.out.empty() ? POLLIN : POLLOUT), 0}};
    CHECK(poll(p, 2, 0) >= 0);
    giver.look(disk, 900, p[0].revents, p[1].revents);
  };
  auto call = [&] {
    Socket s(open_link(port, false));
    CHECK(s.fd >= 0);
    look();
    return s;
  };
  // What comes until there are so many bytes, or until the line is dead.
  auto hears = [&](const Socket& s, size_t bytes) {
    std::string in;
    char b[5000];
    for (int idle = 0; in.size() < bytes && idle < 200;) {
      look();
      const ssize_t n = recv(s.fd, b, sizeof b, 0);
      if (!n) return in + "HANGS UP";
      if (n > 0) in.append(b, size_t(n)), idle = 0;
      else idle++, usleep(100);
    }
    return in;
  };
  const Socket hung = call();
  write_all(hung.fd, bytes(messages).substr(0, 10), "a socket"), look();
  const Socket next = call();  // The other machine is back. It never hung up before.
  write_all(next.fd, bytes(messages).substr(0, 7), "a socket");
  CHECK(hears(next, 1).empty());
  write_all(next.fd, bytes(messages).substr(7), "a socket");
  CHECK(hears(next, right(messages).size()) == right(messages) && right(messages).size() == sizeof(nasdaq::AnswerHead) + nasdaq::kPiece);
  write_all(next.fd, bytes(state), "a socket");
  CHECK(hears(next, right(state).size()) == right(state) && !giver.save);
  write_all(next.fd, bytes(newer), "a socket");
  CHECK(hears(next, right(newer).size()) == right(newer) && giver.save);  // It has none that is newer, and makes one.
  Question wrong = state;
  wrong.magic++;
  write_all(next.fd, bytes(wrong), "a socket");
  CHECK(hears(next, 1) == "HANGS UP");
  const Socket last = call();
  write_all(last.fd, bytes(state), "a socket");
  CHECK(hears(last, right(state).size()) == right(state));
  printf("ok   it answers the newest line, each question whole\n");
}
}  // namespace

int main() {
  streams(), goes_on(), own_ways(), from_the_other(), not_yet(), newer_ones_of_ours(), files(), orders_in_a_state(), saver(), looks_in_the_log(), asks_the_other();
  right_later();
  return 0;
}
