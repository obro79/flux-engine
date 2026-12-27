// What two gateways send each other (--give-port, src/nasdaq/saved.hpp): any bytes as questions to the one that
// gives, and any answers to the one that looks for a way to begin.
//
// The input is a list of steps. In a step the other gateway answers as it should, or with a mistake in its answer
// or in its state, or answers something old, or half of an answer, or any bytes. Time passes. Our own disk has
// nothing, or an older state and messages, some of them damaged, or newer states.
//
// What must hold:
//   - whoever gives only reads its disk, and answers a question with just the bytes that were asked for
//   - nothing that is sent stops us, and we never ask for more of a state than one can have
//   - until there is a way to begin, our own states stay on the disk
//   - what we begin with is a good state, on our disk, of a record that the log has. If it came from the other one,
//     every block that it names is on our disk too, with the right checksum. If all mistakes can be seen by a
//     checksum, it is bit for bit what an honest gateway has after that record
//   - after all the nonsense an honest gateway can still help, or we begin with what we have ourselves
#include "fuzz_help.hpp"
#include "gate_day.hpp"

namespace {
constexpr i64 kMs = 1'000'000;
using nasdaq::AnswerHead;

struct Watched : PretendDisk {  // Counts what only somebody does who has a state from the other one.
  int keeps = 0;
  void keep(u64 seq, std::string_view whole) override { keeps++, PretendDisk::keep(seq, whole); }
};
// The day of an honest gateway, and what it is after some of the records.
struct Made {
  Day day{5, 420};
  PretendDisk disk;                // With all messages.
  std::map<u64, std::string> state;  // After every 60 records.
  std::map<u64, u64> end;            // How many bytes of messages there were then.
  Made() {
    Gateway g(disk, {});
    for (u64 at = 60; at <= day.log.size(); at += 60) g.follow(day, at), state[at] = g.state(), end[at] = g.tape.end();
    MUST(g.tape.blocks().size() > 20);
  }
  bool is_honest(u64 seq, const std::string& whole) const { return state.contains(seq) && state.at(seq) == whole; }
};
void mend(std::string& whole) {
  if (whole.size() < nasdaq::kStateHead) return;
  const u32 sum = crc32(whole.data() + sizeof sum, whole.size() - sizeof sum);
  memcpy(whole.data(), &sum, sizeof sum);
}
constexpr std::array<u64, 10> kOdd{0, 1, 60, 61, 300, 1 << 20, u64(1) << 31, u64(1) << 60, ~u64(0) - 1, ~u64(0)};

// ---- The one that gives.
void questions(Input& in, const Made& made) {
  static const std::string messages = made.disk.messages + std::string(nasdaq::kPiece, 'x');  // More than fit into one answer.
  PretendDisk disk;
  disk.messages = messages;
  for (u64 seq : {120, 300}) disk.kept[seq] = made.state.at(seq);
  const auto kept = disk.kept;
  nasdaq::Giving giving;
  std::string sent;  // All bytes that came until now and have no answer.
  while (!in.left.empty()) {
    const u8 what = in.number();
    std::string m;
    if (what % 4 == 0) {
      m = in.bytes(what / 4);
    } else {
      auto number = [&] { return u64(kOdd[in.number() % kOdd.size()]) + in.number(); };
      const u64 state = std::array<u64, 4>{0, ~u64(0), 300, 120}[what / 4 % 4];
      Question q{nasdaq::kGiveMagic, what / 16 % 4 ? state : number(), number(), number()};
      if (what >= 192) q.from = what % 2 ? messages.size() - what % 7 : made.state.at(300).size() - what % 7;
      m = bytes(q);
    }
    sent += m;
    bool save = false;
    const bool goes_on = giving.hear(disk, 310, save, m);
    if (sent.size() < sizeof(Question)) {
      MUST(goes_on && giving.out.empty());
      continue;
    }
    Question q;
    memcpy(&q, sent.data(), sizeof q), sent.erase(0, sizeof q);
    if (q.magic != nasdaq::kGiveMagic) {
      MUST(!goes_on && giving.out.empty());
      return;
    }
    // The rules once more. No number is taken for granted.
    const u64 which = q.state ? q.state : 300;
    const std::string* all = q.state == ~u64(0) ? &messages : kept.contains(which) ? &kept.at(which) : nullptr;
    const bool newer = !q.state && q.newer_than >= 300;
    std::string want;
    if (all && !newer && q.from < all->size()) want = all->substr(q.from, nasdaq::kPiece);
    AnswerHead h;
    MUST(giving.out.size() >= sizeof h);
    memcpy(&h, giving.out.data(), sizeof h);
    MUST(h.question == q && h.size == want.size() && std::string_view(giving.out).substr(sizeof h) == want);
    MUST(q.state == ~u64(0) || newer || (h.state == which && h.whole == (all ? all->size() : 0)));
    MUST(save == newer);  // There is a record 310.
    MUST(goes_on == (sent.size() <= sizeof(Question)));
    if (!goes_on) return;
    giving.out.clear();  // The socket took it.
  }
  MUST(disk.messages == messages && disk.kept == kept);
}

// ---- The one that asks.
struct Asks {
  const Made& made;
  Watched mine;
  u64 log_begin, log_end;  // The records that our log has. It may still grow.
  bool other = true, again;
  i64 now = 1;
  bool good_lie = false;  // Somebody made a checksum right that should not be.
  std::vector<std::string> sent;
  std::optional<Question> asked, waits;  // What it asks now, and the last one that has no answer yet.
  u64 followed = 420;
  std::map<u64, std::string> theirs;  // The honest one's states.
  std::optional<Finder> finder;

