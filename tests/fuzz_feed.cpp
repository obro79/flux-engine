// Price packets into FeedNode. The input is a list of steps: the exchange changes
// its book, writes a packet, starts again, and any packet it ever wrote arrives:
// late, twice, out of order, damaged, or never.
//
// What must hold after every step:
//   - every change is used once, in order, and is the one the exchange made
//   - a damaged packet is never used
//   - when the book is called good: nothing we were told of is missing, it is not in
//     the middle of a command, it is the exchange's book at that change, level by
//     level, and the exchange said something less than 100 ms ago
// One step is a packet that the exchange never sent, with a right checksum. Nobody
// can see through that one. After it, all we ask is that nothing breaks. The
// exchange's repair service gets the same packet as a question, and has to give a
// whole answer to that question or none.
#include <map>
#include <vector>

#include "feed.hpp"
#include "fuzz_help.hpp"
#include "venue_io.hpp"
using namespace flux;

namespace {
constexpr i64 kMs = 1'000'000;
struct Era {  // One session, and every change there has been by its own log.
  Session session;
  std::vector<Md> made;
  i64 clock;             // Its machine's clock less ours.
  u64 told = 0;           // The newest change that we were told of. Every packet says what there was before its session.
  i64 fresh = INT64_MIN;  // When the newest packet to arrive on a line was sent, by our clock.
};
struct Letter {
  std::string text;
  size_t era;
  u64 speaks_of;
  i64 sent;
};
struct Reader : FeedNode, World {
  std::vector<Era> era{{{1, 0, 1}, {}, 0}};
  std::vector<Letter> mail;
  i64 clock = 1000 * kMs, asked = 0;
  u64 expect = 0;
  bool lied = false;

  i64 now() override { return clock; }
  void wake_at(i64) override {}
  void append(std::string_view) override {}
  void flush() override {}
  void send(NodeId, std::string_view m) override {
    Packet h;
    std::string_view body;
    MUST(read_packet(m, h, body));
    asked = h.sent;
  }
  Era& mine() { return era[size_t(session() - 1)]; }  // Sessions are called 1, 2, 3 here.
  void on_snapshot(World&, u64 n) override { expect = n + 1; }
  void on_change(World&, u64 n, const Md& m) override {
    if (!lied) MUST(n == expect++ && n <= mine().made.size() && bytes(m) == bytes(mine().made[n - 1]));
  }

