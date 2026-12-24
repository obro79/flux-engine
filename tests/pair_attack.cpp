// Tests that FAIL today. Each one is a story in which the rules in pair.hpp lose
// a released record, elect two leaders, or stop for good. They use the same pretend world as pair_node.cpp.
//
//   make build/pair_attack && build/pair_attack
#define main pair_node_main
#include "pair_node.cpp"
#undef main

namespace {
// Takes a machine's disk away and starts it on an empty one, the documented way.
void replace_disk(Town& t, NodeId i) {
  t.m[i].disk.clear(), t.m[i].safe = 0, t.m[i].ends.clear();
  t.boot(i, true);
}

// A follower's disk is replaced while the leader still counts it as present. The
// leader's next "I am alive" says "either copy may lead", and the blank copy takes
// that as leave to vote and to lead. If the leader dies now, the blank copy wins.
void blank_copy_must_not_lead(bool then_all_heal) {
  Town t(1);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  expect(!t.copy(a)->alone(), "the pair never formed");
  t.crash(b, false);
  replace_disk(t, b);  // Down for a moment only, as a restart script would do it.
  t.go(30 * kMs);
  expect(t.copy(b)->last() == 0, "the story needs a copy that is still empty");
  t.crash(a, false);  // Its disk is fine and holds every released record.
  if (then_all_heal) t.go(50 * kMs), t.boot(a);
  t.go(3000 * kMs);  // Throws "a new leader lacks released record 1".
  expect(t.copy(b)->role() != Pair::Leader, "a blank copy led");
}

// The same, but the leader stays up long enough to change its mind. The blank copy
// now holds the note "only the other may lead", and asks for votes anyway.
void half_filled_copy_must_not_lead() {
  Town t(1);
  NodeId a = wait_leader(t), b = a ^ 1, w = pair::kWitness;
  t.go(3000 * kMs);
  t.m[a].cut[w] = t.m[w].cut[a] = true;  // Two healthy copies do not need the witness.
  t.go(300 * kMs);
  t.crash(b, false);
  replace_disk(t, b);
  t.m[a].cut[b] = false;
  t.go(150 * kMs);
  t.m[b].cut[a] = true;  // It cannot answer, so it is never filled.
  t.go(1000 * kMs);
  t.crash(a, false);
  t.go(3000 * kMs);
  expect(t.copy(b)->role() != Pair::Leader, "a blank copy led");
}

// Program killed after it wrote the note but before the disk had it. After the
// restart it reads the note back from the system's memory and confirms it at once,
// although it still is not on the disk. Then a power cut takes the note away.
void restart_must_not_trust_unflushed_bytes() {
  Town t(1);
  NodeId a = wait_leader(t), b = a ^ 1, w = pair::kWitness;
  t.go(500 * kMs);
  t.crash(b, false);
  t.m[w].cut[a] = true;  // The killed witness never got to answer.
  size_t before = t.m[w].disk.size();
  while (t.m[w].disk.size() == before) t.go(kMs / 10);
  t.crash(w, false);
  t.m[w].safe = before;  // Killed between write() and the disk sync.
  t.m[w].cut[a] = false;
  t.boot(w);
  t.go(1000 * kMs);
  expect(t.copy(a)->alone(), "the story needs a leader alone");
  if (t.m[w].safe != before) return;  // It stored the note before confirming it. That is the fix.
  t.crash(w, true);  // The room loses power.
  t.crash(a, true);
  t.boot(w);
  t.boot(b);
  t.go(3000 * kMs);  // Throws "a new leader lacks released record N".
  expect(t.copy(b)->role() != Pair::Leader, "an old copy led");
}

// The witness is gone for good. Both copies are up, connected and undamaged, and one
// holds everything, but each still has its own note "only me", so each refuses the other.
void two_good_copies_must_be_able_to_go_on() {
  Town t(1);
  NodeId a = wait_leader(t), b = a ^ 1, w = pair::kWitness;
  t.go(500 * kMs);
  for (NodeId x : {b, w}) t.m[a].cut[x] = t.m[x].cut[a] = true;
  t.go(2000 * kMs);
  expect(t.copy(b)->role() == Pair::Leader, "the story needs the other copy to lead");
  t.crash(w, false);
  t.crash(b, false);
  for (NodeId x : {b, w}) t.m[a].cut[x] = t.m[x].cut[a] = false;
  t.boot(b);
  t.go(30'000 * kMs);
  expect(t.copy(a)->role() == Pair::Leader || t.copy(b)->role() == Pair::Leader, "two healthy copies refused each other for 30 s");
}

// The same gap on a vote. The witness is killed after writing its vote and before
// the sync. The request comes again, and it says yes from memory. Then a power cut.
void a_vote_must_be_on_disk_before_it_is_sent() {
  struct Desk : World {
    std::string disk, unsafe, reply;
    bool killed = false;
    i64 now() override { return 1; }
    void send(NodeId, std::string_view m) override { reply = m; }
    void wake_at(i64) override {}
    void append(std::string_view r) override { unsafe += r; }
    void flush() override {
      if (killed) throw 1;
      disk += unsafe, unsafe.clear();
    }
  } desk;
  auto ask = [&](Pair& p, NodeId from) {
    pair::Msg m{};
    m.kind = pair::Say::Ask;
    m.term = m.seq = 1;
    p.receive(desk, from, {reinterpret_cast<char*>(&m), sizeof m});
    memcpy(&m, desk.reply.data(), sizeof m);
    return m.yes == 1;
  };
  Pair first(pair::kWitness, {});
  first.start(desk, "");
  desk.killed = true;
  try {
    ask(first, 0);
  } catch (int) {
  }
  desk.killed = false;
  Pair second(pair::kWitness, {});
  second.start(desk, desk.disk + desk.unsafe);  // A killed program keeps what it wrote.
  expect(ask(second, 0), "the story needs a vote");
  desk.unsafe.clear();  // A power cut keeps only what was synced.
  Pair third(pair::kWitness, {});
  third.start(desk, std::string(desk.disk));
  expect(!ask(third, 1), "one node voted for two leaders in term 1");
}
}  // namespace

int main() {
  int bad = 0;
  for (auto [name, story] : std::initializer_list<std::pair<const char*, std::function<void()>>>{
           {"blank copy must not lead", [] { blank_copy_must_not_lead(false); }},
           {"blank copy must not lead, old leader comes back", [] { blank_copy_must_not_lead(true); }},
           {"copy that was never filled must not lead", half_filled_copy_must_not_lead},
           {"a restart must not trust bytes that never reached the disk", restart_must_not_trust_unflushed_bytes},
           {"two good copies must be able to go on", two_good_copies_must_be_able_to_go_on},
           {"a vote must be on disk before it is sent", a_vote_must_be_on_disk_before_it_is_sent}}) try {
      story();
      printf("ok   %s\n", name);
    } catch (const std::exception& e) {
      printf("FAIL %s: %s\n", name, e.what());
      bad++;
    }
  return bad != 0;
}
