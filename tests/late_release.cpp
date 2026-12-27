// A leader dies in the moment in which it releases a record, before the other copy hears of that,
// and comes back with a blank disk just as the other copy has won. Rule 6 of src/pair.hpp: the new
// leader does not know that the record was released, only that it may have been. So it must not
// write "either" before the blank copy has the record too. If it does and then dies, the blank copy
// leads without the record.
//
// The random runs of sim_pair and pair_node do not come here: the second machine has to win before it
// has heard of any release, and has to hear the blank copy before it hears the witness.
//
//   make build/late_release && build/late_release
#include <cstdio>
#include <functional>
#include <memory>

#include "pair.hpp"
using namespace flux;
using namespace flux::pair;

namespace {
constexpr i64 kMs = 1'000'000;
// Two copies and the witness. Each step takes 1 ms, and so does each message.
struct Town {
  struct Machine : World {
    Town* town = nullptr;
    NodeId id = 0;
    std::unique_ptr<Pair> pair;
    std::string disk;
    i64 due = INT64_MAX;
    i64 now() override { return town->time; }
    void send(NodeId to, std::string_view text) override { town->sent.push_back({id, to, std::string(text)}); }
    void wake_at(i64 t) override { due = t; }
    void append(std::string_view r) override { disk += r; }
    void flush() override {}
  };
  struct Letter {
    NodeId from, to;
    std::string text;
  };
  Machine m[3];
  std::vector<Letter> sent;
  i64 time = 1000 * kMs;
  std::function<bool(const Letter&)> lost = [](const Letter&) { return false; };

  Town() {
    for (NodeId i = 0; i < 3; i++) m[i].town = this, m[i].id = i, boot(i);
  }
  void boot(NodeId i, u64 blank = 0) {
    Config c;
    c.blank = blank;
    m[i].pair = std::make_unique<Pair>(i, c);
    m[i].pair->start(m[i], std::string(m[i].disk));
  }
  void kill(NodeId i) { m[i].pair.reset(), m[i].due = INT64_MAX; }
  void step() {
    time += kMs;
    for (auto& l : std::exchange(sent, {}))
      if (l.to < 3 && m[l.to].pair && !lost(l)) m[l.to].pair->receive(m[l.to], l.from, l.text);
    for (auto& x : m)
      if (x.pair && x.due <= time) x.due = INT64_MAX, x.pair->wake(x);
  }
  bool leads(NodeId i) { return m[i].pair && m[i].pair->role() == Pair::Leader; }
  bool until(const std::function<bool()>& so) {
    for (int ms = 0; ms < 20'000; ms++, step())
      if (so()) return true;
    return false;
  }
};
int bad = 0;
bool expect(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  bad += !ok;
  return ok;
}
Msg head(const Town::Letter& l) {
  Msg m;
  memcpy(&m, l.text.data(), sizeof m);
  return m;
}
}  // namespace

int main() {
  Town t;
  if (!expect(t.until([&] { return t.leads(0) || t.leads(1); }), "one of them leads")) return 1;
  const NodeId a = t.leads(0) ? 0 : 1, b = a ^ 1;
  for (int ms = 0; ms < 3000; ms++) t.step();  // Until the note says "either".

  // A releases one record. The other copy has stored it, but what would tell it of the release is lost.
  t.lost = [&](auto& l) { return l.from == a && head(l).released; };
  t.m[a].pair->put_forward(t.m[a], kFirstClient, 1, "a record");
  if (!expect(t.until([&] { return t.m[a].pair->released() == 1; }), "it releases a record")) return 1;
  t.kill(a);
  if (!expect(t.until([&] { return t.leads(b); }), "it dies, and the other copy leads")) return 1;
  expect(t.m[b].pair->released() == 0, "the other copy has not heard of the release");

  // A new disk. What the witness says is late, so B hears the blank copy first. Then the lines to B get so bad
  // that it hears both, but no record gets through.
  t.m[a].disk.clear();
  t.boot(a, 77);
  int late = 20;
  t.lost = [&](auto& l) { return (l.from == kWitness && l.to == b && late > 0) || (l.from == b && l.to == a && l.text.size() > sizeof(Msg)); };
  for (; late; late--) t.step();
  for (int ms = 0; ms < 200; ms++) t.step();

  // B dies too. The blank copy lacks the record, so it may not lead. Nothing is lost: B still has it.
  t.kill(b);
  t.lost = [](auto&) { return false; };
  expect(!t.until([&] { return t.leads(a); }), "a blank copy without the record does not lead");
  t.boot(b);
  expect(t.until([&] { return t.leads(b) && t.m[b].pair->released() == 1 && t.m[a].pair->released() == 1; }), "once B is back, both have the record");
  return bad != 0;
}
