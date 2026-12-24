// The outside world for a pair: sends records, takes back what is released, and
// checks every number, every byte and every repeat.
//
// Records are made up (--rate, --count, --size) or read from a recorder's log
// (--from DIR). Delay runs from when a record was meant to be sent, so a stall
// cannot hide the records stuck behind it.
#include <deque>
#include <unordered_map>

#include "pair.hpp"
#include "shared.hpp"
#include "wire.hpp"
using namespace flux;

namespace {
constexpr u64 kWindow = 50'000;  // Records sent and not yet back.
struct Frame32 {
  u32 len, crc;
};
struct Copy {
  int port = 0, fd = -1;
  i64 retry = 0;
  std::string out;
  std::vector<char> in;
};

void push(Copy& c) {
  while (c.fd >= 0 && !c.out.empty()) {
    ssize_t n = send(c.fd, c.out.data(), c.out.size(), 0);
    if (n < 0 && (errno == EAGAIN || errno == ENOTCONN || errno == EINTR)) return;
    if (n <= 0) {
      close(c.fd), c.fd = -1;
      return;
    }
    c.out.erase(0, size_t(n));
  }
}
void frame(Copy& c, std::string_view m) {
  if (c.fd < 0 || c.out.size() > (8 << 20)) return;
  Frame32 f{u32(m.size()), crc32(m.data(), m.size())};
  c.out.append(reinterpret_cast<const char*>(&f), sizeof f).append(m);
  push(c);
}
std::string with(const pair::Msg& m) { return {reinterpret_cast<const char*>(&m), sizeof m}; }
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv,
            {{"ports", ""}, {"client", "3"}, {"rate", "10000"}, {"count", "100000"}, {"size", "200"}, {"from", ""}, {"gap-ms", "50"}, {"give-up-s", "60"}, {"digest", ""}});
  stop_on_signals();
  std::array<Copy, 2> copy;
  copy[0].port = std::stoi(args.str("ports"));
  copy[1].port = std::stoi(args.str("ports").substr(args.str("ports").find(',') + 1));
  const NodeId me = NodeId(args.num("client"));
  const u64 rate = u64(args.num("rate"));
  const bool real = !args.str("from").empty();
  u64 count = u64(args.num("count"));
  std::unique_ptr<LogReader> source;
  if (real) source = std::make_unique<LogReader>(args.str("from"), 'A');

  std::deque<std::string> waiting;  // Sent, not yet seen released.
  u64 made = 0, back = 0, seen = 0, repeats = 0, others = 0;
  std::vector<u32> proof(1);   // One checksum per number, for comparing with the logs on both machines.
  std::vector<u32> sum(1);     // What each number held the first time.
  std::vector<u64> term(1);    // And the term it was written in.
  std::unordered_map<u64, u32> speakers;  // term -> which copy released in it
  Histogram delay;
  struct Gap {
    i64 length, at;
    u64 from, to;
  };
  std::vector<Gap> gaps;
  i64 start = now_ns(), last_new = 0, asked = 0, moved = start;
  u64 last_term = 0, heard_term = 0;
  bool again = false;
  std::string filler(size_t(args.num("size")), 'x');

  auto submit = [&](u64 first, u64 end) {
    pair::Msg m{};
    m.kind = pair::Say::Submit;
    for (u64 n = first; n <= end;) {
      std::string all = with(m);
      for (; n <= end && all.size() < 256 << 10; n++) {
        auto& r = waiting[n - back - 1];
        pair::add_entry(all, {0, n, me, u32(r.size())}, r);
      }
      for (auto& c : copy) frame(c, all);
    }
  };
  auto follow = [&](bool restart) {
    pair::Msg m{};
    m.kind = pair::Say::Follow;
    m.seq = seen;
    m.yes = restart;
    for (auto& c : copy) frame(c, with(m));
  };
  auto wrong = [](const std::string& what) { errno = 0, fail("WRONG: " + what); };

  auto released = [&](std::string_view m, u32 from) {
    pair::Msg head;
    if (m.size() < sizeof head) return;
    memcpy(&head, m.data(), sizeof head);
    if (head.kind != pair::Say::Release) return;
    auto [who, first] = speakers.try_emplace(head.term, from);
    if (who->second != from) wrong("both copies released in term " + std::to_string(head.term));
    i64 now = now_ns();
    if (head.term > heard_term) heard_term = head.term, again = true;  // A new leader needs what the old one never released.
    u64 seq = head.seq - 1, before = seen;
    pair::each_entry(m.substr(sizeof head), [&](const pair::EntryHead& h, std::string_view data) {
      u32 crc = crc32(data.data(), data.size(), crc32(&h, sizeof h));
      if (++seq < sum.size()) {
        repeats++;
        if (sum[seq] != crc || term[seq] != h.term) wrong("number " + std::to_string(seq) + " came twice and differs");
        return;
      }
      if (seq != sum.size()) return;  // A hole. Ask again below.
      if (h.term < term.back()) wrong("terms went backwards");
      sum.push_back(crc);
      term.push_back(h.term);
      seen = seq;
      Rec r;
      memcpy(&r, data.data(), sizeof r);
      proof.push_back(crc32(data.data() + sizeof r, r.len, crc32(&r.src, 8)));
      if (h.client != me) return void(others++);
      if (h.n != back + 1) wrong("my record " + std::to_string(back + 1) + " is missing, got " + std::to_string(h.n));
      if (data != waiting.front()) wrong("my record " + std::to_string(h.n) + " was changed");
      waiting.pop_front();
      back++;
      if (r.sent && !real) delay.add(now - r.sent);
      moved = now;
    });
    if (seen == before) return;  // Only repeats.
    if (last_new && now - last_new > args.num("gap-ms") * 1'000'000) gaps.push_back({now - last_new, last_new - start, last_term, head.term});
    last_new = now;
    last_term = head.term;
  };

  while (!stopping && (back < count || seen == 0)) {
    i64 now = now_ns();
    for (auto& c : copy) {
      if (c.fd >= 0 || now < c.retry) continue;
      c.retry = now + 20'000'000;
      c.in.clear(), c.out.clear();
      auto to = local(c.port);
      c.fd = socket(AF_INET, SOCK_STREAM, 0);
      tune(c.fd);
      if (connect(c.fd, reinterpret_cast<sockaddr*>(&to), sizeof to) && errno != EINPROGRESS) {
        close(c.fd), c.fd = -1;
        continue;
      }
      frame(c, {reinterpret_cast<const char*>(&me), sizeof me});
    }
    // Make what is due.
    u64 before = made;
    if (real) {
      Rec r;
      const char* payload;
      while (made - back < kWindow && made < count && source->next(r, payload)) {
        waiting.emplace_back(reinterpret_cast<const char*>(&r), sizeof r).append(payload, r.len);
        made++;
      }
    } else {
      u64 due = std::min(count, u64(double(now - start) * 1e-9 * double(rate)));
      for (; made < due && made - back < kWindow; made++) {
        Rec r{};
        r.len = u32(filler.size() + std::to_string(made).size());
        r.kind = Frame;
        r.src = made + 1;
        r.sent = r.t = start + i64(double(made + 1) * 1e9 / double(rate));
        waiting.emplace_back(reinterpret_cast<const char*>(&r), sizeof r).append(filler + std::to_string(made));
      }
    }
    if (std::exchange(again, false)) before = back;
    if (made > before) submit(before + 1, made);
    if (now - asked > 50'000'000) {
      asked = now;
      // Nothing came back for a while. Someone new may lead and need them again.
      if (now - moved > 100'000'000 && made > back) submit(back + 1, std::min(made, back + 5000));
      follow(now - last_new > 50'000'000);
    }
    if (now - moved > args.num("give-up-s") * 1'000'000'000) wrong("nothing came back for too long");

    pollfd p[2];
    for (size_t i = 0; i < 2; i++) p[i] = {copy[i].fd, short(copy[i].out.empty() ? POLLIN : POLLIN | POLLOUT), 0};
    poll(p, 2, rate >= 1000 || real ? 0 : 1);
    for (u32 i = 0; i < 2; i++) {
      Copy& c = copy[i];
      if (c.fd < 0) continue;
      push(c);
      char chunk[1 << 18];
      ssize_t n;
      while ((n = recv(c.fd, chunk, sizeof chunk, 0)) > 0) c.in.insert(c.in.end(), chunk, chunk + n);
      bool gone = n == 0 || (errno != EAGAIN && errno != EINTR && errno != ENOTCONN);
      size_t at = 0;
      u64 had = seen;
      while (c.in.size() - at >= sizeof(Frame32)) {
        Frame32 f;
        memcpy(&f, c.in.data() + at, sizeof f);
        if (c.in.size() - at - sizeof f < f.len) break;
        std::string_view m(c.in.data() + at + sizeof f, f.len);
        if (crc32(m.data(), m.size()) != f.crc) wrong("damaged message");
        released(m, i);
        at += sizeof f + f.len;
      }
      c.in.erase(c.in.begin(), c.in.begin() + i64(at));
      if (seen != had) follow(false);
      if (gone) close(c.fd), c.fd = -1;
    }
  }
  if (!args.str("digest").empty()) {
    FILE* f = fopen(args.str("digest").c_str(), "wb");
    if (!f || fwrite(proof.data() + 1, 4, proof.size() - 1, f) != proof.size() - 1 || fclose(f)) fail("write digest");
  }
  std::string text;
  for (auto& g : gaps) {
    char b[160];
    snprintf(b, sizeof b, "%s{\"ms\":%.1f,\"at_ms\":%.1f,\"from_term\":%llu,\"to_term\":%llu}", text.empty() ? "" : ",", double(g.length) / 1e6,
             double(g.at) / 1e6, (unsigned long long)g.from, (unsigned long long)g.to);
    text += b;
  }
  double seconds = double(moved - start) / 1e9;
  printf("{\"sent\":%llu,\"back\":%llu,\"numbers\":%llu,\"terms\":%zu,\"repeats\":%llu,\"others\":%llu,\"seconds\":%.3f,\"per_second\":%.0f,\"delay_ns\":%s,\"gaps\":[%s]}\n",
         (unsigned long long)made, (unsigned long long)back, (unsigned long long)seen, speakers.size(), (unsigned long long)repeats,
         (unsigned long long)others, seconds, double(back) / seconds, delay.json().c_str(), text.c_str());
  return back < made;
} catch (const std::exception& e) {
  fprintf(stderr, "pair_load: %s\n", e.what());
  return 1;
}
