// The saved state of a gateway (src/nasdaq/saved.hpp), given any bytes. The input: a byte of choices, then
// either the whole state, or changes to a real one of 130,000 bytes, which nobody guesses. With choice 1 the
// checksum in front is made right again: then somebody wrote it, but a program with a mistake in it.
//
// What must hold:
//   - without its right checksum, or with any byte of it changed, it is not taken. Nor if it is longer than it says
//   - with a right checksum it is taken or refused. If it is refused it goes from the disk, and the gateway begins
//     with the older one that is still good. It never comes to the same one again
//   - whatever was taken, the gateway lives with it: it reads on in the log, and tells the clients and the public all
//     that it has. It may only find out that messages on the disk are damaged (StartAgain)
//   - what it saves then can be read again, and is the same
//   - a state that was not changed gives what one gives that read the whole log
#include "fuzz_help.hpp"
#include "gate_day.hpp"
#include "nasdaq/gate.hpp"

namespace {
constexpr i64 kSecond = 1'000'000'000;
// Three moments: before the day is open, in the middle of it, and after its end.
struct Made {
  Day day{3, 400};
  PretendDisk disk;
  std::vector<u64> at{7, 250, 390};
  std::vector<std::string> state;
  struct Text {
    size_t at, inside;  // Where its length is, and that of the text that it is in, or 0.
  };
  struct Map {
    std::vector<size_t> parts;  // Where each begins. Most of a state are the names of 16,383 stocks, and nearly all are empty.
    std::vector<Text> texts;
  };
  std::vector<Map> map;

