// Third review: three promises of the Door that no test watched.
//   newcomers   fails on 8a385ea
//   never_reads passes. It fails if Pipe::put() starts `owed` again for every message
//   not_asked   passes. It fails if serve() always lets poll() look for new questions
#include "venue_net.hpp"
using namespace flux;

namespace {
sockaddr_in free_address() {
  int probe = socket(AF_INET, SOCK_STREAM, 0);
  auto at = local(0);
  socklen_t n = sizeof at;
  if (bind(probe, reinterpret_cast<sockaddr*>(&at), sizeof at) || getsockname(probe, reinterpret_cast<sockaddr*>(&at), &n)) exit(2);
  close(probe);
  return at;
}
size_t eight(const char*, size_t have) { return have >= 8 ? 8 : 0; }
int caller(const sockaddr_in& at) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (connect(fd, reinterpret_cast<const sockaddr*>(&at), sizeof at) || ::send(fd, "12345678", 8, 0) != 8) exit(2);
  return fd;
}

// "Nobody waits longer than for one turn of each of the others." One client asks
// again and again. Others connect, ask once and leave, and there are never more
// than three of them. Each question takes longer than a round to answer.
bool newcomers() {
  const auto at = free_address();
  Door door(ntohs(at.sin_port), eight, true);
  int waited = 0, most = 0, heard = 0;
  const int first = caller(at);
  std::map<NodeId, int> others;
  NodeId next = 17;
  for (int i = 0; i < 1000; i++) {
    if (others.size() < 3) others[next++] = caller(at);
    door.serve(100, [&](NodeId id, std::string_view) {
      usleep(300);
      if (id == 16) return heard++, waited = 0, void(::send(first, "12345678", 8, 0));
      waited++;
      close(others.at(id)), others.erase(id);
    });
    door.flush();
    most = std::max(most, waited);
  }
  printf("%s newcomers: its question was answered %d times. It waited for up to %d turns of others\n", most <= 6 ? "ok  " : "FAIL", heard, most);
  return most <= 6;
}

// A client reads nothing, and there is something new for it all the time, as for
// a trader whose program hangs while its orders trade.
bool never_reads() {
  const auto at = free_address();
  Door door(ntohs(at.sin_port), eight, false);
  const int fd = caller(at);
  door.serve(100, [](NodeId, std::string_view) {});
  door.send(16, std::string(4 << 20, 'x'));  // More than the kernel takes.
  const i64 began = now_ns();
  while (!door.kicked && now_ns() - began < 8'000'000'000) door.send(16, "12345678"), door.flush(), usleep(1000);
  printf("%s never_reads: cut off after %.1f s\n", door.kicked ? "ok  " : "FAIL", double(now_ns() - began) / 1e9);
  close(fd);
  return door.kicked;
}
// "While more than kUnread waits for a connection, its next question is not read."
// Here the question is still in the kernel, not in our memory.
bool not_asked() {
  const auto at = free_address();
  Door door(ntohs(at.sin_port), eight, false);
  const int fd = caller(at);
  int heard = 0;
  for (int i = 0; i < 50 && !heard; i++) door.serve(100, [&](NodeId, std::string_view) { heard++; });
  door.send(16, std::string(4 << 20, 'x')), door.flush();
  if (::send(fd, "12345678", 8, 0) != 8) exit(2);
  for (int i = 0; i < 50; i++) door.serve(10, [&](NodeId, std::string_view) { heard++; }), door.flush();
  printf("%s not_asked: heard %d questions\n", heard == 1 ? "ok  " : "FAIL", heard);
  close(fd);
  return heard == 1;
}
}  // namespace

int main() {
  signal(SIGPIPE, SIG_IGN);
  bool good = newcomers();
  good &= never_reads();
  good &= not_asked();
  return !good;
}