  Asks(const Made& m, Input& in) : made(m) {
    const u8 disk = in.number(), log = in.number();
    again = log & 1, log_begin = log & 2 ? 0 : std::array<u64, 4>{1, 100, 200, 330}[log / 4 % 4], log_end = log & 128 ? 420 : 350;
    if (const u64 had = std::array<u64, 4>{0, 60, 240, 360}[disk % 4]) {
      mine.messages = made.disk.messages.substr(0, made.end.at(had));
      for (u64 seq : {had - 60, had})
        if (seq && disk / 4 % 4) mine.kept[seq] = made.state.at(seq);
      if (disk / 4 % 4 == 2) mine.kept.rbegin()->second[nasdaq::kStateHead + disk] ^= 1;
    }
    for (int left = disk / 16 % 4; left; left--)
      if (const u16 at = in.number<u16>(); !mine.messages.empty()) mine.messages[at % mine.messages.size()] ^= char(in.number() | 1);
    if (disk / 64 % 2) theirs[120] = made.state.at(120);
    if (disk / 128) theirs[300] = made.state.at(300);
    finder.emplace(mine, [this](const Place& p) { return has(p); }, true, again, kFew);
  }
  bool has(const Place& p) const { return p.seq ? p.seq > log_begin && p.seq <= log_end && p == Place{1, 0, p.seq, 77} : !log_begin; }
  std::string honest(const Question& q, size_t piece = nasdaq::kPiece) {
    PretendDisk disk;
    disk.messages = made.disk.messages, disk.kept = theirs;
    bool save = false;
    std::string answer = nasdaq::give(disk, q, followed, save, piece);
    if (save) theirs[followed] = made.state.at(followed);
    return answer;
  }
  void ask() {
    if ((asked = finder->ask(now))) waits = asked;
  }
  // True if there is a way to begin, and it is a good one.
  bool look() {
    const auto kept = mine.kept;
    const auto b = finder->find(now);
    finder->complaint.clear();
    if (!b) {
      MUST(mine.kept == kept && !mine.keeps);
      ask();
      if (asked) MUST(asked->state == ~u64(0) || (asked->from <= nasdaq::kMostState && (asked->state || !asked->from)));
      return false;
    }
    if (b->whole.empty()) {
      MUST(!log_begin && !b->at.seq && mine.kept.empty());
      return true;
    }
    MUST(nasdaq::good_state(b->whole) && has(b->at) && mine.kept.contains(b->at.seq) && mine.kept.at(b->at.seq) == b->whole);
    MUST(*nasdaq::place_of(b->whole) == b->at);
    if (!good_lie) MUST(made.is_honest(b->at.seq, b->whole));
    if (!mine.keeps) return true;
    for (auto& x : nasdaq::blocks_of(b->whole)) MUST(x.right(mine.read(x.at, x.size)));
    if (!good_lie) MUST(mine.messages.substr(0, made.end.at(b->at.seq)) == made.disk.messages.substr(0, made.end.at(b->at.seq)));
    Gateway g(mine, *b);  // And it goes on from there.
    g.follow(made.day, 420);
    MUST(good_lie || g.state() == made.state.at(420));
    return true;
  }
  void hear(std::string answer) {
    AnswerHead h{};
    if (answer.size() >= sizeof h) memcpy(&h, answer.data(), sizeof h);
    const bool fits = waits && h.question == *waits && h.size == answer.size() - sizeof h, about_state = h.question.state != ~u64(0);
    std::optional<Finder> deaf;
    if (!fits) deaf.emplace(*finder);
    finder->hear(now, answer);
    if (!fits || (about_state && h.whole > nasdaq::kMostState)) {
      now += Finder::kPause;
      ask();
      if (!fits) MUST(asked == deaf->ask(now));  // It is no answer to what was asked, so it changes nothing.
      else MUST(!asked || !asked->from);         // Nobody waits for the rest of that.
    } else {
      waits.reset();
    }
    asked.reset(), sent.push_back(std::move(answer));
  }
  // One answer with something wrong in it.
  void lie(Input& in) {
    const u8 what = in.number();
    if (!asked && !sent.empty()) return hear(sent[what % sent.size()]);  // Later than anybody waits for it.
    if (!asked) return;
    std::string answer = honest(*asked, what & 128 ? 1 + in.number<u16>() : nasdaq::kPiece);
    AnswerHead h;
    memcpy(&h, answer.data(), sizeof h);
    auto again_with_head = [&] { memcpy(answer.data(), &h, sizeof h); };
    auto number = [&] { return kOdd[in.number() % kOdd.size()]; };
    switch (what % 10) {
      case 0: return;  // It is lost.
      case 1: answer.resize(in.number<u16>() % (answer.size() + 1)); break;
      case 2:  // A bit of it is another one.
        if (const size_t at = sizeof h + in.number<u32>() % answer.size(); at < answer.size()) answer[at] ^= char(in.number() | 1);
        break;
      case 3: h.state = number(), again_with_head(); break;
      case 4: h.whole = number(), again_with_head(); break;
      case 5: h.size = number(), again_with_head(); break;
      case 6: reinterpret_cast<u64*>(&h.question)[in.number() % 4] ^= 1 + in.number(), again_with_head(); break;
      case 7:  // Something from before.
        if (!sent.empty()) answer = sent[in.number() % sent.size()];
        break;
      case 8: answer = std::string(bytes(*asked)).append(in.bytes(in.number())); break;
      case 9: {  // A whole state with a mistake and a right checksum, or any bytes as one.
        if (asked->state == ~u64(0)) return;
        const u8 kind = in.number();
        const u64 seq = kind % 2 ? 300 : 120;
        std::string whole = made.state.at(seq);
        for (int left = kind / 2 % 4; left; left--) {
          const u8 change = in.number();
          const size_t at = change % 4 ? nasdaq::kStateHead + in.number<u16>() % 1000 : in.number<u16>() % whole.size();
          if (change % 4 == 1) whole.replace(at, sizeof(u64), bytes(number()));
          else if (change / 4 % 8 == 0) whole.erase(at, in.number());
          else if (change / 4 % 8 == 1) whole.insert(at, in.bytes(in.number()));
          else whole[at] ^= char(in.number() | 1);
        }
        if (kind & 64) whole = std::string(nasdaq::kStateHead, 0).append(in.bytes(in.number())), whole.replace(sizeof(u32), sizeof nasdaq::kStateMagic, bytes(nasdaq::kStateMagic)), whole.replace(20 + 8, 8, bytes(seq));
        mend(whole), good_lie |= whole != made.state.at(seq);
        const std::string_view rest = std::string_view(whole).substr(std::min<u64>(asked->from, whole.size()));
        answer = std::string(bytes(AnswerHead{*asked, kind & 128 ? number() : seq, whole.size(), rest.size()})).append(rest);
        break;
      }
    }
    hear(std::move(answer));
  }
};
void answers(Input& in, const Made& made) {
  Asks x(made, in);
  while (!in.left.empty()) {
    if (x.look()) return;
    const u8 what = in.number();
    if (what % 8 < 5) x.lie(in);
    else if (what % 8 == 5 && x.asked) x.hear(x.honest(*x.asked));
    else if (what % 8 == 6) x.now += i64(what / 8) * 50 * kMs;
    else x.log_end = 420;
    x.now += (1 + what / 8) * kMs;
  }
  // From here on nobody makes a mistake any more. Or we have a good state, and the other one is dead, or sends nonsense for ever.
  bool ours = false;
  for (auto& [seq, whole] : x.mine.kept) ours |= x.has(*nasdaq::place_of(whole)) && nasdaq::good_state(whole);
  enum { Honest, Dead, Liar } other = !ours ? Honest : std::array{Honest, Dead, Liar}[x.sent.size() % 3];
  static const std::string bad = [&] {
    std::string s = made.state.at(300) + 'x';
    return mend(s), s;
  }();
  x.log_end = 420;
  for (const i64 end = x.now + 10'000 * kMs; !x.look(); x.now += 5 * kMs) {
    MUST(x.now < end);
    if (!x.asked || other == Dead) continue;
    x.good_lie |= other == Liar;
    x.hear(other == Honest ? x.honest(*x.asked) : std::string(bytes(AnswerHead{*x.asked, 300, bad.size(), bad.size()})).append(bad));
  }
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  static const Made made;
  Input in(data, size);
  if (in.number() % 8) answers(in, made);
  else questions(in, made);
  return 0;
}
