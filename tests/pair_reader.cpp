// Follows the released log R as any program would, and says how far it got.
//
//   pair_reader DIR STOP GO END   reads STOP records, says so, waits until the file GO
//                                 exists, then reads on to record END and prints one
//                                 checksum over all it read. If the log is wrong it says
//                                 what LogReader said.
#include "log.hpp"
using namespace flux;

int main(int, char** a) {
  const u64 stop = std::stoull(a[2]), end = std::stoull(a[4]);
  LogReader log(a[1], 'R');
  Rec r;
  const char* payload;
  u32 all = 0;
  auto read_to = [&](u64 seq) {
    for (const i64 late = now_ns() + 60'000'000'000; log.seq() < seq && now_ns() < late;) {
      if (!log.next(r, payload)) {
        usleep(200);
        continue;
      }
      const u32 one = crc32(payload, r.len, crc32(&r.src, 8));  // The same as pair_load's digest.
      all = crc32(&one, 4, all);
    }
  };
  try {
    read_to(stop);
    printf("at %llu\n", (unsigned long long)log.seq());
    fflush(stdout);
    while (access(a[3], F_OK)) usleep(200);
    read_to(end);
    printf("read %llu records, checksum %u\n", (unsigned long long)log.seq(), all);
  } catch (const std::exception& e) {
    printf("stopped after %llu: %s\n", (unsigned long long)log.seq(), e.what());
  }
}
