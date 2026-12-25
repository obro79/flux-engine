// Any bytes on three connections to the exchange, cut anywhere, through the real
// Pipe, command_size() and VenueNode. The input is a list of steps: raw bytes, a
// well-formed command (or nothing would ever trade), a pause, or a restart.
//
// What must hold:
//   - each trader's commands get into the log with numbers 1, 2, 3 and no holes, and
//     never from a program that was replaced
//   - the simple book of match.cpp, given that log, says the same about every order
//   - an exchange that starts again from that log has the same reports
//   - every report that went out is one of those
#define main match_main  // For its simple book. Its tests are not run here.
#include "match.cpp"
#undef main
#include <map>
#include <memory>

#include "fuzz_help.hpp"
#include "venue_io.hpp"

namespace {
constexpr u32 kRoom = 8;  // Waiting orders. So few that the book is often full.
struct Line {
  int ours = -1;
  NodeId id = 0;
  i64 program = 0;
  std::unique_ptr<Pipe> pipe;
  std::string heard;
};
struct Exchange : World {
  std::unique_ptr<VenueNode> venue;
  std::string log;
  std::array<Line, 3> line;
  NodeId next_id = 16;
  i64 clock = 1000;
  std::map<u16, u64> taken;
  std::map<u16, i64> trades;  // The program that may trade for each trader.

  i64 now() override { return clock; }
  void wake_at(i64) override {}
  void flush() override {}
  void append(std::string_view record) override {
    Command c;
    MUST(record.size() == sizeof c);
    memcpy(&c, record.data(), sizeof c);
    log += record;
    if (is_session_mark(c)) return;
    MUST(c.trader < kTraders);
    if (c.act == Act::Login) trades[c.trader] = c.program;
    else MUST(c.id == ++taken[c.trader] && trades.contains(c.trader) && trades[c.trader] == c.program);
  }
  void send(NodeId to, std::string_view m) override {
    for (auto& l : line)
      if (l.id == to) l.pipe->put(m);
  }
  void restart() {
    for (auto& l : line) close(l);
    auto old = std::exchange(venue, std::make_unique<VenueNode>(kRoom));
    venue->start(*this, std::string(log));
    for (u16 who = 1; old && who < kTraders; who++) {
      auto &before = old->reports(who), &now = venue->reports(who);
      MUST(before.size() == now.size());
      for (size_t i = 0; i < now.size(); i++) MUST(bytes(before[i]) == bytes(now[i]));
    }
  }
  static void close(Line& l) {
    if (l.pipe) ::close(l.ours);
    l.pipe.reset(), l.id = 0;
  }
  void write(Line& l, std::string_view m) {
    if (!l.pipe) {
      int fd[2];
      MUST(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd));
      l.ours = fd[0], l.pipe = std::make_unique<Pipe>(fd[1]), l.id = next_id++, l.program++;
      fcntl(l.ours, F_SETFL, O_NONBLOCK);
    }
    if (m.empty()) return;
    MUST(::send(l.ours, m.data(), m.size(), 0) == ssize_t(m.size()));
    // As venue.cpp does it.
    bool stays = l.pipe->read(command_size, [] { return true; }, [&](std::string_view text) {
      Command c;
      memcpy(&c, text.data(), sizeof c);
      venue->receive(*this, l.id, text);
      if (!venue->logged_in(l.id, c)) throw std::invalid_argument("not logged in");
    });
    venue->wake(*this);
    for (auto& x : line) hear(x);
    if (!stays) close(l);
  }
  void hear(Line& l) {
    if (!l.pipe) return;
    char chunk[4096];
    do {
      l.pipe->flush();
      for (ssize_t n; (n = recv(l.ours, chunk, sizeof chunk, 0)) > 0;) l.heard.append(chunk, size_t(n));
    } while (l.pipe->held());
  }
};
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Input in(data, size);
  Exchange x;
  x.restart();
  for (bool restarted = false; !in.left.empty();) {
    const u8 what = in.number();
    Line& line = x.line[what % 3];
    if (what / 4 % 8 == 7) {
      if (!std::exchange(restarted, true)) x.restart();  // Once: clearing a book with 262,144 prices is most of the work here.
    } else if (what / 4 % 8 == 6) {
      x.clock += 20'000'000;
    } else if (what / 4 % 8 >= 4) {
      x.write(line, in.bytes(in.number()));
    } else {
      const u8 kind = in.number(), price = in.number(), back = in.number(), cut = in.number();
      Command c{};
      c.act = Act(kind % 8), c.side = kind / 8 % 2, c.trader = u16(1 + kind / 16 % 2), c.price = 100 + price % 4, c.qty = price / 4;
      if (c.act != Act::Login) c.id = x.taken[c.trader] + 1, c.target = c.id - back % 16;
      c.program = line.program + !line.pipe + i64(&line - x.line.data()) * 1000, c.magic = kCommandMagic;
      x.write(line, bytes(c).substr(0, cut % sizeof c));
      x.write(line, bytes(c).substr(cut % sizeof c));
    }
  }

  Simple simple;
  simple.room = kRoom;
  std::map<u16, std::vector<Event>> said;
  each_command(x.log, [&](const Command& c) {
    if (!is_order(c)) return;
    simple.apply(c);
    for (auto& e : simple.out)
      if (e.what != What::LevelSet) said[e.trader].push_back(e);
  });
  for (u16 who = 1; who < kTraders; who++) {
    auto& all = x.venue->reports(who);
    MUST(all.size() == said[who].size());
    for (size_t i = 0; i < all.size(); i++) {
      const Report& r = all[i];
      MUST(r.number == i + 1);
      MUST((Event{r.order, r.request, r.qty, r.price, r.open, r.trader, r.what, r.why, r.side, bool(r.maker)}) == said[who][i]);
    }
  }
  std::vector<std::array<u64, 6>> waiting, simply;
  const Matcher& book = x.venue->book();
  book.each_order([&](u8 s, u32 p, u16 t, u64 id, u32 open, u32 filled) { waiting.push_back({s, p, t, id, open, filled}); });
  for (auto& o : simple.all) simply.push_back({o.side, o.price, o.trader, o.id, o.open, o.filled});
  std::stable_sort(simply.begin(), simply.end(), [](auto& a, auto& b) { return std::pair(a[0], a[1]) < std::pair(b[0], b[1]); });
  MUST(waiting == simply && book.resting() == simply.size());
  MUST(!book.best(0) || !book.best(1) || book.best(0) < book.best(1));
  for (auto& l : x.line) {
    MUST(l.heard.size() % sizeof(Report) == 0);
    for (size_t at = 0; at < l.heard.size(); at += sizeof(Report)) {
      Report r;
      memcpy(&r, l.heard.data() + at, sizeof r);
      MUST(r.magic == kReportMagic && (!r.number || (r.number <= x.venue->reports(r.trader).size() && bytes(r) == bytes(x.venue->reports(r.trader)[r.number - 1]))));
    }
    x.close(l);
  }
  return 0;
}
