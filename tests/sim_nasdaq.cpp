// Nasdaq's formats in the pretend world: two machines, each with an exchange (src/safe.hpp)
// and a gateway beside it (src/nasdaq/gate.hpp), the witness, four clients who send OUCH over
// connections that break, and a listener who hears ITCH on two lines.
//
// These are always true. The truth is worked out from the released records.
//  1. What a client gets as message N is message N of the final log, bit for bit. The same
//     for the listener, whichever line or machine it comes from.
//  2. Of the orders of one client none is skipped: when one is in the log, all it sent before
//     are. (OUCH takes no number that is lower than one before, so a skipped one could
//     never be sent again.) And each is done once, and as it was sent.
//  3. The books that ITCH describes are the ones that the matching core has.
//  4. When the faults end, every order has its answer, and both machines have all streams.
//     Or the pair may have stopped for good, as in sim_safe.cpp.
//
// A connection carries bytes in order and in pieces of any size. If one piece is lost or late,
// the connection breaks there. A gateway is also killed alone, and the bytes between it and its
// exchange take their time and are lost when the lead is.
//
// The log forgets, as fast as each run wants. A gateway saves its state on a pretend disk
// (gate_disk.hpp), is killed at any step of that, loses power or the disk or finds bad bytes
// on it, and gets from the gateway of the other machine what it lacks. The truth keeps the
// whole log. If both gateways are further behind than the log goes back, nobody can go on with the
// day. That is allowed, and counted, but only if it is so.
#include "gate_disk.hpp"
#include "nasdaq/gate.hpp"
#include "safe_world.hpp"

namespace {
constexpr u32 kEach = 40;  // Orders that must be answered, from each client.
std::atomic<u64> answers{0}, breaks{0}, gates{0}, led{0}, repaired{0}, dead_ends{0}, torn{0}, gates_in_work{0}, anew{0}, fetched{0}, went_on{0}, saved{0}, full{0}, days_lost{0}, rotten{0};
constexpr i64 kHours = 3600 * kSec;

const nasdaq::Setup& setup(bool more, bool over) {
  static const std::string text = "stock 1 AAPL\nstock 2 MSFT\naccount A a 1 AAAA\naccount B b 2 BBBB\naccount C c 3 CCCC\naccount D d 4 DDDD\n";
  static const nasdaq::Setup first = nasdaq::Setup::read(text), second = nasdaq::Setup::read(text + "stock 16383 LAST\n"), last = nasdaq::Setup::read(text + "stock 16383 LAST\nend-of-day\n");
  return over ? last : more ? second : first;
}
std::unique_ptr<soup::Messages> in_memory(const std::string& s, u16) { return std::make_unique<soup::Stream>(s); }

// A piece of a connection. The highest number is the newest connection of a client.
struct Piece {
  u32 connection;
  u32 at;  // How many bytes were before it. kClosed: there are no more.
};
constexpr u32 kClosed = ~0u;
std::string piece(u32 connection, u32 at, std::string_view m) { return std::string(bytes(Piece{connection, at})).append(m); }
// Cuts what is to be sent into pieces. `sent` counts all of the connection. While it is `rough`
// one piece in a hundred is lost, so the connection breaks there: often inside a message.
constexpr i64 kRough = 6 * kSec, kLinger = 500 * kMs;
template <class F>
void in_pieces(u64& luck, bool rough, std::string_view all, u32& sent, F f) {
  while (!all.empty()) {
    luck = mix(luck, sent);
    const size_t n = std::min<size_t>(all.size(), 1 + luck / 5 % (luck % 5 ? 700 : 20));
    if (rough && mix(luck) % 100 == 0) torn++;
    else f(sent, all.substr(0, n));
    sent += u32(n), all.remove_prefix(n);
  }
}

struct Story {
  explicit Story(Sim& s) : sim(s), edge(in_memory, kRoom) {}
  Sim& sim;
  std::vector<std::string> final;
  nasdaq::Edge edge;
  i64 ends = INT64_MAX;  // When the day does, if it does.
  std::vector<std::string> sent[5];  // Of each trader, in the order it was first sent.
  size_t logged[5]{};                // How many of those are in the log.
  struct Seen {
    u64 life = 0, records = 0;
  } seen[2];

