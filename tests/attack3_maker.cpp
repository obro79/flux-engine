// A trader that puts one large order in the book and then only listens to its
// fills, with the real TraderNode and Pipe. Prints how often the exchange hung up.
//   attack3_maker PORT TRADER SECONDS
#include "feed.hpp"
#include "venue_net.hpp"
using namespace flux;

namespace {
size_t report_size(const char*, size_t have) { return have < sizeof(Report) ? 0 : sizeof(Report); }
struct Link : World {
  int port;
  std::unique_ptr<Pipe> pipe;
  i64 alarm = 0;
  explicit Link(int p) : port(p) {}
  i64 now() override { return now_ns(); }
  void wake_at(i64 t) override { alarm = t; }
  void append(std::string_view) override {}
  void flush() override {}
  void send(NodeId, std::string_view m) override {
    if (pipe) pipe->put(m);
  }
};
struct Maker : TraderNode {
  using TraderNode::TraderNode;
  int fills = 0;
  void on_report(World&, const Report& r) override { fills += r.what == What::Traded; }
};
}  // namespace

int main(int, char** argv) {
  signal(SIGPIPE, SIG_IGN);
  Link w(atoi(argv[1]));
  Maker maker(u16(atoi(argv[2])));
  const i64 end = now_ns() + i64(atoi(argv[3])) * 1'000'000'000;
  int connected = 0;
  bool asked = false;
  maker.start(w, "");
  while (now_ns() < end) {
    if (!w.pipe) {
      int fd = socket(AF_INET, SOCK_STREAM, 0);
      auto to = local(w.port);
      if (connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof to)) return 1;
      w.pipe = std::make_unique<Pipe>(fd);
      connected++;
      maker.login(w);
    }
    if (now_ns() >= w.alarm) maker.wake(w);
    if (!w.pipe->read(report_size, [] { return true; }, [&](std::string_view m) { maker.receive(w, kExchange, m); }) || !w.pipe->flush()) w.pipe.reset();
    if (maker.ready() && !asked) {
      asked = true;
      Command c{};
      c.act = Act::Limit, c.price = 5000, c.qty = 1'000'000;
      maker.submit(w, c);
    }
    usleep(1000);
  }
  printf("{\"connected\":%d,\"fills\":%d}\n", connected, maker.fills);
}
