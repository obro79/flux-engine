// Nasdaq's order entry, given any bytes. The first byte picks what to try:
//   0, 1  any bytes as an OUCH message, from the client or from the exchange
//   2, 3  the same, but with the lengths and most sizes right, or few would get far
//   4, 5  any bytes on a connection to the server, or to the client
//   6     a client and a server that talk, with pauses, breaks and cuts
//
// What must hold:
//   - ouch.hpp says what the slow reader of fuzz_ouch.hpp says, and writes a good message
//     again as the same bytes
//   - what comes of a stream of bytes does not depend on where it was cut
//   - the client gets every numbered message once and in order, across any breaks
#include <algorithm>
#include <optional>

#include "fuzz_help.hpp"
#include "fuzz_ouch.hpp"
#include "nasdaq/soup.hpp"
using namespace flux;

namespace {
void ouch_bytes(bool from_client, std::string_view text) {
  const std::vector<char> exact(text.begin(), text.end());  // So that one byte too far is noticed.
  const std::string_view in(exact.data(), exact.size());
  const auto [want, skipped] = slow::check(from_client, in);
  auto run = [&](auto any) {
    MUST(ouch::read(in, any) == want);
    if (want != ouch::Read::Ok) return;
    std::visit([&](auto& m) { if constexpr (requires { m.options; }) MUST(m.options.skipped == skipped); }, any);
    std::string out;
    ouch::write(out, any);
    MUST(skipped || out == in);
    auto again = any;
    MUST(ouch::read(out, again) == ouch::Read::Ok && (skipped || again == any));
  };
  from_client ? run(ouch::Inbound{}) : run(ouch::Outbound{});
}
std::string ouch_message(Input& in, bool from_client) {
  std::vector<const slow::Message*> kinds;
  for (auto& m : slow::kMessages)
    if (m.from_client == from_client) kinds.push_back(&m);
  const slow::Message& m = *kinds[in.number() % kinds.size()];
  std::string out(1, m.type), options;
  out += in.bytes(m.fixed - 1), out.resize(m.fixed);
  if (in.left.empty()) return out;
  for (u8 left = in.number() % 32; left; left--) {
    const u8 pick = in.number(), tag = pick < 224 ? pick % 32 : in.number();
    std::string value(in.bytes(pick < 224 ? slow::option_size(tag) : in.number() % 16));
    options += char(value.size() + 1), options += char(tag), options += value;
  }
  return out += char(options.size() >> 8), out += char(options.size()), out += options;
}

// Everything that can be seen of a connection which is given these pieces.
const soup::Account kAccount{"trader", "secret"};
template <class Pieces>
std::string serve(const Pieces& pieces) {
  soup::Stream day("DAY1");
  day.add("one"), day.add("two");
  soup::Server server(kAccount, day, 0);
  std::string all;
  for (auto& p : pieces) server.receive(0, p, [&](std::string_view m) { all += std::to_string(m.size()), all += m; });
  all += '/', all += server.output();
  if (server.why() != soup::Closed::Refused) server.sent(0, server.output().size());
  server.tick(0), all += server.output();
  return all += std::to_string(int(server.why()));
}
template <class Pieces>
std::string listen(const Pieces& pieces, u64 number) {
  soup::Client client("trader", "secret");
  client.start_over(number), client.connected(0);
  std::string all;
  u64 last = 0;
  for (auto& p : pieces)
    client.receive(0, p, [&](u64 n, std::string_view m) {
      MUST(!last || n == last + 1);
      last = n, all += std::to_string(n), all += ':', all += std::to_string(m.size()), all += m;
    });
  return all + '/' + client.session() + std::to_string(client.next()) + std::to_string(int(client.why()));
}
void soup_bytes(Input& in, bool to_server) {
  const u8 cut = in.number(), start = in.number();
  std::string all;
  if (start & 1) {  // Let it in first.
    if (to_server) put(all, soup::LoginRequest{"trader", "secret", start & 2 ? "DAY1" : "", start / 4u % 4});
    else soup::put_accepted(all, "DAY1", std::max(1, start / 4 % 4));
  }
  const u64 number = start / 4u % 4;
  all += in.left;
  std::vector<std::string_view> pieces;
  std::string_view left = all;
  for (u8 n = cut; !left.empty(); n = u8(n * 5 + 1)) pieces.push_back(left.substr(0, 1 + n % 16)), left.remove_prefix(pieces.back().size());
  const std::vector<std::string_view> whole{all};
  if (to_server) MUST(serve(pieces) == serve(whole));
  else MUST(listen(pieces, number) == listen(whole, number));
}

void soup_talk(Input& in) {
  soup::Stream day("DAY1");
  soup::Client client("trader", "secret");
  std::optional<soup::Server> server;
  std::string up, down;                   // On the wire.
  std::vector<std::string> asked, heard;  // What the client sent on this connection, and all that it was told.
  size_t taken = 0;
  i64 now = 0;
  auto hang_up = [&] { client.lost(), server.reset(), up.clear(), down.clear(), asked.clear(), taken = 0; };
  auto to_server = [&](size_t n) {
    server->receive(now, std::string_view(up).substr(0, n), [&](std::string_view m) {
      MUST(taken < asked.size() && m == asked[taken]);
      taken++;
    });
    up.erase(0, n);
  };
  auto to_client = [&](size_t n) {
    client.receive(now, std::string_view(down).substr(0, n), [&](u64 number, std::string_view m) {
      heard.emplace_back(m);
      MUST(number == heard.size() && number < day.next() && m == day.at(number));
    });
    down.erase(0, n);
  };
  auto step = [&](u8 what, u8 n) {
    if (!server) server.emplace(kAccount, day, now), client.connected(now);
    switch (what % 8) {
      case 0: day.add(std::string(n, 'd')); break;
      case 1: if (std::string m(n, 'u'); client.send(m)) asked.push_back(m); break;
      case 2: now += i64(n) * 100'000'000; break;  // Up to 25 seconds.
      case 3: {
        const size_t took = std::min<size_t>(n, client.output().size());  // A socket takes what it likes.
        up += client.output().substr(0, took), client.sent(now, took);
      } break;
      case 4: {
        const size_t took = std::min<size_t>(n, server->output().size());
        down += server->output().substr(0, took), server->sent(now, took);
      } break;
      case 5: to_server(n); break;
      case 6: to_client(n); break;
      case 7: n % 4 ? n % 4 == 1 ? client.debug("c") : server->debug("s") : hang_up(); return;
    }
    client.tick(now), server->tick(now);
    if (client.should_close() || server->should_close()) hang_up();  // What was on the wire is lost with it.
  };
  while (!in.left.empty()) {
    const u8 what = in.number();
    step(what, in.number());
  }
  hang_up();
  for (int i = 0; i < 20 + int(day.next()) * 3; i++)  // In the end the line is good, and everything has to be there.
    for (u8 what = 3; what < 7; what++) step(what, 255);
  MUST(heard.size() + 1 == day.next() && client.next() == day.next());
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  Input in(data, size);
  const u8 pick = in.number() % 7;
  if (pick < 2) ouch_bytes(!pick, in.left);
  else if (pick < 4) ouch_bytes(pick == 2, ouch_message(in, pick == 2));
  else if (pick < 6) soup_bytes(in, pick == 4);
  else soup_talk(in);
  return 0;
}