  std::map<std::pair<u8, u32>, u64> levels(const Era& e, u64 n) const {
    std::map<std::pair<u8, u32>, u64> all;
    for (u64 i = 0; i < n; i++)
      if (e.made[i].kind == MdKind::Level) all[{e.made[i].side, e.made[i].price}] = e.made[i].qty;
    return all;
  }
  void write(Pack kind, u64 first, u32 count) {
    Era& e = era.back();
    std::vector<Md> md;
    if (kind == Pack::Data) md.assign(e.made.begin() + long(first - 1), e.made.begin() + long(first - 1 + count));
    if (kind == Pack::Snapshot)
      for (auto [at, qty] : levels(e, first))
        if (qty) md.push_back({MdKind::Level, at.first, 0, 0, at.second, qty, 1, 0, 0});
    mail.push_back({"", era.size() - 1, kind == Pack::Data ? first + count - 1 : kind == Pack::Heartbeat ? first - 1 : first, clock});
    write_packet(mail.back().text, kind, e.session, clock + e.clock, first, md.data(), u32(md.size()), asked);
  }
  void arrive(const Letter& l, NodeId from) {
    Era& e = era[l.era];
    e.told = std::max(e.told, l.speaks_of);
    if (from != kRepair) e.fresh = std::max(e.fresh, l.sent);
    receive(*this, from, l.text);
  }
  void check_book() {
    if (lied || !good()) return;
    const Era& e = mine();
    const u64 n = next() - 1;
    MUST(n >= e.told && n <= e.made.size() && (!n || e.made[n - 1].last));
    MUST(e.fresh > clock - 100 * kMs);
    u32 bid = 0, ask = 0;
    for (auto [at, held] : levels(e, n)) {
      MUST(qty(at.first, at.second) == held);
      if (held && at.first == 0) bid = at.second;
      if (held && at.first == 1 && !ask) ask = at.second;
    }
    MUST(best(0) == bid && best(1) == ask);
  }
};
struct Repairer : World {
  RepairNode node{4, 16};  // It remembers only the last four changes.
  Packet ask;
  Repairer() {
    node.follow(session_mark(1));
    for (u32 i = 1; i <= 9; i++) node.follow({0, i, 0, 1, 100 + i, 5, 1, Act::Limit, 0, kCommandMagic});
  }
  i64 now() override { return 7; }
  void wake_at(i64) override {}
  void append(std::string_view) override {}
  void flush() override {}
  void send(NodeId to, std::string_view m) override {
    Packet h;
    std::string_view body;
    MUST(to == 20 && read_packet(m, h, body) && h.asked == ask.sent && h.session == 1);
    const u64 last = node.changes();
    if (h.kind == Pack::Snapshot) MUST(h.first == last && h.count == last);  // Every order here has a price of its own.
    else if (h.kind == Pack::Heartbeat) MUST(h.first == last + 1 && (!ask.count || ask.first > last));
    else MUST(h.kind == Pack::Data && h.first == ask.first && h.count == std::min<u64>(ask.count, last + 1 - ask.first) && md_at(body, 0).price == 100 + h.first);
  }
  // As a connection does it: the size first.
  void question(const std::string& m) {
    memcpy(&ask, m.data(), sizeof ask);
    try {
      if (const size_t n = ask_size(m.data(), m.size())) node.receive(*this, 20, std::string_view(m).substr(0, n));
    } catch (const std::invalid_argument&) {  // Not a question. That ends the connection.
      MUST(ask.kind < Pack::AskRange && ask.count);
    }
  }
};
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  static Repairer repairer;
  Input in(data, size);
  Reader x;
  x.start(x, "");
  while (!in.left.empty()) {
    const u8 step = in.number(), a = in.number(), b = in.number();
    Era& e = x.era.back();
    const u64 made = e.made.size();
    const size_t before = x.mail.size();
    const NodeId from = kLineA + step / 16 % 3;
    switch (step % 9) {
      case 0:  // One command, of one to four changes.
        for (int n = a % 4; n >= 0; n--) e.made.push_back({MdKind(b % 5 == 0), u8(b / 5 % 2), u8(n == 0), 0, 100u + b / 10 + u32(n), a / 4 % 3u, 1, 0, 0});
        break;
      case 1:
        if (made) x.write(Pack::Data, 1 + (made - 1) * a / 256, u32(std::min<u64>(made - (made - 1) * a / 256, 1 + b % 8)));
        break;
      case 2: x.write(Pack::Heartbeat, made + 1, 0); break;
      case 3: x.write(Pack::Snapshot, made, 0); break;
      case 4:
        if (before) x.arrive(x.mail[before - 1 - a % before], from);
        break;
      case 5:
        if (before) {
          std::string text = x.mail[before - 1 - a % before].text;
          b < 250 ? void(text[b * text.size() / 250] ^= char(1 + a % 255)) : text.resize(a % text.size());
          const u64 damaged = x.counts.damaged;
          x.receive(x, from, text);
          MUST(x.counts.damaged == damaged + 1);
        }
        break;
      case 6:
        x.clock += a % 128 * kMs / 4;
        x.wake(x);
        break;
      case 7: {  // The machine died, and its log may have lost its last commands.
        Era next = e;
        u64 keep = made - std::min<u64>(made, a % 8);
        while (keep && !next.made[keep - 1].last) keep--;
        next.made.resize(keep);
        next.session.begin(e.session.name + 1, keep + 1);
        next.clock = b * 1000 * kMs, next.told = keep, next.fresh = INT64_MIN;
        x.era.push_back(next);
        break;
      }
      case 8: {
        x.lied = true;
        Packet h = in.number<Packet>();
        std::string body(in.bytes(b % 4 * sizeof(Md)));
        body.resize(b % 4 * sizeof(Md));
        h.sent %= i64(1) << 60;  // KNOWN: with times more than 100 years away, see_age() in feed.hpp overflows.
        const Pack kind = Pack(a % 5);
        if (b & 8) h.session = 1, h.first = 1 + h.first % 16;
        else if (b & 4) h.session = e.session.name, h.asked = x.asked;  // Or it would nearly always be thrown away.
        h.magic = kPacketMagic, h.kind = kind, h.count = b % 4, h.crc = packet_crc(h, body);
        x.receive(x, from, std::string(bytes(h)) + body);
        if (kind >= Pack::AskRange) h.count = in.number(), h.crc = packet_crc(h, "");  // A question has a count, but nothing follows it.
        repairer.question(std::string(bytes(h)) + body);
      }
    }
    if (step & 128 && x.mail.size() > before) x.arrive(x.mail.back(), from);
    x.check_book();
  }
  return 0;
}
