// MoldUDP64 packets into a listener, and questions to a server. The input is a list
// of steps: the sender makes messages, writes a packet, and any packet it ever wrote
// arrives: late, twice, out of order, cut short, or never. Time passes, and the
// listener may ask.
//
// What must hold:
//   - every message is given once, in order, and is the one that was made
//   - a packet that was cut short is never used
//   - an answer has only whole, right messages, from the one that was asked for on
//   - at the end, asking alone brings everything that is missing
// One step is a packet with any bytes. There is no checksum, so nobody can see through
// a good lie. After it, all we ask is that nothing breaks and the numbers go up by one.
#include <vector>

#include "fuzz_help.hpp"
#include "nasdaq/mold.hpp"
using namespace flux;
using namespace flux::mold;

namespace {
const Session kSession("FUZZ");
std::string text(u64 n) { return std::string(n * 5 % 23, char('a' + n % 26)); }

struct Listener : Receiver {
  u64 expect = 1;
  bool lied = false;
  Listener() : Receiver(5, 20, 1, kSession) {}
  void on_message(u64 n, std::string_view m) override {
    MUST(n == expect++);
    if (!lied) MUST(m == text(n));
  }
};
// The server has the messages from `oldest` up to `next`.
std::string ask_server(std::string_view q, u64 oldest, u64 next, size_t most) {
  std::string a;
  const bool answered = answer(a, q, kSession, oldest, next, text, most);
  Header want, h;
  if (q.size() != sizeof want) {
    MUST(!answered);
    return "";
  }
  memcpy(&want, q.data(), sizeof want);
  const bool can = want.session == kSession && want.count && want.first >= oldest && want.first < next && 22 + text(want.first).size() <= most;
  MUST(answered == can);
  if (!answered) return "";
  MUST(a.size() <= most && read_header(a, h) && h.first == want.first && h.count && h.count <= want.count && h.first + h.count <= next);
  each_message(a, h, [&](u64 n, std::string_view m) { MUST(m == text(n)); });
  // No more would have fitted.
  const u64 after = h.first + h.count;
  MUST(h.count == want.count || after == next || a.size() + 2 + text(after).size() > most);
  return a;
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Input in(data, size);
  Listener x;
  std::vector<std::string> mail;
  u64 next = 1;
  i64 now = 0;
  bool over = false;
  while (!in.left.empty()) {
    const u8 step = in.number(), a = in.number(), b = in.number();
    const size_t before = mail.size();
    switch (step % 8) {
      case 0:
        if (!over) next += a % 32;
        break;
      case 1: {  // A packet with some of the messages there are.
        const u64 first = 1 + (next - 1) * a / 256;
        Writer w(kSession, first, 20 + b);
        for (u64 n = first; n < next && w.add(text(n)); n++) {}
        if (w.count()) mail.push_back(w.packet());
        break;
      }
      case 2: mail.push_back(heartbeat(kSession, next)); break;
      case 3:
        if (a < 16) over = true;
        if (over) mail.push_back(end_of_session(kSession, next));
        break;
      case 4:
        if (before) x.receive(mail[before - 1 - a % before], now);
        break;
      case 5:
        if (before) {
          const std::string& p = mail[before - 1 - a % before];
          // In memory of its own size, so that one byte too many is noticed.
          const std::vector<char> cut(p.begin(), p.begin() + long(b % p.size()));
          MUST(x.receive({cut.data(), cut.size()}, now) == Receiver::Got::Damaged);
        }
        break;
      case 6: {
        now += a % 32;
        const std::string q = x.ask(now);
        MUST(q.empty() || q.size() == sizeof(Header));
        if (q.empty() || b % 4 == 0) break;  // Not asked, or lost.
        const std::string answer = ask_server(q, 1, next, 60 + b);
        MUST(x.lied || !answer.empty());
        if (!answer.empty()) mail.push_back(answer);
        break;
      }
      case 7: {
        x.lied = true;
        std::string p(in.bytes(b));
        if (a & 1) p.insert(0, nasdaq::raw(kSession));
        if (a & 2) p.resize(sizeof(Header));
        ask_server(p, 1 + a % 8, next, b);
        x.receive(p, now);
      }
    }
    if (step & 128 && mail.size() > before) x.receive(mail.back(), now);
    MUST(x.next() == x.expect && x.next() <= x.known() && (x.due() == x.kNever) == (x.next() == x.known()));
    MUST(x.lied || x.known() <= next);
  }
  if (x.lied) return 0;
  x.receive(end_of_session(kSession, next), now);
  for (u64 tries = 0; !x.finished(); tries++) {
    MUST(tries <= next);
    now = std::max(now, x.due());
    MUST(x.receive(ask_server(x.ask(now), 1, next, 60), now) == Receiver::Got::Used);
  }
  MUST(x.next() == next);
  return 0;
}
