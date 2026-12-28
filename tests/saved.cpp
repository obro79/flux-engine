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

#include <atomic>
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
inline std::atomic<int> emptied = 0;  // So often the drive was asked to empty its cache.
inline int noted_fsync(int fd) { return note_sync(fd), fsync(fd); }
#define fsync noted_fsync
#if defined(__APPLE__)
template <class... Rest>
int noted_fcntl(int fd, int what, Rest... rest) {
  if (what == F_FULLFSYNC) note_sync(fd), emptied++;
  return fcntl(fd, what, rest...);
}
#define fcntl noted_fcntl
#endif
// A disk that takes a little at a time, or that lets this program wait and not its copies, or that has an error.
inline std::atomic<int> disk_says = 0;
constexpr int kWait = -1;
inline const pid_t first_one = getpid();
inline ssize_t fickle_pwrite(int fd, const void* p, size_t n, off_t at) {
  while (disk_says == kWait && getpid() == first_one) usleep(100);
  if (disk_says > 0) return errno = disk_says, -1;
  static std::atomic<int> calls = 0;
  if (++calls % 50 == 0) return errno = EINTR, -1;
  return pwrite(fd, p, std::min<size_t>(n, 300'000), at);
}
#define pwrite fickle_pwrite

#include "gate_day.hpp"
#include "nasdaq/gate_files.hpp"
#define main gate_main
#include "../src/nasdaq_gate.cpp"
#undef main

namespace {
constexpr i64 kMs = 1'000'000, kHour = 3'600'000 * kMs;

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
// A state is fine and in the log, and messages that it names are not on the disk. Nobody has asked for one of them yet, so
// nobody noticed. Then the other gateway died, and nobody had them.
void lacks_messages() {
  seed = 17;
  Day day(seed, 900);
  PretendDisk theirs;
  Gateway other(theirs, {});
  other.follow(day, 500), other.save();
  const std::string all = theirs.messages;
  const std::vector<std::pair<const char*, std::function<void(std::string&)>>> faults{
      {"all gone", [](std::string& m) { m.clear(); }},
      {"cut", [](std::string& m) { m.resize(m.size() / 2); }},
      {"zeros at the start", [](std::string& m) { m.replace(0, 40, 40, 0); }},
      {"one bit", [](std::string& m) { m[m.size() / 3] ^= 1; }},
  };
  for (auto& [what, fault] : faults) {
    PretendDisk mine;
    Gateway ours(mine, {});
    ours.follow(day, 500), ours.save();
    const auto kept = mine.kept;
    fault(mine.messages);
    PretendDisk alone = mine, dead = mine;
    const Log log{400, 900};
    const auto has = [&](const Place& p) { return log.has(p); };
    i64 now = 1;
    Finder f(mine, has, true, false);
    CHECK(find(f, now, &other)->at.seq == 500 && f.fetched && mine.messages == all);
    // By itself it can make them again if the log still has its start.
    Finder g(alone, [](const Place&) { return true; }, false, false);
    CHECK(!find(g, now, nullptr)->at.seq && alone.kept.empty());
    // Else it opens without them. That is better than not at all, and it says so. The same if the other one is dead.
    for (bool two : {false, true}) {
      Finder h(dead, has, two, false);
      const i64 began = now;
      CHECK(h.find(now) || two);
      CHECK(!h.complaint.empty() && (!two || find(h, now, nullptr)->at.seq == 500) && now - began <= Finder::kPatience + kMs && dead.kept == kept);
    }
  }
  printf("ok   a gateway notices at its start that messages are gone, and gets them while somebody has them\n");
}
// Each of two gateways lacks what only the other one has. So each has to give while it searches.
void help_each_other() {
  seed = 19;
  Day day(seed, 900);
  PretendDisk disks[2];
  std::string all;
  for (auto& d : disks) {
    Gateway g(d, {});
    g.follow(day, 500), g.save(), all = d.messages;
  }
  const auto blocks = nasdaq::blocks_of(disks[0].kept.at(500));
  CHECK(blocks.size() > 4);
  for (size_t i = 0; i < blocks.size(); i++) disks[i % 2].messages[blocks[i].at + blocks[i].size / 2] ^= 1;
  const Log log{400, 900};
  const auto has = [&](const Place& p) { return log.has(p); };
  Finder f[2]{Finder(disks[0], has, true, false), Finder(disks[1], has, true, false)};
  bool done[2]{};
  i64 now = 1;
  for (; !done[0] || !done[1]; now += kMs) {
    CHECK(now < 5000 * kMs);
    for (int i : {0, 1}) {
      if (done[i] || (done[i] = f[i].find(now).has_value())) continue;
      bool save = false;
      if (const auto q = f[i].ask(now)) f[i].hear(now, nasdaq::give(disks[1 - i], *q, 0, save));
      CHECK(!save);
    }
  }
  CHECK(disks[0].messages == all && disks[1].messages == all);
  printf("ok   two gateways that each lack something mend each other\n");
}
// The state of the other one is ahead of our log for so long that a newer one was asked for. There is none, and later this
// one is just right.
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

void mend(std::string& whole) {
  const u32 sum = crc32(whole.data() + sizeof sum, whole.size() - sizeof sum);
  memcpy(whole.data(), &sum, sizeof sum);
}
// A state with a right checksum that no gateway should write. A program with a mistake in it did. It must not
// stop the gateway, and least of all at every start.
void no_sense() {
  seed = 9;
  Day day(seed, 900);
  PretendDisk disk;
  Gateway g(disk, {});
  g.follow(day, 300), g.save(), g.follow(day, 500);
  const std::string good = g.state();
  auto number = [&](size_t at) {
    u64 n;
    return memcpy(&n, &good.at(at), sizeof n), n;
  };
  // Where things are in it. Behind the blocks comes the book: how many orders, a byte for each trader and one for the
  // day, the highest number of each, and the orders. Then the clocks and numbers, two yes or no, and the session.
  const size_t blocks = nasdaq::kStateHead + 8, book = blocks + number(blocks - 8) * sizeof(nasdaq::Block), numbers = book + 8 + kTraders + 1, order = numbers + 8 + 8 * number(numbers);
  const size_t open = order + 32 * number(book) + sizeof(nasdaq::Stamp) + 7 * 8, session = open + 2 + 8, prices = session + 10 + 8;
  CHECK(number(book) > 5 && number(blocks) == 0 && good.substr(session, 10) == "ABCDEFGHIJ" && number(prices) > 5 && good[open] == 1);
  // Behind the names of the stocks: how many accounts, the number of each, and then the first one's user name behind its length.
  const auto& accounts = g.edge.accounts();
  const size_t trader = good.find(accounts.begin()->second.user, prices) - 8 - 2 * accounts.size();
  CHECK(number(trader - 8) == accounts.size() && u8(good[trader]) == accounts.begin()->first && !good[trader + 1]);
  auto put = [&](size_t at, auto x) { return [=](std::string& s) { s.replace(at, sizeof x, bytes(x)); }; };
  const std::vector<std::pair<const char*, std::function<void(std::string&)>>> all{
      {"longer", [](std::string& s) { s += 'x'; }},
      {"shorter", [](std::string& s) { s.pop_back(); }},
      {"half", [](std::string& s) { s.resize(s.size() / 2); }},
      {"nothing but the start", [](std::string& s) { s.resize(nasdaq::kStateHead); }},
      {"a hole in the messages", put(blocks + sizeof(nasdaq::Block), ~u64(0) - 50)},
      {"a block that is not there", put(prices + 8, u32(1) << 30)},
      {"an order with a number that reaches into another trader's", put(order, ~u64(0))},
      {"an order that is neither post-only nor not", put(order + 25, u8(7))},
      {"a day that is neither open nor not", put(open, u8(2))},
      {"a day that is open and has no session", [&](std::string& s) { s = good.substr(0, session - 8) + std::string(8 + 8 * (kStocks - 1) + 8 + 8, 0); }},
      {"a time that no message could say", put(open - 24, u64(1) << 48)},
      {"a clock that is years away", put(open - 48, i64(1) << 62)},
      {"a clock that was looked at years ago", put(open - 40, std::numeric_limits<i64>::min())},
      {"a midnight that is days away", put(open - 32, -(i64(1) << 48))},
      {"a midnight that is years away", put(open - 32, std::numeric_limits<i64>::min())},
      {"a session without a name", put(session, ' ')},
      {"an account of a trader that there can not be", put(trader, u16(60'000))},
      {"an account of a trader who has none in the exchange", put(trader, u16(kTraders - 1))},
      {"a session whose name no listener takes", put(session, '\n')},
  };
  for (auto& [what, change] : all) {
    PretendDisk d = disk;
    std::string bad = good;
    change(bad), mend(bad), d.kept[500] = bad;
    CHECK(bad != good && nasdaq::good_state(bad));
    auto start = [&](bool again) { return *Finder(d, [](const Place& p) { return p.seq; }, false, again, kFew).find(1); };
    const Beginning b = start(false);
    CHECK(b.at.seq == 500);
    bool thrown = false;
    try {
      Tape tape(d, kEach);
      Edge edge(tape.make(), kFew);
      nasdaq::begin_with(d, tape, edge, b);
    } catch (const StartAgain&) {
      thrown = true;
    }
    if (!thrown) printf("taken: %s\n", what);
    CHECK(thrown && d.kept.size() == 1);
    const Beginning next = start(true);
    CHECK(next.at.seq == 300);
    Gateway back(d, next);
    back.follow(day, day.log.size()), same(back.edge, day.edge);
  }
  // Under the number of another record, so that it could not even be deleted.
  PretendDisk d = disk;
  d.kept[700] = good;
  CHECK(Finder(d, [](const Place& p) { return p.seq; }, false, false, kFew).find(1)->at.seq == 300);
  // A public message that fits into no packet: the one who sends them would try it for ever. First it is in the state, then in a block.
  Gateway h(disk, {{1, 0, 300, 77}, disk.kept.at(300)});
  soup::Messages& all_public = h.edge.prices();
  auto refused = [&] {
    try {
      const Beginning b{h.place(), h.state()};
      Gateway(disk, b).edge.prices().at(all_public.next() - 1);
    } catch (const std::runtime_error&) {
      return 'r';
    } catch (const StartAgain&) {
      return 's';
    }
    return ' ';
  };
  while (all_public.next() % kEach != 1) all_public.add("x");
  CHECK(refused() == ' ');
  all_public.add(std::string(mold::kPacket, 'x'));
  CHECK(refused() == 'r');
  while (all_public.next() % kEach != 1) all_public.add("x");
  CHECK(refused() == 's');
  printf("ok   a state that makes no sense goes, and the one before it is used\n");
}

// The other gateway says things that can not be. That must not cost us what we have, or keep us from an honest one later.
void lies() {
  seed = 13;
  Day day(seed, 900);
  PretendDisk theirs;
  Gateway other(theirs, {});
  other.follow(day, 500), other.save();
  Log log{400, 900};
  i64 now = 1;
  auto finder = [&](PretendDisk& mine, bool again) { return Finder(mine, [&](const Place& p) { return log.has(p); }, true, again, kFew); };
  // One answer that is not true, to a new gateway that asks for the first time.
  auto told = [&](Finder& f, u64 state, u64 whole, std::string_view all) {
    CHECK(!f.find(now));
    now += Finder::kPause;
    const auto q = f.ask(now);
    CHECK(q);
    f.hear(now, std::string(bytes(nasdaq::AnswerHead{*q, state, whole, all.size()})).append(all));
  };
  {  // It has the state of a record that will never be. So nothing that anybody has is newer.
    PretendDisk mine;
    Finder f = finder(mine, false);
    told(f, ~u64(0) - 1, 10, "0123456789");
    CHECK(find(f, now, &other)->at.seq == 500);
  }
  {  // It has one of no record, and then the rest of another one.
    PretendDisk mine;
    Finder f = finder(mine, false);
    told(f, 0, 100, "0123456789");
    CHECK(!f.find(now) && f.ask(now += Finder::kPause)->from == 0);
    CHECK(find(f, now, &other)->at.seq == 500);
  }
  for (u64 whole : {u64(1) << 60, u64(5), nasdaq::kMostState + 1}) {  // It has more than there is memory for. Or less than it sends.
    PretendDisk mine;
    Finder f = finder(mine, false);
    told(f, 500, whole, "0123456789");
    CHECK(f.ask(now += Finder::kPause)->from == 0);
    CHECK(find(f, now, &other)->at.seq == 500);
  }
  // A state that makes no sense, or one that names messages that nobody has. Its checksum is right.
  std::string bad = theirs.kept.at(500), nobody = bad;
  bad += 'x', mend(bad);
  nobody[nasdaq::kStateHead + 8 + 12] ^= 1, mend(nobody);
  for (const std::string& lie : {bad, nobody}) {
    PretendDisk mine;
    Gateway ours(mine, {});
    ours.follow(day, 450), ours.save();
    const auto kept = mine.kept;
    Finder f = finder(mine, true);  // It would rather have the state of the other one.
    PretendDisk liar;
    liar.kept[500] = lie, liar.messages = theirs.messages;
    Gateway bad_one(liar, {});
    bad_one.read = 500;
    CHECK(!find(f, now, &bad_one, 500) && mine.kept == kept);
    // Without an honest one it goes on with its own. That may take a second.
    Finder g = finder(mine, true);
    CHECK(find(g, now, &bad_one)->at.seq == 450 && mine.kept == kept);
    // And one that has nothing gets all as soon as there is an honest one.
    PretendDisk empty;
    Finder h = finder(empty, false);
    CHECK(!find(h, now, &bad_one, 3000) && empty.kept.empty());
    CHECK(find(h, now, &other)->at.seq == 500);
  }
  // Somebody has a new state all the time, and all are nonsense. We have a good one.
  PretendDisk mine;
  mine.messages = theirs.messages, mine.kept = theirs.kept;
  Finder f = finder(mine, true);
  std::optional<Beginning> b;
  const i64 began = now;
  for (u64 n = 501; !(b = f.find(now)) && now - began < 5'000 * kMs; now += kMs)
    if (const auto q = f.ask(now)) f.hear(now, std::string(bytes(nasdaq::AnswerHead{*q, q->state ? q->state : n++, bad.size(), bad.size()})).append(bad));
  CHECK(b && b->at.seq == 500);
  printf("ok   whatever the other gateway says, it loses nothing, and can still get all from an honest one\n");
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
  CHECK(lseek(fd, 40, SEEK_SET) == 40 && write(fd, &x, 1) == 1);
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
  // And no longer: what comes after its end is not the time that it took.
  s.emplace(d.path, 0);
  save(*s, third, 0);
  siginfo_t how{};
  CHECK(!waitid(P_ALL, 0, &how, WEXITED | WNOWAIT) && how.si_status == 0);
  s->look(now_ns());
  CHECK(s->may(now_ns() + kHour));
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
  Giver nobody;
  CHECK(ask_other(link, port, state, disk, nobody).empty());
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
    const std::string got = ask_other(link, port, state, disk, nobody);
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

  // It asks us, and does not answer before it has our answer. If each waited for the other, both would for ever.
  {
    Giver giver;
    const std::string here = d.path + "/here";
    giver.door = Socket(open_link(here, true)), fcntl(giver.door.fd, F_SETFL, O_NONBLOCK);
    std::thread other([&] {
      const Socket s(accept(door.fd, nullptr, nullptr)), back(open_link(here, false));
      fcntl(back.fd, F_SETFL, 0);
      Question q;
      CHECK(recv(s.fd, &q, sizeof q, MSG_WAITALL) == sizeof q);
      write_all(back.fd, bytes(messages), "a socket");
      std::string in(right(messages).size(), 0);
      CHECK(recv(back.fd, in.data(), in.size(), MSG_WAITALL) == ssize_t(in.size()) && in == right(messages));
      write_all(s.fd, right(q), "a socket");
      char x;
      CHECK(recv(s.fd, &x, 1, 0) == 0);
    });
    CHECK(ask_other(link, port, state, disk, giver) == right(state));
    link = Socket();
    other.join();
  }
  printf("ok   whoever waits for an answer gives one meanwhile\n");

  // Whoever is asked.
  Giver giver;
  giver.door = std::move(door), fcntl(giver.door.fd, F_SETFL, O_NONBLOCK);
  auto look = [&] {  // As the program does: it asks first who has something to say.
    pollfd p[2] = {{giver.door.fd, POLLIN, 0}, {giver.link.fd, short(giver.say.out.empty() ? POLLIN : POLLOUT), 0}};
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

// Pieces are written on a thread. Whoever reads gets the newest all the same, a copy of the program writes what is
// still in its memory, and a disk that takes nothing is not kept quiet.
void behind() {
  Dir d;
  std::filesystem::create_directories(d.path);
  auto piece = [](u64 n) { return std::string(10'000, char('a' + n % 26)); };
  constexpr u64 kPieces = 3000;
  bool waited = false;
  for (int tries = 0; tries < 20 && !waited; tries++) {
    const File a(d.path + "/a", O_RDWR | O_CREAT | O_TRUNC), b(d.path + "/b", O_RDWR | O_CREAT | O_TRUNC);
    std::optional<nasdaq::Behind> w(std::in_place, a.fd);
    for (u64 n = 0; n < kPieces; n++) w->write(n * 10'000, piece(n));
    const pid_t child = fork();
    if (!child) {
      if (dup2(b.fd, a.fd) < 0) _exit(1);  // What the copy writes goes into the other file.
      try {
        w->finish(), _exit(0);
      } catch (...) {
        _exit(1);
      }
    }
    const std::string* last = w->find((kPieces - 1) * 10'000, 10'000);
    CHECK(!last || *last == piece(kPieces - 1));
    int how = 0;
    CHECK(waitpid(child, &how, 0) == child && WIFEXITED(how) && !WEXITSTATUS(how));
    w->write(0, piece(7));  // The same place once more: the later one counts.
    if (last = w->find(0, 10'000); last) CHECK(*last == piece(7));
    CHECK(!w->find(5000, 10'000));  // Parts of two. So both are in the file now.
    w.reset();
    auto read = [](const File& f, u64 n) {
      std::string s(10'000, 0);
      const ssize_t got = pread(f.fd, s.data(), s.size(), off_t(n * 10'000));
      return s.substr(0, size_t(std::max<ssize_t>(got, 0)));
    };
    CHECK(read(a, 0) == piece(7));
    for (u64 n = 1; n < kPieces; n++) CHECK(read(a, n) == piece(n));
    waited = read(b, kPieces - 1) == piece(kPieces - 1);
  }
  CHECK(waited);
  const File closed(d.path + "/a", O_RDONLY);
  bool said = false;
  try {
    nasdaq::Behind w(closed.fd);
    w.write(0, "x"), w.finish();
  } catch (const std::runtime_error&) {
    said = true;
  }
  CHECK(said);
  printf("ok   messages that wait to be written can be read, a copy that saves writes them, and an error is told\n");
}

// While the disk takes nothing, everybody still gets what he asks for, and a copy of the program saves a whole state. The
// thread owes all of it meanwhile. A disk that is full leaves no state that lacks something, and the program hears of it.
void disk_that_waits() {
  seed = 14;
  Day day(seed, 1500);
  Dir d;
  alarm(60);  // Whoever waits for this disk here would do it for ever.
  auto open = [&] { return std::make_unique<nasdaq::Folder>(d.path, [](const char*) {}); };
  auto saves_in_a_copy = [](Gateway& g, int says) {
    const pid_t child = fork();
    if (!child) {
      disk_says = says;
      try {
        g.save(), _exit(0);
      } catch (const std::runtime_error&) {
        _exit(3);
      }
    }
    int how = 0;
    CHECK(waitpid(child, &how, 0) == child && WIFEXITED(how));
    return WEXITSTATUS(how);
  };
  auto from_disk = [&](u64 seq) {  // What another program finds there now.
    const auto disk = open();
    const std::string whole = disk->state(seq, 0, ~size_t(0));
    CHECK(nasdaq::good_state(whole));
    Gateway g(*disk, {*nasdaq::place_of(whole), whole});
    Edge truth = truth_at(day, seq);
    same(g.edge, truth);
  };
  {
    const auto disk = open();
    Gateway g(*disk, {});
    disk_says = kWait;
    g.follow(day, 900);
    CHECK(std::filesystem::file_size(d.path + "/messages") == 0);
    Edge truth = truth_at(day, 900);
    same(g.edge, truth);
    CHECK(saves_in_a_copy(g, kWait) == 0);
    from_disk(900);
    g.follow(day, 1200);
    CHECK(saves_in_a_copy(g, ENOSPC) == 3 && disk->states() == std::vector<u64>{900});
    disk_says = ENOSPC;
    std::string why;
    try {
      g.save();
    } catch (const std::runtime_error& e) {
      why = e.what();
    }
    CHECK(why.ends_with(strerror(ENOSPC)) && disk->states() == std::vector<u64>{900});
    // From now on everything says so, and does not go on as if nothing had happened.
    for (int kind = 0; kind < 2; kind++) {
      bool said = false;
      try {
        kind ? void(disk->read(0, 10)) : disk->write(1 << 30, "x");
      } catch (const std::runtime_error&) {
        said = true;
      }
      CHECK(said);
    }
  }
  disk_says = 0;  // There is room again, and the next one goes on from the last whole state.
  from_disk(900);
  {
    const auto disk = open();
    const std::string whole = disk->state(900, 0, ~size_t(0));
    Gateway g(*disk, {*nasdaq::place_of(whole), whole});
    g.follow(day, 1500), g.save();
  }
  from_disk(1500);

  // The same place twice, and both still wait. The later one counts. And what waits has an end.
  const File nowhere("/dev/null", O_RDWR);
  nasdaq::Behind w(nowhere.fd);
  disk_says = kWait;
  w.write(0, "old"), w.write(0, "new");
  CHECK(w.find(0, 3) && *w.find(0, 3) == "new");
  disk_says = 0, w.finish();
  const std::string large(1 << 20, 'x');
  for (int turn = 0; turn < 2; turn++) {
    disk_says = kWait;
    for (u64 n = 0; n < 256; n++) w.write(100 + (n << 20), large);
    w.write(0, "x");
    std::atomic<bool> let_go = false;
    std::thread later([&] { usleep(200'000), let_go = true, disk_says = 0; });
    w.write(0, "y");  // The memory is full. So this one waits until all is written.
    CHECK(let_go);
    later.join(), w.finish();
  }
  // A part of what waits is only in the file when the thread has written it. And the end of the program waits for the rest.
  const File f(d.path + "/parts", O_RDWR | O_CREAT);
  auto there = [&](off_t at, size_t size) {
    std::string s(size, 0);
    return s.substr(0, size_t(std::max<ssize_t>(pread(f.fd, s.data(), size, at), 0)));
  };
  {
    nasdaq::Behind parts(f.fd);
    auto soon = [&] { return disk_says = kWait, std::thread([] { usleep(200'000), disk_says = 0; }); };
    std::thread one = soon();
    parts.write(0, "hello");
    CHECK(!parts.find(1, 3) && there(1, 3) == "ell");
    one.join(), one = soon();
    parts.write(5, "first"), parts.write(100, "second"), parts.write(50, "third"), one.detach();
  }
  CHECK(there(0, 10) == "hellofirst" && there(100, 6) == "second" && there(50, 5) == "third");
  alarm(0);
  printf("ok   while the disk takes nothing all can be read and saved, and one that is full is told and leaves no half state\n");
}
// What --store says about the cache of the drive.
void stores() {
  Dir d;
  auto says = [&](std::vector<std::string> more) {
    const pid_t child = fork();
    if (!child) {
      more.insert(more.begin(), {"nasdaq_gate", "--dir", d.path, "--setup", d.path + "/none"});
      std::vector<char*> args;
      for (auto& s : more) args.push_back(s.data());
      const File quiet("/dev/null", O_RDWR);
      dup2(quiet.fd, 2);
      const int end = gate_main(int(args.size()), args.data());  // It ends because there is no setup.
      _exit(end == 1 && std::filesystem::exists(d.path + "/streams/messages") ? 10 + forced : 0);
    }
    int how = 0;
    CHECK(waitpid(child, &how, 0) == child && WIFEXITED(how));
    return WEXITSTATUS(how);
  };
  CHECK(says({"--store", "dsik"}) == 0);  // Before anything is touched.
  CHECK(says({}) == 11 && says({"--store", "disk"}) == 11 && says({"--store", "memory"}) == 10);
  for (bool disk : {false, true}) {
    forced = disk, synced.clear(), emptied = 0;
    // The life before may have been one with --store memory, and what it left is then only in the cache of the drive.
    nasdaq::Folder folder(d.path, [](const char*) {});
    CHECK(synced == std::vector<std::string>{"folder"});
    folder.write(0, "x"), folder.keep(1 + disk, "a state");
    CHECK((synced == std::vector<std::string>{"folder", "messages", "state.new", "folder"}));
#if defined(__APPLE__)
    CHECK(emptied == (disk ? 4 : 0));
#endif
  }
  printf("ok   the drive is asked to empty its cache with --store disk, from the start on, and never with memory\n");
}

int main() {
  streams(), goes_on(), own_ways(), from_the_other(), not_yet(), newer_ones_of_ours(), no_sense(), lies(), files(), behind(), disk_that_waits(), stores(), orders_in_a_state(), saver(), looks_in_the_log(), asks_the_other();
  right_later(), lacks_messages(), help_each_other();
  return 0;
}
