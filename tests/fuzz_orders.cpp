// Any bytes on three connections to the exchange, cut anywhere, through the real
// Pipe, command_size() and VenueNode. The input is a list of steps: raw bytes, a
// well-formed command (or nothing would ever trade), a pause, or a restart.
//
// What must hold:
//   - whole messages come out of a connection as they went in, both ways, however
//     they were cut or joined on the way
//   - each trader's commands get into the log with numbers 1, 2, 3 and no holes, and
//     never from a program that was replaced
//   - the simple book of match.cpp, given that log, says the same about every order
//   - an exchange that starts again from that log has the same reports
//   - a trader who logs in is sent every one of those after the last he says he has,
//     in order, and is not let in if he has one that the exchange does not know
#define main match_main  // For its simple book. Its tests are not run here.
#include "match.cpp"
#undef main
#include <map>
#include <memory>

#include "fuzz_help.hpp"
#include "venue_io.hpp"

namespace {
constexpr u32 kRoom = 8;  // Waiting orders. So few that the book is often full.
constexpr std::array<u32, 4> kPrice{99, 100, 200, kPrices - 1};  // Few, so that orders meet.
constexpr std::array<u16, 8> kStock{1, 1, 1, 1, 1, kStocks - 1, 0, kStocks};  // Mostly one, for the same reason. The last two do not exist.
struct Line {
  int ours = -1;
  NodeId id = 0;
  i64 program = 0;
  std::unique_ptr<Pipe> pipe;
  std::string late;         // The end of a command that the next write brings.
  std::string wrote, read;  // Bytes to the exchange.
  std::string said, heard;  // Bytes from it.
  std::map<u16, u64> next;  // For each trader who logged in here, the report he needs next.
};
struct Exchange : World {
  std::unique_ptr<VenueNode> venue;
  std::string log;
  std::array<Line, 3> line;
  NodeId next_id = 16;
  i64 clock = 1000;
  std::map<u16, u64> taken;
  std::map<u16, i64> trades;  // The program that may trade for each trader.
  Command got{};  // What the exchange is answering.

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
    for (auto& l : line) {
      if (l.id != to) continue;
      l.pipe->put(m), l.said += m;
      Report r;
      MUST(m.size() == sizeof r);
      memcpy(&r, m.data(), sizeof r);
      MUST(r.magic == kReportMagic);
      auto& all = venue->reports(r.trader);
      if (r.what == What::Welcome) {
        MUST(!got.id || (got.id <= all.size() && all[got.id - 1].session == i64(got.target)));
        l.next[r.trader] = got.id + 1;
      }
      if (r.number) MUST(r.number == l.next[r.trader]++ && r.number <= all.size() && m == bytes(all[r.number - 1]));
    }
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
    MUST(l.heard == l.said);
    const i64 program = l.program;
    l = {}, l.program = program;
  }
  void write(Line& l, std::string_view m) {
    if (!l.pipe) {
      int fd[2], small = 200;  // So that an answer often has to wait for the reader.
      MUST(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd));
      l.ours = fd[0], l.pipe = std::make_unique<Pipe>(fd[1]), l.id = next_id++, l.program++;
      fcntl(l.ours, F_SETFL, O_NONBLOCK);
      setsockopt(fd[1], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
      setsockopt(fd[0], SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    }
    if (m.empty()) return;
    MUST(::send(l.ours, m.data(), m.size(), 0) == ssize_t(m.size()));
    l.wrote += m;
    // As venue.cpp does it.
    bool stays = l.pipe->read(command_size, [] { return true; }, [&](std::string_view text) {
      l.read += text;
      memcpy(&got, text.data(), sizeof got);
      venue->receive(*this, l.id, text);
      if (!venue->logged_in(l.id, got)) throw std::invalid_argument("not logged in");
    });
    MUST(l.wrote.starts_with(l.read) && (!stays || l.wrote.size() - l.read.size() < sizeof(Command)));
    venue->wake(*this);
    for (auto& x : line) {
      hear(x);
      for (auto [who, next] : x.next) {
        Command his{};
        his.trader = who, his.program = trades[who];
        if (venue->logged_in(x.id, his)) MUST(next == venue->reports(who).size() + 1);
      }
    }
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
  for (int restarts = 0; !in.left.empty();) {
    const u8 what = in.number();
    Line& line = x.line[what % 3];
    if (what / 4 % 8 == 7) {
      if (restarts++ < 4) x.restart();  // Each reads the whole log.
    } else if (what / 4 % 8 == 6) {
      x.clock += 20'000'000;
    } else if (what / 4 % 8 >= 4) {
      x.write(line, std::exchange(line.late, {}).append(in.bytes(in.number())));
    } else {
      const u8 kind = in.number(), price = in.number(), back = in.number(), cut = in.number();
      Command c{};
      c.act = Act(kind % 8), c.side = kind / 8 % 2, c.trader = u16(1 + kind / 16 % 2), c.price = kPrice[price % 4], c.qty = price / 4, c.stock = kStock[what / 32];
      if (c.act != Act::Login) {
        c.id = x.taken[c.trader] + 1 + !line.late.empty(), c.target = c.id - back % 16;
      } else if (auto& all = x.venue->reports(c.trader); back) {  // He says how many reports he has. It may be too many, or from another session.
        c.id = all.size() - std::min<u64>(all.size(), back % 16) + back / 64;
        c.target = u64(back / 32 % 2 + (c.id && c.id <= all.size() ? all[c.id - 1].session : 0));
      }
      c.program = line.program + !line.pipe + i64(&line - x.line.data()) * 1000, c.magic = kCommandMagic;
      std::string all = std::exchange(line.late, {}).append(bytes(c));
      const size_t now = all.size() - cut % sizeof c;
      x.write(line, all.substr(0, now));
      if (line.pipe) line.late = all.substr(now);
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
      MUST((Event{r.order, r.request, r.qty, r.price, r.open, r.trader, r.what, r.why, r.side, bool(r.maker), r.stock}) == said[who][i]);
    }
  }
  std::vector<std::array<u64, 7>> waiting, simply;
  const Matcher& book = x.venue->book();
  for (u16 stock = 1; stock < kStocks; stock++) book.each_order(stock, [&](u8 s, u32 p, u16 t, u64 id, u32 open, u32 filled) { waiting.push_back({stock, s, p, t, id, open, filled}); });
  for (auto& o : simple.all) simply.push_back({o.stock, o.side, o.price, o.trader, o.id, o.open, o.filled});
  std::stable_sort(simply.begin(), simply.end(), [](auto& a, auto& b) { return std::tuple(a[0], a[1], a[2]) < std::tuple(b[0], b[1], b[2]); });
  MUST(waiting == simply && book.resting() == simply.size());
  for (u16 stock : {kStock[0], kStock[5]}) MUST(!book.best(stock, 0) || !book.best(stock, 1) || book.best(stock, 0) < book.best(stock, 1));
  for (auto& l : x.line) x.close(l);
  return 0;
}