  Made() {
    Gateway g(disk, {});
    for (u64 n : at) g.follow(day, n), state.push_back(g.state()), map.push_back(cut(state.back()));
    g.follow(day, day.log.size());
    MUST(day.edge.over() && day.edge.prices().next() > 100);
  }
  static Map cut(const std::string& whole) {
    snapshot::Reader r{std::string_view(whole).substr(nasdaq::kStateHead)};
    Map m;
    auto place = [&] { return whole.size() - r.in.size(); };
    auto text = [&](bool stream = false) {
      std::string s;
      m.texts.push_back({place(), 0}), r.text(s);
      if (stream) m.texts.push_back({place() - s.size() + sizeof(u64) + sizeof(u32) * number(s, 0), m.texts.back().at});  // The messages that fill no block yet.
    };
    m.parts = {sizeof(u32) + sizeof(u64), place()};  // The place of the record comes behind the checksum and what it is.
    read_blocks(r), m.parts.push_back(place());
    read_book(r), m.parts.push_back(place());
    r.in.remove_prefix(kClocks + kNumbers), m.parts.push_back(place());
    text(), text(true), text(), text();  // The session, its public stream, stocks 1 and 2.
    m.parts.push_back(place());
    std::string none;
    for (u16 stock = 3; stock < kStocks; stock++) r.text(none);
    m.parts.push_back(place());
    std::vector<u16> traders;
    for (r.list(traders); !traders.empty(); traders.pop_back()) text(), text(), text(true);
    return m.parts.push_back(place()), m;
  }
  static u64 number(const std::string& s, size_t at) {
    u64 n;
    return memcpy(&n, &s.at(at), sizeof n), n;
  }
  static void read_blocks(snapshot::Reader& r) {
    std::vector<nasdaq::Block> blocks;
    r.list(blocks);
  }
  static void read_book(snapshot::Reader& r) {
    Matcher book(kFew);
    book.carry(r);
  }
  static constexpr size_t kClocks = sizeof(nasdaq::Stamp) + 5 * sizeof(i64), kNumbers = 2 * sizeof(u64) + 2;  // As Edge::carry() writes them.
};

void mend(std::string& whole) {
  if (whole.size() < nasdaq::kStateHead) return;
  const u32 sum = crc32(whole.data() + sizeof sum, whole.size() - sizeof sum);
  memcpy(whole.data(), &sum, sizeof sum);
}
// Edge can not count with a time that is thousands of years away, and does not look whether a state has one.
// ALL=1 leaves it, and finds that at once. Else nothing behind it would be found.
void mend_clocks(std::string& whole) {
  if (getenv("ALL") || whole.size() < nasdaq::kStateHead) return;
  snapshot::Reader r{std::string_view(whole).substr(nasdaq::kStateHead)};
  try {
    Made::read_blocks(r), Made::read_book(r);
  } catch (const std::runtime_error&) {
    return;
  }
  if (r.in.size() < Made::kClocks) return;
  size_t at = whole.size() - r.in.size() + sizeof(nasdaq::Stamp) + sizeof(i64);
  for (u64 most : {u64(1) << 60, u64(1) << 60, u64(1) << 60, u64(1) << 48}) {  // wall_, wall_at_, midnight_, time_
    u64 x;
    memcpy(&x, whole.data() + at, sizeof x), x %= most, memcpy(whole.data() + at, &x, sizeof x);
    at += sizeof x;
  }
}
void change(Input& in, std::string& whole, const Made::Map& map) {
  static constexpr std::array<u64, 12> kOdd{0, 1, 2, 7, 8, 255, 65'535, u64(1) << 32, (u64(1) << 48) - 1, u64(1) << 48, u64(1) << 63, ~u64(0)};
  const u8 what = in.number(), where = in.number();
  auto& parts = map.parts;
  const size_t part = where % parts.size(), begin = parts[part], end = part + 1 < parts.size() ? parts[part + 1] : whole.size();
  const size_t at = std::min(whole.size(), begin + in.number<u16>() % (std::max(end, begin + 1) - begin)), n = what / 10;
  switch (what % 10) {
    case 0:
    case 1:
      if (at < whole.size()) whole[at] = char(whole[at] ^ in.number());
      break;
    case 2: whole.replace(at, sizeof(u64), bytes(kOdd[n % kOdd.size()])); break;
    case 3: whole.erase(at, n); break;
    case 4: whole.insert(at, in.bytes(n)); break;
    case 5: whole.replace(at, n, in.bytes(n)); break;
    case 6: whole.resize(at); break;
    case 7: whole.append(in.bytes(n)); break;
    case 8:
    case 9: {  // A text is longer or shorter, and all the lengths are right.
      const auto [length, inside] = map.texts[where % map.texts.size()];
      if (length + sizeof(u64) > whole.size() || inside + sizeof(u64) > whole.size()) break;
      const u64 had = Made::number(whole, length), begins = length + sizeof had;
      if (had > whole.size() - begins) break;
      const u64 less = what % 10 == 8 ? 0 : std::min<u64>(n, had);
      const std::string more(what % 10 == 8 ? in.bytes(n * n) : "");
      whole.replace(begins, less, more);
      for (size_t l : {length, inside})
        if (l) whole.replace(l, sizeof had, bytes(Made::number(whole, l) + more.size() - less));
      break;
    }
  }
}

// One life of the gateway, as in nasdaq_gate.cpp: it begins with this, somebody tells it more, and everybody asks it for all.
std::string live(const Made& made, PretendDisk& disk, const Beginning& b, Input in, bool& began) {
  Tape tape(disk, kEach);
  nasdaq::Gate gate(tape.make(), kFew, {});
  nasdaq::begin_with(disk, tape, gate.edge(), b), began = true;
  static const nasdaq::Setup setup = nasdaq::Setup::read("stock 1 AAPL\nstock 3 NEW\naccount USER1 a 1 FRM1\naccount USER2 b 2 FRM2\naccount USER3 c 3 FRM3\naccount USER4 d 4 FRM4\n");
  gate.configure(setup);
  i64 now = 100 * kSecond;
  gate.exchange_opened(now, 5);
  u64 packets = 0;
  auto tick = [&] {
    gate.tick(now += 60'000'000, 40'000 * kSecond, [](i64) { return i64(0); });
    gate.publish(now, [&](std::string_view p) {
      mold::Header h;
      MUST(mold::read_header(p, h) && packets++ < 100'000);
    });
    gate.to_exchange().clear();
  };
  auto exchange = [&](i64 session) {
    gate.follow(session_mark(session), "");
    Report r{};
    r.magic = kReportMagic, r.what = What::Welcome, r.session = session, r.program = now;
    gate.exchange_said(now, bytes(r)), gate.at_end(now);
  };
  auto record = [&](u64 n) { gate.follow(made.day.log[n].c, made.day.log[n].tails); };
  auto everybody = [&] {
    if (gate.open())
      for (u32 id = 1; id <= 4; id++) {
        gate.client_opened(id, now);
        std::string login;
        soup::put(login, soup::LoginRequest{"USER" + std::to_string(id), std::string(1, char('a' + id - 1)), "", 1});
        gate.client_said(id, now, 40'000 * kSecond, login);
      }
    int more = 3;
    for (int i = 0; more; i++, more--) {
      MUST(i < 1000);
      tick();
      for (u32 id = 1; id <= 4; id++)
        if (auto* c = gate.client(id)) {
          c->sent(now, c->output().size());
          if (c->behind()) more = 3;  // It gets one piece after the other.
        }
    }
    for (u32 id = 1; id <= 4; id++) gate.client_closed(id);
    std::string answer;
    if (gate.edge().begun())
      for (u64 n : {u64(1), gate.edge().prices().next() / 2, gate.edge().prices().next() - 1}) gate.answer(answer, mold::question(mold::Session(gate.edge().session()), n, 50));
  };
  exchange(5), everybody();
  std::string state;
  if (const u64 seq = b.at.seq; std::find(made.at.begin(), made.at.end(), seq) != made.at.end())
    for (u64 n = seq; n < std::min(seq + 60, made.day.log.size()); n++) record(n);
  while (!in.left.empty()) record(in.number<u16>() % made.day.log.size());
  exchange(6), everybody();
  return nasdaq::pack({1, 0, 1, 1}, tape, gate.edge());
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  static const Made made;
  Input in(data, size);
  const u8 choice = in.number();
  const size_t which = choice / 4 % made.state.size();
  std::string whole;
  bool longer = false;  // By something behind it that nobody reads.
  if (choice & 2) {
    whole = made.state[which];
    for (u8 left = in.number() % 8; left; left--) change(in, whole, made.map[which]);
    longer = whole.size() > made.state[which].size() && whole.starts_with(made.state[which]);
  } else {
    whole = in.bytes(in.left.size());
    if (choice & 64 && whole.size() >= nasdaq::kStateHead) whole.replace(sizeof(u32), sizeof nasdaq::kStateMagic, bytes(nasdaq::kStateMagic));
  }
  const bool as_it_was = whole == made.state[which];
  if (choice & 1) mend_clocks(whole), mend(whole);
  else if (!as_it_was) return !nasdaq::good_state(whole) ? 0 : (abort(), 1);

  // It is the newest one on the disk, and there is one before it that is good.
  PretendDisk disk = made.disk;
  const auto at = nasdaq::place_of(whole);
  constexpr u64 kOlder = 6;
  static const std::string older = [] {
    PretendDisk d;
    Gateway g(d, {});
    return g.follow(made.day, kOlder), g.state();
  }();
  disk.kept[kOlder] = older;
  const u64 seq = at ? at->seq : 1000;
  if (seq != kOlder) disk.kept[seq] = whole;
  std::string after;
  bool taken = false, refused = false;
  for (int life = 0; life < 3 && after.empty(); life++) {
    // The log has lost its start, but both states fit it.
    Finder finder(disk, [&](const Place& p) { return p.seq; }, false, life > 0, kFew);
    const auto b = finder.find(1);
    MUST(b && !b->whole.empty() && nasdaq::good_state(b->whole) && disk.kept.contains(b->at.seq));
    if (taken = b->at.seq != kOlder; !taken) break;  // That one is good.
    MUST(!refused);  // Not twice.
    bool began = false;
    try {
      after = live(made, disk, *b, in, began);
    } catch (const StartAgain&) {
      refused = !began;
      MUST(disk.kept.contains(b->at.seq) == began);  // Or the next start would take it again.
    }
  }
  MUST((!as_it_was || taken || seq == kOlder) && !(longer && !after.empty()));
  if (after.empty()) return 0;
  Tape tape(disk, kEach);
  Edge edge(tape.make(), kFew);
  nasdaq::put_into(tape, edge, {{}, after});
  MUST(nasdaq::pack({1, 0, 1, 1}, tape, edge) == after);
  if (!as_it_was || seq < 8) return 0;
  // Nobody changed anything, so it tells what one tells that has read the log.
  Gateway g(disk, {*at, whole});
  MUST(g.state() == whole);
  g.follow(made.day, made.day.log.size());
  Edge& truth = const_cast<Edge&>(made.day.edge);
  MUST(g.edge.prices().next() == truth.prices().next());
  for (u64 n = 1; n < truth.prices().next(); n++) MUST(g.edge.prices().at(n) == truth.prices().at(n));
  return 0;
}
