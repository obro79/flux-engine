// A connection used up its turn while whole messages were still waiting in our own
// memory. Nothing new will arrive on the socket, so poll() can not wake us for
// them. The next serve() has to go on with them at once and not sleep first.
#include "venue_net.hpp"
using namespace flux;

int main() {
  const int port = 7391;
  Door door(port, [](const char*, size_t have) -> size_t { return have >= 48 ? 48 : 0; }, false);
  int s = socket(AF_INET, SOCK_STREAM, 0);
  auto at = local(port);
  if (connect(s, reinterpret_cast<sockaddr*>(&at), sizeof at)) fail("connect");
  std::string text(48 * 10, 'x');
  if (::send(s, text.data(), text.size(), 0) != ssize_t(text.size())) fail("send");
  int heard = 0, calls = 0;
  i64 slowest = 0;
  while (heard < 10 && calls < 30) {
    i64 t = fine_ns();
    door.serve(heard ? 500 : 0, [&](NodeId, std::string_view) {
      heard++;
      for (i64 end = fine_ns() + 150'000; fine_ns() < end;) {}  // Each takes most of a turn.
    });
    door.flush();
    calls++;
    if (heard > 2) slowest = std::max(slowest, fine_ns() - t);
    if (!heard) usleep(1000);
  }
  close(s);
  printf("%d messages in %d rounds, slowest round %.1f ms\n", heard, calls, double(slowest) / 1e6);
  if (slowest < 400'000'000) return printf("ok\n"), 0;
  return printf("FAIL messages already here waited for the whole of poll()'s time\n"), 1;
}