  void happens(const std::string& data) {
    Command c;
    const std::string_view whole = std::string_view(data).substr(sizeof(Rec));
    memcpy(&c, whole.data(), sizeof c);
    const std::string_view tails = whole.substr(sizeof c);
    if (from_outside(c) && c.act >= Act::Enter) {
      const std::string text = text_of(tails).substr(sizeof(nasdaq::Stamp));
      auto& all = sent[c.trader];
      const auto i = std::find(all.begin(), all.end(), text);
      sim.check(i != all.end(), "something is in the log that no client sent");
      const size_t n = size_t(i - all.begin());
      sim.check(n <= logged[c.trader], "a message of a client was skipped, and a later one is in the log");
      logged[c.trader] = std::max(logged[c.trader], n + 1);
    }
    edge.follow(c, tails);
  }
  template <class M>
  void look() {
    for (NodeId i : {0u, 1u}) {
      auto* m = sim.node<M>(kExchange + i);
      if (!m) continue;
      auto& [life, records] = seen[i];
      if (life != sim.lives(kExchange + i)) seen[i] = {sim.lives(kExchange + i), m->venue.pair().begin()};
      sim.check(records <= final.size(), "a snapshot has records that were not released");
      for (; records < m->venue.applied(); records++) {
        auto& data = m->venue.pair().entry(records + 1).data;
        if (records == final.size()) final.push_back(data), happens(data);
        sim.check(final[records] == data, "a released record was replaced");
      }
    }
  }
  void check(const soup::Messages& truth, u64 number, std::string_view m, const char* who) {
    sim.check(number < truth.next(), std::string(who) + " was told more than is final");
    if (number < truth.next()) sim.check(truth.at(number) == m, std::string(who) + " was told something else than what is final");
  }
};

// What a gateway has beside the exchange on its machine. It is a program of its own, so it can live
// on when that one dies, and the other way round.
struct Beside {
  PretendDisk disk;
  Released log;
  struct Program {  // What a kill takes away.
    nasdaq::Tape tape;
    nasdaq::Gate gate;
    Place at;
    Program(nasdaq::Disk& d, const nasdaq::Gate::Times& t) : tape(d, 8), gate(tape.make(), kRoom, t) {}
  };
  std::unique_ptr<nasdaq::Finder> finder;  // It has one of these two.
  std::unique_ptr<Program> program;
  struct Line {
    u32 connection = 0, got = 0, sent = 0;
    bool open = false;
  } line[4];
  bool save = false;     // The other one needs a newer state.
  bool at_work = false;  // If that is still so later, it was killed in the middle.
  void kill() {
    program = nullptr, finder = nullptr, at_work = save = false;
    for (auto& l : line) l = {};
  }
};
struct Host : Machine {
  static constexpr NodeId kGate = 1'000'000;
  struct Dies {};
  Story& story;
  Beside& b;
  const NodeId me;
  u64 luck;
  NodeId link = kGate;
  std::string to_gate, to_venue;
  bool broken = true, more = false, over = false;  // The connection between the two. The gateway may not know it yet.
  i64 retry = 0, due = 0;
  u64 log_keeps = 0, saves_each = ~u64(0);
  bool rots = false;  // Now and then a byte on the gateway's disk changes.

