// Records one copy of the feed. It never looks inside a message, so a strange
// message cannot crash the one program that must keep running.
#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

int main(int argc, char** argv) try {
  // --port is a number, or a path for a Unix socket.
  Args args(argc, argv,
            {{"dir", ""}, {"name", ""}, {"port", ""}, {"file-mb", "64"}, {"sync-ms", "1000"}, {"spin", "no"}, {"cpu", "-1"}});
  stop_on_signals();
  if (args.str("name") != "A" && args.str("name") != "B") errno = 0, fail("--name is A or B. Nobody would read any other log");
  const char name = args.str("name")[0];
  const bool spin = args.yes("spin");  // Costs a whole core, and removes the wait to be woken.
  if (!spin && args.num("cpu") >= 0) fprintf(stderr, "--cpu is only used with --spin yes\n");
  if (args.num("file-mb") < 1) errno = 0, fail("--file-mb is at least 1");
  const i64 sync_ns = args.num("sync-ms") * 1'000'000;
  const i64 boot = boot_number(args.str("dir"));  // Before there is a log, so that a log without a number means it was lost.
  LogWriter log(args.str("dir"), name, u64(args.num("file-mb")) << 20);
  Shared<Requests> requests(args.str("dir") + "/" + name + ".requests", true);
  std::array<u32, kStreams> asked{};
  for (size_t i = 0; i < kStreams; i++) asked[i] = requests->want[i].load();
  fprintf(stderr, "recorder %c: starting after record %llu%s%s\n", name, (unsigned long long)log.seq(),
          log.damage().empty() ? "" : ". DAMAGED, so it was cut there. The whole file is kept at ", log.damage().c_str());

  int fd = -1;
  size_t have = 0;
  const size_t room = sizeof(Wire) + kMaxPayload;     // The largest message there is.
  const std::unique_ptr<char[]> buf(new char[room]);  // Memory that was never touched costs nothing.
  i64 heard = 0, ticked = 0, synced = now_ns(), retry = 0, wait = 20'000'000, looked = 0;
  auto mark = [&](Kind kind) {
    Rec r{};
    r.kind = kind;
    r.stream = kAll;
    r.t = now_ns();
    r.sent = boot;
    log.add(r, nullptr);
  };
  // Every book in this log came over a link that is gone. Say so before anything
  // else, because from here on our ticks tell readers that this copy is alive.
  mark(Close);
  if (spin) own_core(int(args.num("cpu")));

  auto hang_up = [&](const char* why) {
    fprintf(stderr, "recorder %c: %s\n", name, why);
    close(fd);
    fd = -1;
    have = 0;
    mark(Close);  // Every book from this copy is now unusable, and says so.
    retry = now_ns() + wait;
    wait = std::min<i64>(wait * 2, 2'000'000'000);
  };

  while (!stopping) {
    i64 now = now_ns();
    if (fd < 0 && now >= retry) {
      fd = open_link(args.str("port"), false);
      if (fd < 0 || send(fd, &name, 1, 0) != 1) {
        if (fd >= 0) close(fd);
        fd = -1;
        retry = now + wait;
        wait = std::min<i64>(wait * 2, 2'000'000'000);
      } else {
        tune(fd);
        heard = now;
        mark(Open);
      }
    }
    if (fd >= 0) {
      pollfd p{fd, POLLIN, 0};
      if (!spin) poll(&p, 1, 20);
      ssize_t n = recv(fd, buf.get() + have, std::min<size_t>(room - have, 4 << 20), 0);
      now = now_ns();
      if (n > 0) {
        have += size_t(n);
        heard = now;
        wait = 20'000'000;
        size_t at = 0;
        const char* broken = nullptr;
        while (have - at >= sizeof(Wire)) {
          Wire w;
          memcpy(&w, buf.get() + at, sizeof w);
          if (head_crc(w) != w.head) {
            broken = "damaged header";
            break;
          }
          if (w.len > kMaxPayload) {
            broken = "message too large";
            break;
          }
          size_t size = sizeof w + w.len;
          if (have - at < size) break;
          const char* payload = buf.get() + at + sizeof w;
          if (crc32(payload, w.len) != w.crc) {
            broken = "damaged message";
            break;
          }
          if (w.kind != Tick) {  // The sender's ticks only prove the link is up.
            Rec r{};
            r.len = w.len;
            r.t = now;
            r.sent = w.kind == Open || w.kind == Close ? boot : w.sent;  // Only we know which start of the machine this is.
            r.src = w.src;
            r.stream = w.stream;
            r.kind = w.kind;
            r.fmt = w.fmt;
            log.add(r, payload);
          }
          at += size;
        }
        memmove(buf.get(), buf.get() + at, have - at);
        have -= at;
        if (broken) hang_up(broken);
      } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
        hang_up("feed closed");
      } else if (now - heard > 2'000'000'000) {
        hang_up("feed silent for two seconds");
      }
    } else {
      usleep(5000);
    }
    // Requests and files are rare and can wait a millisecond. Messages cannot. Do
    // not wait for a quiet moment instead: a busy feed may never have one.
    if (now - looked > 1'000'000) {
      looked = now;
      log.tidy();
      for (u16 i = 0; i < kStreams && fd >= 0; i++) {
        u32 want = requests->want[i].load(std::memory_order_relaxed);
        if (want != asked[i] && send(fd, &i, sizeof i, 0) == sizeof i) asked[i] = want;
      }
    }
    // Ticks let readers tell a quiet market from a dead recorder.
    if (now - ticked > 50'000'000) ticked = now, mark(Tick);
    if (sync_ns && now - synced > sync_ns) synced = now, log.sync();
  }
  mark(Close);
  log.sync(true);
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "recorder: %s\n", e.what());
  return 1;
}
