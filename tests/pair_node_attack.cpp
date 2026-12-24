// Second attack on the pair, in pair_node's small world. Fails on b07fc43.
#define main pair_node_main
#include "pair_node.cpp"
#undef main

namespace {
// The story "lying disk is refilled", but the disk lies while the copy is still
// catching up. confirmed() says: "it falls silent for us, we go on alone, and then
// refill it". That only happens if the leader was not alone already.
bool lying_disk_while_catching_up(int batches) {
  Town t(7);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(300 * kMs);
  t.crash(b, false);
  t.go(400'000 * kMs);  // About 20 MB behind, so 20 messages.
  std::string old = t.m[b].disk;
  u64 had = t.copy(a)->last();
  t.boot(b);
  u64 start = t.copy(b)->last(), last = start;
  for (int n = 0; n < batches;) {
    t.go(kMs / 10);
    if (u64 now = t.copy(b)->last(); now != last) n++, last = now;
  }
  t.go(3 * kMs);  // The leader has heard that this much is stored.
  bool still_filling = t.copy(b)->last() < had && t.copy(a)->alone();
  printf("  copy %u had %llu of %llu records, the leader %s\n", b, (unsigned long long)t.copy(b)->last(), (unsigned long long)had, still_filling ? "was alone and filling it" : "was not alone");
  t.crash(b, false);
  t.m[b].disk = old, t.m[b].safe = old.size(), t.m[b].ends.clear();
  t.boot(b);
  t.go(60'000 * kMs);
  printf("  60 s later: copy %u has %llu, the leader has %llu and is %s\n", b, (unsigned long long)t.copy(b)->last(), (unsigned long long)t.copy(a)->last(), t.copy(a)->alone() ? "ALONE" : "not alone");
  return t.copy(b)->last() + 100 > t.copy(a)->last();
}
}  // namespace

int main() {
  bool ok = true;
  for (int batches : {1, 2}) ok &= lying_disk_while_catching_up(batches);
  printf("%s lying disk while catching up is refilled\n", ok ? "ok  " : "FAIL");
  return !ok;
}
