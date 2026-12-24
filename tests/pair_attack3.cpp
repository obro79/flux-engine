// Third review of the pair: stories that fail. They run in pair_node.cpp's pretend world.
#include <chrono>
#define main pair_node_main
#include "pair_node.cpp"
#undef main

namespace {
// Copy b was away for a moment and comes back over a 100 Mbit/s line. It lacks 300
// records of 1 MB. That is less than kClose records, but 24 seconds of line time. The
// leader and the witness are well all along, and could go on releasing alone.
void coming_back_stops_nobody() {
  Town t(5);
  NodeId a = wait_leader(t), b = a ^ 1;
  t.go(500 * kMs);
  t.crash(3, false);
  t.crash(b, false);
  t.go(1000 * kMs);
  t.per_byte = 80;
  Pair& p = *t.copy(a);
  for (u64 n = 1; n <= 300; n++) p.put_forward(t.m[a], 77, n, std::string(1'000'000, 'x'));
  t.go(200 * kMs);
  expect(p.alone() && p.released() == p.last(), "the story needs a leader that releases alone");
  auto delay = [&](u64 n) {
    const i64 from = t.time();
    expect(p.put_forward(t.m[a], 78, n, "small"), "the story needs the same leader");
    while (p.released() < p.last() && t.time() < from + 60'000 * kMs) t.go(kMs);
    return (t.time() - from) / kMs;
  };
  const i64 before = delay(1);
  t.boot(b);
  t.go(200 * kMs);
  const i64 after = delay(2);
  printf("     a small record was released after %lld ms while b was away, and after %lld ms once b came back\n", (long long)before, (long long)after);
  expect(after < 1000, "a copy that comes back stops the service until it has everything");
}
// Known to be safe: only the comment is wrong. With one copy dead first and the witness dead after it, pair.hpp says "with two gone it stops".
void two_gone() {
  Town t(2);
  NodeId a = wait_leader(t);
  t.go(500 * kMs);
  t.crash(a ^ 1, false);
  t.go(1000 * kMs);
  t.crash(pair::kWitness, false);
  t.go(1000 * kMs);
  u64 done = t.copy(a)->released();
  t.go(5000 * kMs);
  printf("     with two of three gone, one machine released %llu more records\n", (unsigned long long)(t.copy(a)->released() - done));
  expect(t.copy(a)->released() == done, "with two gone it goes on");
}
// One reader asks for everything from record 1. How much work is that for the leader before
// it may do anything else, such as saying that it is alive?
void one_question_is_little_work() {
  struct Counts : World {
    size_t bytes = 0;
    i64 time = 0;
    i64 now() override { return time; }
    void send(NodeId to, std::string_view m) override { bytes += to == 9 ? m.size() : 0; }
    void wake_at(i64) override {}
    void append(std::string_view) override {}
    void flush() override {}
  } w;
  Pair p(0, {});
  p.start(w, "");
  w.time = pair::Config{}.quiet;
  p.wake(w);
  auto hear = [&](NodeId from, pair::Say kind) {
    pair::Msg m{};
    m.kind = kind, m.yes = 1, m.term = p.term(), m.note = p.note(), m.seq = kind == pair::Say::Follow ? 0 : 1;
    p.receive(w, from, pair::bytes_of(m));
  };
  hear(pair::kWitness, pair::Say::Would), hear(pair::kWitness, pair::Say::Vote);
  for (u64 n = 1; n <= 600; n++) p.put_forward(w, 77, n, std::string(1'000'000, 'x'));
  p.wake(w);
  hear(pair::kWitness, pair::Say::Confirm);
  expect(p.released() == 600, "the story needs a leader that released everything");
  const i64 from = now_ns();
  hear(9, pair::Say::Follow);
  printf("     one question from a reader: %zu MB copied before the leader does anything else, %lld ms\n", w.bytes / 1'000'000, (long long)(now_ns() - from) / kMs);
  expect(w.bytes < 70'000'000, "one question from a reader makes the leader copy the whole log at once");
}
}  // namespace
int main() {
  int bad = 0;
  for (auto [name, story] : std::initializer_list<std::pair<const char*, void (*)()>>{{"coming back stops nobody", coming_back_stops_nobody}, {"two gone", two_gone}, {"one question is little work", one_question_is_little_work}}) try {
      story();
      printf("ok   %s\n", name);
    } catch (const std::exception& e) {
      printf("FAIL %s: %s\n", name, e.what());
      bad++;
    }
  return bad != 0;
}