  Host(NodeId id, pair::Config c, bool syncs, const bool& f, u64 e, Story& s, u64 l, Beside& beside) : Machine(id, c, syncs, f, e, l, beside.log), story(s), b(beside), me(id), luck(l) {
    out.forward = [this](World& w, NodeId to, std::string_view m) {
      if (to >= kGate) return to == link ? void(to_gate.append(m)) : void();
      if (to >= kExchange) w.send(to, m);  // The price lines of the exchange itself are the business of sim_safe.cpp.
    };
    if (b.at_work || roll(2)) kill_gate();
    b.finder = nullptr;  // It would look at the log with our eyes.
    if (b.program) b.program->gate.exchange_lost();
    // It looks for what the setup says now. That may be more than it was told before the exchange died.
    b.disk.dies = [this] {
      if (rough() && roll(60) == 0) throw Dies();
    };
  }
  u64 roll(u64 n) { return (luck = mix(luck, n, 0x6A7E)) % n; }
  bool rough() const { return story.sim.time() < kRough; }
  nasdaq::Gate* gate() { return b.program ? &b.program->gate : nullptr; }
  // The record that a state goes on from, as the log has it.
  Place place(u64 seq) const { return seq ? Place{1, 0, seq, crc32(story.final[seq - 1].data(), story.final[seq - 1].size())} : Place{}; }
  bool in_log(const Place& p) const { return p.seq ? p.seq >= std::max<u64>(log.begin, 1) && p.seq <= log.last() && p == place(p.seq) : !log.begin && log.last(); }
  void look_for_state(bool again) { b.program = nullptr, b.finder = std::make_unique<nasdaq::Finder>(b.disk, [this](const Place& p) { return in_log(p); }, true, again); }
  void begin_gate(const nasdaq::Beginning& from) {
    nasdaq::Gate::Times t;
    t.ping = 10 * kMs, t.give_up = 100 * kMs, t.beat = 20 * kMs, t.linger = kLinger;
    t.soup = {.heartbeat = 50 * kMs, .silence = 200 * kMs, .login = 200 * kMs};
    fetched += b.finder->fetched, went_on += from.at.seq != 0;
    b.finder = nullptr, b.program = std::make_unique<Beside::Program>(b.disk, t);
    nasdaq::put_into(b.program->tape, gate()->edge(), from), b.program->at = from.at;
    gate()->of_a_pair = true, gate()->configure(setup(more, over));
    broken = true, to_gate.clear(), to_venue.clear();
  }
  void start(World& w, std::string_view stored) override {
    Machine::start(venue_world(w), stored);
    pump(w);
  }
  // The exchange and the gateway each want to be woken. The earlier one counts.
  struct Late : World {
    World* w = nullptr;
    i64* due = nullptr;
    i64 now() override { return w->now(); }
    void send(NodeId to, std::string_view m) override { w->send(to, m); }
    void wake_at(i64 t) override { *due = t; }
    void append(std::string_view r) override { w->append(r); }
    void flush() override { w->flush(); }
    void append_part(std::string_view r) override { w->append_part(r); }
    void keep_parts(size_t n) override { w->keep_parts(n); }
    void keep(u64 n, std::string_view all) override { w->keep(n, all); }
    std::string kept(u64 n, size_t from, size_t most) override { return w->kept(n, from, most); }
    void keep_only(const std::vector<u64>& n) override { w->keep_only(n); }
  } late;
  World& venue_world(World& w) { return late.w = &w, late.due = &due, late; }
  void wake(World& w) override {
    if (w.now() >= due) Machine::wake(venue_world(w));
    pump(w);
  }
  void receive(World& w, NodeId from, std::string_view m) override {
    if (u64 magic = 0; m.size() >= sizeof magic && (memcpy(&magic, m.data(), sizeof magic), magic == nasdaq::kGiveMagic)) {
      other_gate(w, m);
    } else if (from == kRepair) {
      std::string answer;
      at_gate(w, [&] { if (gate() && gate()->answer(answer, m)) w.send(kRepair, answer); });
    } else if (from < kTrade) {
      Machine::receive(venue_world(w), from, m);
    } else {
      at_gate(w, [&] { client(w, from - kTrade, m); });
    }
    pump(w);
  }
  // Whatever the gateway does. It can be killed at any step on its disk, or find something damaged there.
  template <class F>
  void at_gate(World& w, F f) {
    b.at_work = true;
    try {
      f();
    } catch (const Dies&) {
      gates_in_work++, gate_dies(w);
    } catch (const StartAgain&) {
      anew++, gate_dies(w), look_for_state(true);
    }
    b.at_work = false;
  }
  // With it goes what its thread had not written yet.
  void kill_gate() { b.kill(), b.disk.killed(roll(2) * roll(8)); }
  void gate_dies(World& w) {
    const auto was = std::to_array(b.line);
    kill_gate();
    for (u32 i = 0; i < 4; i++)
      if (was[i].open) w.send(kTrade + i, piece(was[i].connection, kClosed, ""));
  }
  void other_gate(World& w, std::string_view m) {
    const NodeId other = kExchange + 1 - me;
    if (m.size() != sizeof(nasdaq::Question)) return at_gate(w, [&] { if (b.finder) b.finder->hear(w.now(), m); });
    nasdaq::Question q;
    memcpy(&q, m.data(), sizeof q);
    // It answers while it searches itself, too. Then it has read nothing that a newer state could be made of.
    if (b.program || b.finder) w.send(other, nasdaq::give(b.disk, q, b.program ? b.program->at.seq : 0, b.save, 300 + roll(20'000)));
  }
  void client(World& w, u32 who, std::string_view m) {
    Piece p;
    memcpy(&p, m.data(), sizeof p);
    m.remove_prefix(sizeof p);
    Beside::Line& l = b.line[who];
    if (p.connection < l.connection) return;
    const u32 id = p.connection * 4 + who;
    if (p.connection > l.connection) {
      if (l.open) gate()->client_closed(l.connection * 4 + who);
      l = {p.connection, 0, 0, false};
      if (p.at != 0 || !gate() || !gate()->open()) return w.send(kTrade + who, piece(p.connection, kClosed, ""));
      l.open = true, gate()->client_opened(id, w.now());
    }
    if (!l.open || p.at + u64(m.size()) <= l.got) return;
    if (p.at != l.got) return close(w, who);
    l.got += u32(m.size());
    gate()->client_said(id, w.now(), w.now(), m);
  }
  void close(World& w, u32 who) {
    Beside::Line& l = b.line[who];
    if (!std::exchange(l.open, false)) return;
    gate()->client_closed(l.connection * 4 + who);
    w.send(kTrade + who, piece(l.connection, kClosed, ""));
  }
  // What the two programs do when they get the processor.
  void pump(World& w) {
    if (venue.take_lost_lead()) broken = true, to_venue.clear();
    write_log(), full += !venue.take_refusal().empty();
    venue.tell_gate(out.to(venue_world(w)));
    story.look<Host>();  // Now, because it can be killed right after it has told somebody.
    follow_to(venue.applied());
    // What no start of the exchange needs goes, but for the last part of it.
    if (auto& shots = story.sim.snapshots(kExchange + me); every && shots.size() > 1)
      while (log.begin + log_keeps < shots.begin()->first) log.begin++, log.all.pop_front();
    if (!more && story.sim.time() > 2 * kSec) more = true, setup_changes();
    if (!over && story.sim.time() > story.ends) over = true, setup_changes();
    if (rough() && roll(4000) == 0) gates++, gate_dies(w);
    at_gate(w, [&] { gate_works(w); });
    w.wake_at(std::min(due, w.now() + 3 * kMs));
  }
  // Whether it has all it needs to begin by itself.
  bool can_begin() {
    if (in_log({})) return true;
    for (auto& [seq, whole] : b.disk.kept)
      if (in_log(*nasdaq::place_of(whole)) && nasdaq::good_state(whole)) return true;
    return false;
  }
  void setup_changes() {
    if (gate()) gate()->configure(setup(more, over));
  }
  void gate_works(World& w) {
    const i64 now = w.now();
    if (!b.program) {
      if (!b.finder) look_for_state(false);
      if (const auto from = b.finder->find(now)) {
        begin_gate(*from);
      } else {
        if (const auto q = b.finder->ask(now)) w.send(kExchange + 1 - me, bytes(*q));
        return;
      }
    }
    if (rots && rough() && roll(300) == 0) {
      std::string& x = b.disk.kept.empty() || roll(3) ? b.disk.messages : b.disk.kept.rbegin()->second;
      if (!x.empty()) x[roll(x.size())] ^= char(1 + roll(255)), rotten++;
    }
    nasdaq::Gate& g = *gate();
    Place& at = b.program->at;
    // The log can be another one since it last looked. Or it has lost what comes next.
    if (at.seq ? !in_log(at) : log.begin) throw StartAgain{};
    // The gateway reads the log, not always to its end.
    for (u64 n = roll(3) ? ~u64(0) : roll(4); n && at.seq < log.last() && at.seq < venue.applied(); n--) {
      if (at.seq && at.seq % saves_each == 0) keep_state();
      const std::string& whole = log.whole(at.seq + 1);
      Command c;
      memcpy(&c, whole.data(), sizeof c);
      g.follow(c, std::string_view(whole).substr(sizeof c)), at = place(at.seq + 1);
    }
    if (at.seq == venue.applied()) g.at_end(now);
    if (b.save && at.seq) keep_state();
    // Their connection.
    if (broken && g.connected() && roll(3) == 0) g.exchange_lost();  // It hears of it a little later.
    if (!g.connected()) {
      if (!broken) broken = true, to_venue.clear();
      if (now >= retry) retry = now + 10 * kMs, link++, broken = false, to_gate.clear(), to_venue.clear(), g.exchange_opened(now, now);
    }
    std::string& leaves = g.to_exchange();
    const size_t part = roll(3) ? leaves.size() : roll(leaves.size() + 1);
    if (!broken) to_venue += leaves.substr(0, part);
    leaves.erase(0, part);
    while (!broken && to_venue.size() >= sizeof(Command)) {
      Command c;
      memcpy(&c, to_venue.data(), sizeof c);
      const size_t size = whole_size(c);
      if (to_venue.size() < size) break;
      const std::string m = to_venue.substr(0, size);
      to_venue.erase(0, size);
      venue.receive(out.to(venue_world(w)), link, m);
      if (!venue.keeps(link, c)) broken = true, to_venue.clear();  // As the program does. The answer can still be read.
      if (venue.take_lost_lead()) broken = true, to_venue.clear();
    }
    if (!to_gate.empty() && roll(3)) g.exchange_said(now, std::exchange(to_gate, {}));
    g.tick(now, now, [](i64 wall) { return wall - 10 * kHours; });
    g.publish(now, [&](std::string_view p) {
      if (!rough() || roll(8)) w.send(kLineA, p);  // One in 64 is lost on both.
      if (!rough() || roll(8)) w.send(kLineB, p);
    });
    for (u32 i = 0; i < 4; i++) {
      Beside::Line& l = b.line[i];
      soup::Server* c = l.open ? g.client(l.connection * 4 + i) : nullptr;
      if (!c) continue;
      const std::string all(c->output());
      in_pieces(luck, rough(), all, l.sent, [&](u32 from, std::string_view m) { w.send(kTrade + i, piece(l.connection, from, m)); });
      c->sent(now, all.size());
      if (c->should_close()) close(w, i);
    }
  }
  void keep_state() {
    b.save = false, saved++;
    b.disk.keep(b.program->at.seq, nasdaq::pack(b.program->at, b.program->tape, gate()->edge()));
  }
};

struct Customer : Node {
  Customer(Story& s, u32 w, u64 l, bool r) : story(s), who(w), luck(l), repeats(r), soup(std::string(1, char('A' + w)), std::string(1, char('a' + w)), {.heartbeat = 50 * kMs, .silence = 200 * kMs, .login = 200 * kMs}) {}
  Story& story;
  const u32 who;
  u64 luck;
  const bool repeats;  // Now and then it sends all again that it ever sent, and not only what has no answer.
  soup::Client soup;
  u32 connection = 0, got = 0, sent = 0, ref = 0, orders = 0;
  i64 again = 0;
  bool was_in = false, open = false, ended = false;
  std::deque<std::pair<u32, std::string>> waiting;  // UserRefNum and message, of what has no answer.
  std::vector<u32> mine;                            // What was entered or replaced.
  std::set<u32> answered;
  std::set<u32> entered;  // Those that must have one.

  u64 roll(u64 n) { return (luck = mix(luck, n, 0xC1)) % n; }
  NodeId machine() const { return kExchange + connection % 2; }
  void start(World& w, std::string_view) override { w.wake_at(w.now()); }
  void leave(World& w) {
    if (!open) return;
    open = false, breaks++;
    soup.lost(), again = w.now() + i64(roll(30 * kMs));
  }
  void wake(World& w) override {
    if (ended) return;
    if (!open && w.now() >= again) open = true, connection++, got = sent = 0, was_in = false, soup.connected(w.now());
    soup.tick(w.now());
    flush(w);
    w.wake_at(w.now() + 10 * kMs);
  }
  void flush(World& w) {
    if (!open) return;
    if (soup.logged_in() && !std::exchange(was_in, true)) {
      if (repeats && roll(4) == 0)
        for (auto& m : story.sent[who + 1]) soup.send(m);
      else
        for (auto& [n, m] : waiting) soup.send(m);
    }
    const std::string all(soup.output());
    in_pieces(luck, story.sim.time() < kRough, all, sent, [&](u32 at, std::string_view m) { w.send(machine(), piece(connection, at, m)); });
    soup.sent(w.now(), all.size());
    if (soup.why() != soup::Closed::No) {
      story.sim.check(soup.why() != soup::Closed::OtherStart, "a client came to a stream that is shorter than what it knows");
      story.sim.check(soup.why() != soup::Closed::BadPacket, "a client got bytes that make no sense");
      ended = soup.why() == soup::Closed::SessionOver || soup.reject() == soup::Reject::SessionNotAvailable;
      story.sim.check(!ended || story.edge.over(), "the session ended before the day");
      story.sim.check(ended || soup.reject() == soup::Reject::None, "a client was refused");
      leave(w);
    }
  }
  void receive(World& w, NodeId from, std::string_view m) override {
    if (from == kPacer) return go(w);
    Piece p;
    memcpy(&p, m.data(), sizeof p);
    m.remove_prefix(sizeof p);
    if (!open || p.connection != connection) return;
    if (p.at == kClosed) return leave(w);
    if (p.at + u64(m.size()) <= got) return;
    if (p.at != got) return leave(w);
    got += u32(m.size());
    soup.receive(w.now(), m, [&](u64 number, std::string_view x) { hear(number, x); });
    flush(w);
  }
  void hear(u64 number, std::string_view x) {
    answers++;
    auto* a = story.edge.find(u16(who + 1));
    story.sim.check(a, "a client was let in before its account is final");
    if (!a) return;
    story.check(*a->stream, number, x, "a client");
    story.sim.check(a->stream->name() == soup.session() || soup.session().empty(), "a client is in a session that is not final");
    ouch::Outbound m;
    story.sim.check(ouch::read(x, m) == ouch::Read::Ok, "an answer that can not be read");
    // An answer to one is news about all that were sent before it.
    const u32 n = std::visit([](const auto& y) -> u32 {
      using Y = std::decay_t<decltype(y)>;
      if constexpr (std::is_same_v<Y, ouch::Accepted> || std::is_same_v<Y, ouch::Rejected> || std::is_same_v<Y, ouch::Replaced> || std::is_same_v<Y, ouch::MassCancelResponse>) return y.user_ref_num;
      else return 0;
    }, m);
    if (!n) return;
    story.sim.check(answered.insert(n).second, "one request has two answers");
    const auto i = std::find_if(waiting.begin(), waiting.end(), [&](auto& y) { return y.first == n; });
    story.sim.check(i != waiting.end(), "an answer to something that was not asked, or not in this order");
    if (i != waiting.end()) waiting.erase(waiting.begin(), i + 1);
  }
  void put(World& w, u32 n, const ouch::Inbound& m) {
    std::string text;
    ouch::write(text, m);
    waiting.emplace_back(n, text);
    auto& all = story.sent[who + 1];
    if (std::find(all.begin(), all.end(), text) == all.end()) all.push_back(text);
    if (was_in) soup.send(text);
    flush(w);
  }
  void go(World& w) {
    if (ended || orders >= kEach || waiting.size() > 10) return;
    // A new order has an answer in any case, and that is news about all before it. So the last one is
    // one, and one of many that wait: a cancel or replace of an order that is gone is never answered.
    const u64 what = orders + 1 == kEach || waiting.size() > 6 ? 0 : roll(10);
    static constexpr const char* kName[]{"AAPL", "MSFT", "LAST"};
    const u64 price = 1'000'000 + 100 * roll(12);
    if (what < 6 || mine.empty()) {
      ref += 1 + u32(roll(5) ? 0 : roll(20)), orders++;
      ouch::EnterOrder o{ref, "BST"[roll(3)] == 'B' ? ouch::Side::Buy : roll(2) ? ouch::Side::Sell : ouch::Side::SellShort, 1 + u32(roll(50)), kName[roll(3)], price, roll(4) ? ouch::TimeInForce::Day : ouch::TimeInForce::Ioc,
                         roll(5) ? ouch::Display::Visible : ouch::Display::Attributable, ouch::Capacity::Agency, ouch::YesNo::No, ouch::CrossType::Continuous, "", {}};
      mine.push_back(ref), entered.insert(ref);
      return put(w, ref, o);
    }
    const u32 old = mine[mine.size() - 1 - roll(std::min<size_t>(mine.size(), 6))];
    if (what < 8) {
      ref++, mine.push_back(ref);
      return put(w, ref, ouch::ReplaceOrder{old, ref, 1 + u32(roll(80)), price, ouch::TimeInForce::Day, ouch::Display::Visible, ouch::YesNo::No, "", {}});
    }
    if (roll(8)) return put(w, 0, ouch::CancelOrder{old, u32(roll(30)), {}});
    ref++, entered.insert(ref);
    put(w, ref, ouch::MassCancelRequest{ref, "", kName[roll(2)], {}});
  }
};

// The books from ITCH alone.
struct Listener : Node, mold::Receiver {
  explicit Listener(Story& s) : mold::Receiver(2 * kMs, 10 * kMs), story(s) {}
  Story& story;
  struct Shown {
    std::string stock;
    char side;
    u32 price, shares;
    auto all() const { return std::tie(stock, side, price, shares); }
    bool operator<(const Shown& o) const { return all() < o.all(); }
    bool operator==(const Shown& o) const { return all() == o.all(); }
  };
  std::map<u64, Shown> orders;
  void start(World& w, std::string_view) override { w.wake_at(w.now()); }
  void wake(World& w) override {
    if (const std::string q = ask(w.now()); !q.empty()) repaired++, w.send(kRepair, q);
    w.wake_at(w.now() + kMs);
  }
  void receive(World& w, NodeId, std::string_view m) override {
    const Got got = mold::Receiver::receive(m, w.now());
    story.sim.check(got != Got::Damaged && got != Got::OtherSession && got != Got::AfterEnd, "the listener got a packet that does not belong to the session");
  }
  void on_message(u64 number, std::string_view m) override {
    story.check(story.edge.prices(), number, m, "the listener");
    auto take = [&](auto& x) { memcpy(&x, m.data(), sizeof x); };
    auto less = [&](u64 id, u64 n) {
      const auto i = orders.find(id);
      story.sim.check(i != orders.end() && n && n <= i->second.shares, "an order has fewer shares than it loses");
      if (i != orders.end() && !(i->second.shares -= u32(n))) orders.erase(i);
    };
    switch (m[0]) {
      case 'A': case 'F': {
        itch::AddOrder x;
        take(x);
        story.sim.check(orders.try_emplace(x.order, Shown{std::string(x.stock.text()), x.side, u32(x.price), u32(x.shares)}).second, "an order comes twice");
        break;
      }
      case 'E': { itch::Executed x; take(x), less(x.order, x.shares); break; }
      case 'X': { itch::Cancelled x; take(x), less(x.order, x.shares); break; }
      case 'D': { itch::Deleted x; take(x), story.sim.check(orders.erase(x.order), "an order goes that is not there"); break; }
      case 'U': {
        itch::Replaced x;
        take(x);
        auto old = orders.extract(x.order);
        story.sim.check(bool(old), "an order is replaced that is not there");
        if (old) old.key() = x.new_order, old.mapped().shares = u32(x.shares), old.mapped().price = u32(x.price), orders.insert(std::move(old));
        break;
      }
      default: break;
    }
    if (number + 1 == story.edge.prices().next()) compare();
  }
  void compare() {
    std::vector<Shown> shown, there;
    for (auto& [id, o] : orders) shown.push_back(o);
    for (u16 stock : {u16(1), u16(2), u16(kStocks - 1)})
      story.edge.book().each_order(stock, [&](u8 side, u32 price, u16, u64, u32 open, u32) { there.push_back({story.edge.name_of(stock), "BS"[side], price, open}); });
    std::sort(shown.begin(), shown.end()), std::sort(there.begin(), there.end());
    story.sim.check(shown == there, "the books from ITCH are not those of the core");
  }
};

struct Setting {
  int blank_in_10 = 0;
  bool memory = false, repeats = false, forgets = true, full = false, rots = false;
  i64 ends = 0;  // The day does, at this time or up to a second later.
  std::vector<Fault> (*aim)(u64) = nullptr;
  int most = 16;
};
Scenario scenario(std::string name, const Setting set) {
  Scenario s{std::move(name), kNodes, {}, {}, set.aim};
  s.plan.active = 4 * kSec, s.plan.calm = 4 * kSec, s.plan.longest = kSec, s.plan.most = set.most, s.plan.mortal = 0b111 << kExchange;
  s.body = [set, end = s.plan.active + s.plan.calm](Sim& sim) {
    Story story(sim);
    if (set.ends) story.ends = set.ends + i64(mix(sim.seed(), 0xE2D) % kSec);
    u64 disks = 0;
    const bool lied = false;  // No disk breaks its word here.
    bool restarted[kNodes]{};
    Beside beside[2];
    sim.before_loss = [&](NodeId id) {
      restarted[id] = true;
      if (id != kExchange && id != kExchange + 1) return;
      Beside& b = beside[id - kExchange];
      b.kill();
      auto luck = [n = mix(sim.seed(), id, sim.lives(id))]() mutable { return n = mix(n); };
      b.disk.lose_power(luck);
      // The end of the log is not on the disk yet. But it is at least up to the newest snapshot.
      const auto& shots = sim.snapshots(id);
      for (u64 n = luck() % 40, sure = shots.empty() ? 0 : shots.rbegin()->first; n && b.log.last() > std::max(sure, b.log.begin); n--) b.log.all.pop_back();
    };
    // The machines have a checksum on their own lines. The rest has only that of TCP or UDP, and we rely on it: see sim_lines.hpp.
    size_t sent = 0;
    auto among_us = [](NodeId from, NodeId to) { return from >= kExchange && from <= kExchange + 2 && to >= kExchange && to <= kExchange + 2; };
    sim.pack = [&](NodeId from, NodeId to, std::string_view m) {
      auto out = among_us(from, to) ? framed(m) : guarded(m);
      return sent = out.size(), out;
    };
    sim.unpack = [&](NodeId from, NodeId to, std::string& m) { return among_us(from, to) ? unframed(sim, m, sent) : unguarded(m); };
    bool blank[2]{};
    auto roll_disk = [&](NodeId i) { return mix(sim.seed(), 0xB1B + i, sim.lives(kExchange + i)) % 2; };
    auto mend = [&](NodeId i, std::string_view stored) -> size_t {
      if (i < 2) blank[i] = false;
      if (i < 2 && int(mix(sim.seed(), 0xB1A + i, sim.lives(kExchange + i)) % 10) < set.blank_in_10 && sim.lives(kExchange + i)) return blank[i] = true, disks++, 0;
      if (i < 2 && set.memory && std::exchange(restarted[kExchange + i], false)) return disks++, 0;
      return pair::whole(stored);
    };
    sim.add("pacer", [] { return std::make_unique<Pacer>(); });
    for (auto relay : {"line A", "line B", "requests"}) sim.add(relay, [] { return std::make_unique<Relay>(); });
    for (NodeId i : {0u, 1u})
      sim.add("machine " + std::to_string(i), [&, i] {
        pair::Config c;
        Beside& b = beside[i];
        auto some = [&](u64 which, u64 most) { return mix(sim.seed(), 0xF0, which) % most; };
        if (sim.lives(kExchange + i) && sim.disk(kExchange + i).empty()) {
          c.blank = ++disks, b.log = {};
          if (blank[i] || roll_disk(i)) b.kill(), b.disk = {};  // Without syncs the journal is not used, but what the gateway keeps is good.
        }
        if (set.forgets) c.keep_bytes = some(1, 2) * some(2, 8000), c.part_bytes = 1000 + some(3, 6000), c.piece = 1500 + some(4, 20'000);
        if (set.full) c.max_bytes = 9500 + some(1, 4000), c.part_bytes = 1000 + some(3, 1500);  // There is room for a few snapshots' worth of orders.
        auto h = std::make_unique<Host>(i, c, !set.memory, lied, set.forgets ? 8 + some(5, set.full ? 5 : 30) : 0, story, mix(sim.seed(), 0x605 + i, sim.lives(kExchange + i)), b);
        h->log_keeps = some(6, 120), h->saves_each = 5 + some(7, 40);
        if (set.rots && !i) h->rots = true;
        if (set.forgets) h->released = [&] { story.look<Host>(); };
        return h;
      }, [&, i](std::string_view stored) { return mend(i, stored); });
    sim.add("witness", [&] { return std::make_unique<Witness>(lied); }, [&](std::string_view stored) { return mend(2, stored); });
    sim.add("listener", [&] { return std::make_unique<Listener>(story); });
    for (u32 i = 0; i < 4; i++) sim.add("client " + std::string(1, char('A' + i)), [&, i] { return std::make_unique<Customer>(story, i, mix(sim.seed(), 0xC05 + i), set.repeats); });
    std::set<i64> leads;
    while (sim.step(end)) {
      story.look<Host>();
      for (NodeId i : {0u, 1u})
        if (auto* h = sim.node<Host>(kExchange + i); h && h->venue.speaks() && leads.insert(h->venue.mine()).second) led++;
    }
    if (!sim.failure().empty()) return;
    bool lost_one = disks;
    for (NodeId i = 0; i < 3; i++) lost_one |= !sim.node(kExchange + i);
    if (lost_one && !can_go_on(sim)) return void(dead_ends++);
    // If both gateways were away for too long, nobody has the first messages of the day any more, and both stay closed.
    // The same if a bad place on one disk is what the other one needs.
    int run = 0, could = 0;
    for (NodeId i : {0u, 1u})
      if (auto* h = sim.node<Host>(kExchange + i)) run += bool(h->b.program), could += h->can_begin();
    sim.check(run || !could || set.rots, "it healed but no gateway runs, and one could");
    if (run < (set.rots ? 2 : 1)) return void(days_lost++);
    for (u32 i = 0; i < 4; i++) {
      auto* c = sim.node<Customer>(kTrade + i);
      // At the end of the session it is too late for what was sent last. All before that has its answer.
      if (set.ends) {
        sim.check(c->ended && !(set.ends > 5 * kSec && !(c->orders == kEach && c->waiting.empty())), "the session does not end, or without an answer");
        sim.check(set.ends < 5 * kSec || c->soup.next() == story.edge.find(u16(i + 1))->stream->next(), "the session ended before a client had heard everything");
        continue;
      }
      sim.check(c->orders == kEach && c->waiting.empty(), "it healed but a client is still waiting");
      sim.check(std::includes(c->answered.begin(), c->answered.end(), c->entered.begin(), c->entered.end()), "an order never got an answer");
      sim.check(c->soup.next() == story.edge.find(u16(i + 1))->stream->next(), "it healed but a client has not heard everything");
    }
    auto* l = sim.node<Listener>(kWatch);
    sim.check(l->next() == story.edge.prices().next(), "it healed but the listener has not heard everything");
    l->compare();
    std::vector<std::string> states;
    for (NodeId i : {0u, 1u})
      if (auto* h = sim.node<Host>(kExchange + i)) {
        if (h->rots) continue;  // Its disk may have a bad place that nobody has asked for yet.
        sim.check(bool(h->b.program), "it healed but a gateway does not run");
        if (!h->b.program) continue;
        auto same = [&](const soup::Messages& a, const soup::Messages& b) {
          sim.check(a.over() ? a.next() <= b.next() : a.next() == b.next(), "it healed but a machine lacks messages");
          sim.check(a.over() == bool(set.ends), "the session ends when the day does");
          for (u64 n = 1; n < std::min(a.next(), b.next()); n++) sim.check(a.at(n) == b.at(n), "the two machines have different messages");
        };
        auto& edge = h->gate()->edge();
        const Place& at = h->b.program->at;
        states.push_back(at.seq == story.final.size() ? nasdaq::pack(at, h->b.program->tape, edge) : "");
        sim.check(!states.back().empty() && states.back() == states.front(), "the two gateways would save something different");
        same(edge.prices(), story.edge.prices());
        for (auto& [trader, a] : story.edge.accounts()) same(*edge.find(trader)->stream, *a.stream);
      }
  };
  return s;
}
i64 some(u64 seed, u64 which, i64 most) { return i64(mix(seed, 0xA2, which) % u64(most)); }
// Machine 0 takes orders that nobody else has. Machine 1 wins and has them dropped, but no
// client reaches it. Then it dies and machine 0 leads again, while the clients never noticed.
std::vector<Fault> dropped_and_back(u64 seed) {
  i64 t = kSec + some(seed, 1, 500 * kMs), level = t + 280 * kMs + some(seed, 2, 60 * kMs), dies = level + 60 * kMs + some(seed, 3, 40 * kMs), end = dies + 800 * kMs;
  std::vector<Fault> f{{Split, 4, 5, t, level, 0, 1}, {Split, 4, 6, t, level, 0, 1}, {Kill, 5, 0, dies, end, 0, 1, false, 0}};
  for (NodeId client : {8u, 9u, 10u, 11u}) f.push_back({Split, 5, client, t, end, 0, 1});
  return f;
}
// Machine 0 leads and is cut off from the others, but not from the outside.
std::vector<Fault> old_leader(u64 seed) {
  i64 t = kSec + some(seed, 1, kSec), end = t + kSec;
  return {{Split, 4, 5, t, end, 0, 1}, {Split, 4, 6, t, end, 0, 1}, {Delay, 6, 4, t - 150 * kMs, t, 450 * kMs, mix(seed, 5)}, {Kill, 5, 0, end + 300 * kMs, end + kSec, 0, mix(seed, 4)}};
}
}  // namespace

int main(int n, char** a) {
  name_seed_on_crash();
  setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  Options o(n, a);
  int failed = 0;
  for (auto& s : {scenario("nasdaq, no more than torn connections and lost packets", {.most = 0}), scenario("nasdaq, orders are dropped and the lead comes back", {.aim = dropped_and_back}), scenario("nasdaq, an old leader goes on talking", {.aim = old_leader}),
                  scenario("nasdaq", {}), scenario("nasdaq, any restart may bring a blank disk", {.blank_in_10 = 3}), scenario("nasdaq, stored in memory only", {.memory = true}),
                  scenario("nasdaq, everything is sent again and again", {.repeats = true}), scenario("nasdaq, the day ends in the middle of the trouble", {.ends = 3 * kSec}), scenario("nasdaq, the day ends when it is quiet again", {.ends = 5500 * kMs}),
                  scenario("nasdaq, nothing is ever forgotten", {.forgets = false}), scenario("nasdaq, the log is full now and then", {.full = true}), scenario("nasdaq, the disk of a gateway goes bad", {.rots = true})}) {
    failed += explore(s, o);
    auto say = [](std::initializer_list<std::pair<const char*, std::atomic<u64>*>> all) {
      const char* before = "  ";
      for (auto& [what, count] : all) printf("%s%llu %s", std::exchange(before, ", "), (unsigned long long)count->exchange(0), what);
      printf("\n");
    };
    say({{"answers", &answers}, {"connections ended", &breaks}, {"of them torn", &torn}, {"times a machine began to lead", &led}, {"packets asked for", &repaired}, {"times the log was full", &full}, {"times stopped for good", &dead_ends}});
    say({{"gateways killed alone", &gates}, {"in the middle of saving", &gates_in_work}, {"times one saved its state", &saved}, {"times one went on from there", &went_on}, {"began anew", &anew}, {"blocks came from the other one", &fetched}, {"bad places on a disk", &rotten}, {"times the day was lost", &days_lost}});
    printf("\n");
  }
  return failed;
}
