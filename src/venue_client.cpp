// A test client for the exchange. It exists to check and to time it. It is not a
// trading strategy, and nothing it does is meant to make money.
//
//   --role watch   follow prices, and write down every change with --record. With
//                  --seen it writes what the judge of a market day reads: also when it
//                  calls its prices good, and the whole books it began with
//   --role move    keep changing the best price, --rate times a second
//   --role react   when the best bid rises, send one order to sell 1 at that
//                  price, and time the whole loop
//   --role load    send --count random orders as fast as the exchange answers, or
//                  --most a second. With --hold every second one cancels the order that came
//                  that many before it. So never more than half as many wait, however long it runs
//
// move and react work in one --stock. load spreads its orders over stocks 1 to --stocks.
//
// The exchange keeps only the newest reports of each trader. If some are gone before we
// heard them we stop, or with --lost-reports go-on cancel all our orders and begin again.
//
// If the exchange runs on two machines, --port and --repair-port name both: 7101,7111
//
// With --told yes it reads lines like "lose 200 0" from its input: from now on throw away 200
// in 1000 packets of line A and none of line B. It answers how many it has thrown away on
// each so far. It ends when that input does.
#include "feed.hpp"
#include "venue_net.hpp"
using namespace flux;

namespace {
size_t report_size(const char* p, size_t have) {
  if (have < sizeof(Report)) return 0;
  Report r;
  memcpy(&r, p, sizeof r);
  if (r.magic != kReportMagic) throw std::invalid_argument("not a report");
  return sizeof r;
}
struct Random {
  u64 s;
  u64 next() {
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return s;
  }
  u64 below(u64 n) { return (next() >> 11) % n; }
};

std::vector<int> numbers(const std::string& text) {
  std::vector<int> all;
  for (size_t at = 0; at <= text.size(); at = std::min(text.find(',', at), text.size()) + 1) all.push_back(std::stoi(text.substr(at)));
  return all;
}
// A connection that is remade when it breaks.
struct Link {
  int port = 0;
  std::unique_ptr<Pipe> pipe;
  i64 retry = 0;
  int fd() const { return pipe ? pipe->fd() : -1; }
  void put(std::string_view m) {
    if (pipe) pipe->put(m);  // Not connected: lost, and the Node will ask again.
  }
  bool down() const { return !pipe && now_ns() >= retry; }  // And it is time to try again.
  bool connect_now() {
    retry = now_ns() + 10'000'000;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    auto to = local(port);
    if (::connect(s, reinterpret_cast<sockaddr*>(&to), sizeof to)) return close(s), false;
    pipe = std::make_unique<Pipe>(s);
    return true;
  }
  template <class F>
  void run(Framing framing, F&& on_message) {
    if (pipe && !(pipe->read(framing, [] { return true; }, on_message) && pipe->flush())) pipe.reset();
  }
};
struct Clock : World {
  i64 alarm = 0;
  i64 now() override { return now_ns(); }
  void wake_at(i64 t) override { alarm = t; }
  void append(std::string_view) override {}
  void flush() override {}
};
// Orders go to one machine at a time. The trader says which.
struct OrderWorld : Clock {
  std::vector<int> ports;
  Link link;
  explicit OrderWorld(std::vector<int> p) : ports(std::move(p)) {}
  void send(NodeId to, std::string_view m) override {
    turn_to(to);
    link.put(m);
  }
  void turn_to(NodeId machine) {
    const int port = ports[machine - kExchange];
    if (port != link.port) link.pipe.reset(), link.port = port;
  }
  void run(TraderNode& t) {
    if (now() >= alarm) t.wake(*this);
    turn_to(t.machine());
    if (link.down()) link.connect_now() ? t.login(*this) : t.cut_off();
    const bool there = link.pipe != nullptr;
    link.run(report_size, [&](std::string_view m) { t.receive(*this, t.machine(), m); });
    if (there && !link.pipe) t.cut_off();
  }
  void flush_now() {
    if (link.pipe) link.pipe->flush();
  }
};
// Questions about prices go to every machine. Only the one that leads answers.
struct RepairWorld : Clock {
  std::vector<Link> links;
  explicit RepairWorld(const std::vector<int>& ports) : links(ports.size()) {
    for (size_t i = 0; i < ports.size(); i++) links[i].port = ports[i];
  }
  void send(NodeId, std::string_view m) override {
    for (auto& l : links) l.put(m);
  }
  void run(Node& node) {
    if (now() >= alarm) node.wake(*this);
    for (auto& l : links) {
      if (l.down()) l.connect_now();
      l.run(packet_size, [&](std::string_view m) { node.receive(*this, kRepair, m); });
    }
  }
};

struct Trader : TraderNode {
  std::function<void(const Report&)> heard;
  bool go_on = false;    // Without reports that are gone.
  bool missed = false;   // We did. So some orders may be open that we never heard of.
  u64 maybe = ~u64(0);   // Commands up to this one may be such orders.
  bool begun = false;    // None is left.
  using TraderNode::TraderNode;
  bool go_on_without(u64 first, u64 last) override {
    if (go_on) fprintf(stderr, "venue_client: going on without reports %llu to %llu\n", (unsigned long long)first, (unsigned long long)last);
    return missed = go_on;
  }
  // Without some reports we can not name all our orders. So before anything else we
  // cancel every one: try each number that one can have, newest first, until none is open.
  // Nor do we know their stocks. Whatever we name, a wrong one is told the right one.
  void begin(World& w, u64 window) {
    if (begun || !ready()) return;
    if (!missed) return void(begun = true);
    if (maybe > last()) maybe = last(), fprintf(stderr, "venue_client: canceling %u orders from before\n", open());
    for (; maybe && open() && waiting() < window; maybe--) cancel(w, 1, maybe);
    begun = !(maybe && open()) && !waiting();
  }
  void cancel(World& w, u16 stock, u64 order) {
    Command c{};
    c.act = Act::Cancel, c.stock = stock, c.target = order;
    submit(w, c);
  }
  void on_report(World& w, const Report& r) override {
    if (missed && !begun && ready() && r.why == Why::OtherStock) cancel(w, r.stock, r.order);
    if (heard) heard(r);
  }
};
// One row for the judge. src/day/judge.cpp has the same layout, written down a second time.
struct Seen {
  enum Did : u8 { Change = 1, Good, NotGood, Picture, PictureLevel };
  i64 when;
  u64 number;
  i64 t;
  u64 qty;
  u32 price, orders;
  u16 stock;
  Did did;
  u8 kind, side, last;
  u16 zero;
};
static_assert(sizeof(Seen) == 48 && std::has_unique_object_representations_v<Seen>);

struct Feed : FeedNode {
  FILE* record = nullptr;
  std::unique_ptr<File> seen;
  std::string rows;  // Not written yet. Always whole ones, because somebody may be reading along.
  bool said_good = false;
  i64 looked = 0, saved = 0;
  // A snapshot comes in parts, each from another moment. So its book is noted only when all changes
  // up to the newest part are in it. Those changes are in the picture then, and have no row of their own.
  // If the snapshot is given up half way, the parts of the next one count.
  bool joining = false, whole = true;
  u64 used = 0;  // The last change that the notes have.
  i64 risen = 0;  // When the exchange took the command that raised the best bid.
  i64 last_t = 0;
  u16 stock = 1;
  u32 bid = 0;
  std::function<void(u32, i64)> rose;
  void note(Seen s) {
    s.when = looked;
    if (seen) rows.append(bytes(s));
  }
  void save() {
    for (size_t at = 0; at < rows.size();) {
      const ssize_t n = write(seen->fd, rows.data() + at, rows.size() - at);
      if (n < 0 && errno != EINTR) fail("write seen");
      at += size_t(std::max<ssize_t>(n, 0));
    }
    rows.clear(), saved = looked;
  }
  // Before anything else is read. If this program itself stood still, it called nothing good
  // meanwhile, and the last moment at which it did was when it looked last.
  void look(i64 now) {
    if (said_good && now - looked > 20'000'000) note({0, used, 0, 0, 0, 0, 0, Seen::NotGood, 0, 0, 0, 0}), said_good = false;
    looked = now;
  }
  void note_good() {
    if (good() != said_good) said_good = good(), note({0, used, 0, 0, 0, 0, 0, said_good ? Seen::Good : Seen::NotGood, 0, 0, 0, 0});
    if (seen && looked - saved > 50'000'000) save();
  }
  void receive(World& w, NodeId from, std::string_view m) override {
    look(now_ns());
    FeedNode::receive(w, from, m);
    if (joining && whole && of_one_moment()) note_picture();
    note_good();
  }
  void note_picture() {
    std::vector<Seen> levels;
    if (seen) each_level([&](u16 of, u8 side, u32 price, u64 qty, u32 orders) { levels.push_back({0, next() - 1, 0, qty, price, orders, of, Seen::PictureLevel, 0, side, 0, 0}); });
    joining = false, used = next() - 1;
    note({0, used, 0, 0, 0, u32(levels.size()), 0, Seen::Picture, 0, 0, 0, 0});
    for (auto& l : levels) note(l);
  }
  void on_change(World&, u64 n, const Md& m) override {
    last_t = m.t, whole = m.last;
    if (!joining) used = n, note({0, n, m.t, m.qty, m.price, m.orders, m.stock, Seen::Change, u8(m.kind), m.side, m.last, 0});
    if (record) fwrite(&n, sizeof n, 1, record), fwrite(&m, sizeof m, 1, record);
  }
  void on_snapshot(World&, u64 n) override {
    Md mark{};
    mark.side = 255;  // Not a change: says which number the snapshot included.
    if (record) fwrite(&n, sizeof n, 1, record), fwrite(&mark, sizeof mark, 1, record);
    joining = whole = true;
  }
  void on_book(World&) override {
    u32 now = best(stock, 0);
    if (now > bid && rose) rose(now, last_t);
    bid = now;
  }
};
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"role", "watch"}, {"port", "7101"}, {"repair-port", "7102"}, {"feed-port-a", "7103"}, {"feed-port-b", "7104"}, {"trader", "1"}, {"rate", "1000"},
                         {"count", "0"}, {"most", "0"}, {"hold", "0"}, {"window", "256"}, {"seed", "1"}, {"record", ""}, {"lose-a", "0"}, {"lose-b", "0"}, {"lose-both", "0"}, {"spin", "0"}, {"until", "0"}, {"lost-reports", "stop"},
                         {"stock", "1"}, {"stocks", "1"}, {"seen", ""}, {"told", "no"}});
  stop_on_signals();
  const std::string role = args.str("role");
  const bool watch = role == "watch", move = role == "move", react = role == "react", load = role == "load";
  if (!watch && !move && !react && !load) throw std::runtime_error("no such role");
  const u64 count = u64(args.num("count")), most = u64(args.num("most")), hold = u64(args.num("hold")) & ~u64(1), window = u64(args.num("window")), last = u64(args.num("until"));
  std::array<u64, 2> lose{u64(args.num("lose-a")), u64(args.num("lose-b"))};  // Packets thrown away, in 1000.
  const u64 lose_both = u64(args.num("lose-both"));
  const bool spin = args.num("spin");
  const u16 stock = u16(args.num("stock"));
  const u64 stocks = u64(args.num("stocks"));
  if (!stock || stock >= kStocks || !stocks || stocks >= kStocks) throw std::runtime_error("stocks go from 1 to " + std::to_string(kStocks - 1));
  // load: the stocks of its newest commands, each at its number modulo the size. An order that
  // was replaced has another number and the same stock.
  std::vector<u16> stock_of(std::bit_ceil(hold + 64));
  Random rnd{u64(args.num("seed")) * 2654435769 + 1};
  // Loses the same packet on both lines, by choosing from what is in it.
  auto lost_on_both = [&](const char* p, size_t size) {
    Packet h;
    if (!lose_both || size < sizeof h) return false;
    memcpy(&h, p, sizeof h);
    return h.kind == Pack::Data && (h.crc ^ u64(args.num("seed"))) * 0x9E3779B97F4A7C15u % 1000 < lose_both;
  };

  OrderWorld orders(numbers(args.str("port")));
  Trader trader(u16(args.num("trader")), u32(orders.ports.size()));
  const std::string lost = args.str("lost-reports");
  if (lost != "stop" && lost != "go-on") throw std::runtime_error("--lost-reports is stop or go-on");
  trader.go_on = lost == "go-on";
  Feed feed;
  feed.stock = stock;
  RepairWorld repair(numbers(args.str("repair-port")));
  std::array<int, 2> line{-1, -1};
  if (watch || react) line = {multicast_receiver(0, int(args.num("feed-port-a"))), multicast_receiver(1, int(args.num("feed-port-b")))};
  if (!args.str("record").empty() && !(feed.record = fopen(args.str("record").c_str(), "wb"))) fail("write record");
  if (!args.str("seen").empty()) feed.seen = std::make_unique<File>(args.str("seen"), O_WRONLY | O_CREAT | O_TRUNC);
  const bool told = args.yes("told");
  if (told) fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);

  // react: price change at the exchange -> our order at the exchange -> our report here.
  Histogram decide, order, loop, whole;
  struct Asked {
    u64 id;
    i64 cause, sent;
  } asked{};
  u64 sent = 0, answered = 0, rejected = 0, traded = 0, thrown = 0;
  std::array<u64, 2> thrown_on{};
  std::string words;
  // False when whoever tells us is gone.
  auto listen = [&] {
    char text[256];
    const ssize_t n = read(0, text, sizeof text);
    if (n < 0) return true;
    words.append(text, size_t(n));
    for (size_t end; (end = words.find('\n')) != words.npos; words.erase(0, end + 1)) {
      unsigned a = 0, b = 0;
      int used = 0;
      const std::string told_us = words.substr(0, end);
      if (sscanf(told_us.c_str(), "lose %u %u%n", &a, &b, &used) != 2 || size_t(used) != told_us.size() || a > 1000 || b > 1000) throw std::runtime_error("I was told \"" + told_us + "\"");
      lose = {a, b};
      printf("{\"lose\":[%u,%u],\"thrown\":[%llu,%llu]}\n", a, b, (unsigned long long)thrown_on[0], (unsigned long long)thrown_on[1]);
      fflush(stdout);
    }
    return n > 0;
  };
  feed.rose = [&](u32 price, i64 cause) {
    if (!react || !trader.begun || asked.id || now_ns() - cause > 50'000'000) return;  // One at a time.
    Command c{};
    c.act = Act::Ioc, c.stock = stock, c.side = 1, c.price = price, c.qty = 1;
    i64 now = now_ns();
    asked = {trader.submit(orders, c), cause, now};
    orders.flush_now();
    sent++;
  };
  trader.heard = [&](const Report& r) {
    if (trader.missed && !trader.begun) return;
    if (r.what == What::Traded) traded++;
    if (r.request) answered++;
    if (r.what == What::Rejected) rejected++;
    if (react && asked.id && r.request == asked.id) {
      i64 now = now_ns();
      decide.add(asked.sent - asked.cause), order.add(now - asked.sent), loop.add(r.t - asked.cause), whole.add(now - asked.cause);
      asked.id = 0;
    }
  };
  if (watch || react) feed.start(repair, "");
  if (!watch) trader.start(orders, "");

  u64 resting = 0;  // move: the id of our waiting bid, if there is one.
  i64 due = now_ns(), began = 0;
  char packet[2048];
  auto finished = [&] {
    if (load) return sent == count && !trader.waiting();
    if (count && move) return sent >= count && !trader.waiting();
    if (count && react) return sent >= count && !asked.id;
    return last && feed.good() && feed.next() > last;
  };
  while (!stopping && !finished()) {
    if (!spin) {
      std::array<pollfd, 5> p{{{line[0], POLLIN, 0}, {line[1], POLLIN, 0}, {orders.link.fd(), POLLIN, 0}, {repair.links.front().fd(), POLLIN, 0}, {repair.links.back().fd(), POLLIN, 0}}};
      poll(p.data(), 5, move || load ? 0 : 1);
    }
    if (told && !listen()) break;
    if (watch || react) {
      feed.look(now_ns());
      for (size_t l = 0; l < 2; l++)
        for (int n = 0; n < 64; n++) {
          ssize_t got = recv(line[l], packet, sizeof packet, 0);
          if (got < 0) break;
          if (rnd.below(1000) < lose[l] || lost_on_both(packet, size_t(got))) {
            thrown++, thrown_on[l]++;
            continue;
          }
          feed.receive(repair, NodeId(kLineA + l), {packet, size_t(got)});
        }
      repair.run(feed);
      feed.note_good();
    }
    if (!watch) orders.run(trader), trader.begin(orders, window);
    i64 now = now_ns();
    if (move && trader.begun && now >= due && trader.waiting() < window && (!count || sent < count)) {
      Command c{};
      c.stock = stock;
      if (resting) c.act = Act::Cancel, c.target = resting;
      else c.act = Act::PostOnly, c.price = 1000, c.qty = 100;
      u64 id = trader.submit(orders, c);
      resting = resting ? 0 : id;
      sent++;
      due += 1'000'000'000 / std::max<i64>(1, args.num("rate"));
      if (due < now - 100'000'000) due = now;
      orders.flush_now();
    }
    if (load && trader.begun && !began) began = now;
    const u64 due_by_now = most ? u64(double(now - began) / 1e9 * double(most)) + 1 : count;
    while (load && trader.begun && sent < std::min(count, due_by_now) && trader.waiting() < window) {
      Command c{};
      u64 roll = rnd.below(100);
      c.act = roll < 45 ? Act::Limit : roll < 55 ? Act::Ioc : roll < 90 ? Act::Cancel : Act::Replace;
      c.side = u8(rnd.below(2));
      c.price = 100'000 + u32(rnd.below(200)) - (c.side ? 50 : 150);
      c.qty = 1 + u32(rnd.below(100));
      c.target = sent > 1 ? sent - rnd.below(std::min<u64>(sent - 1, 50)) : 0;
      c.stock = c.act >= Act::Cancel ? stock_of[c.target % stock_of.size()] : 0;
      if (hold && sent % 2) c.act = Act::Cancel, c.target = sent > hold ? sent - hold : 1, c.stock = stock_of[c.target % stock_of.size()];
      if (!c.stock) c.stock = u16(1 + (c.act >= Act::Cancel ? c.target : trader.last() + 1) * 0x9E3779B97F4A7C15u % stocks);
      stock_of[trader.submit(orders, c) % stock_of.size()] = c.stock;
      sent++;
    }
  }
  if (feed.record) fclose(feed.record);
  if (feed.seen) feed.save();
  auto n = [](u64 x) { return (unsigned long long)x; };
  printf("{\"role\":\"%s\",\"sent\":%llu,\"answered\":%llu,\"traded\":%llu", role.c_str(), n(sent), n(answered), n(traded));
  if (load) {
    double seconds = double(now_ns() - began) / 1e9;
    printf(",\"rejected\":%llu,\"commands_per_second\":%.0f,\"accepted_per_second\":%.0f", n(rejected), double(count) / seconds, double(count - rejected) / seconds);
  }
  if (react)
    printf(",\"price_change_to_order_sent_ns\":%s,\"order_to_report_ns\":%s,\"exchange_to_exchange_ns\":%s,\"exchange_to_report_ns\":%s", decide.json().c_str(), order.json().c_str(),
           loop.json().c_str(), whole.json().c_str());
  if (watch || react) {
    auto& c = feed.counts;
    printf(",\"next\":%llu,\"good\":%s,\"used\":%llu,\"repeated\":%llu,\"thrown\":%llu,\"asked\":%llu,\"jumps\":%llu,\"first_from_a\":%llu,\"first_from_b\":%llu,\"book\":[",
           n(feed.next()), feed.good() ? "true" : "false", n(c.used), n(c.repeated), n(thrown), n(c.asked), n(c.jumps), n(c.won[0]), n(c.won[1]));
    bool comma = false;
    feed.each_level([&](u16 of, u8 s, u32 p, u64 q, u32) { printf("%s[%u,%u,%u,%llu]", std::exchange(comma, true) ? "," : "", of, s, p, n(q)); });
    printf("]");
  }
  printf("}\n");
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "venue_client: %s\n", e.what());
  return 1;
}
