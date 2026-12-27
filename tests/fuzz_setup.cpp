// Any bytes as the setup file of nasdaq_gate: the one that says which stocks and accounts there are.
//
// What must hold:
//   - it is taken, or refused with a runtime_error. The program prints that and keeps the setup from before
//   - the rules above Setup in gate.hpp, written a second time below in the slowest way, say the same about
//     every file, and read the same out of it
//   - written out as a file and read again, it is the same setup
//   - whoever is in it can log in: with his name in any case, and his password, he comes to his own stream and
//     to no other. With the password of somebody else he comes to none
//   - every name fits where it goes later: into the log, into the messages, and back out of the log
#include <optional>

#include "fuzz_help.hpp"
#include "nasdaq/gate.hpp"
using namespace flux;
using nasdaq::Setup, nasdaq::User;

namespace {
bool small(char c) { return c >= 'a' && c <= 'z'; }
char other_case(char c) { return small(c) ? char(c - 32) : c >= 'A' && c <= 'Z' ? char(c + 32) : c; }
std::string other_case(std::string s) {
  for (char& c : s) c = other_case(c);
  return s;
}
// A name of 1 to `most` signs that everybody can type.
bool name(const std::string& s, size_t most, bool may_be_small) {
  for (char c : s)
    if (c < '!' || c > '~' || (small(c) && !may_be_small)) return false;
  return !s.empty() && s.size() <= most;
}
// 1 to end - 1, in digits.
std::optional<u16> number(std::string s, u32 end) {
  for (char c : s)
    if (c < '0' || c > '9') return {};
  while (s.size() > 1 && s[0] == '0') s.erase(0, 1);
  if (s.empty() || s.size() > 5 || std::stoul(s) == 0 || std::stoul(s) >= end) return {};
  return u16(std::stoul(s));
}
// What the file says, or nothing if it has a mistake.
std::optional<Setup> slow(std::string_view text) {
  Setup s;
  std::vector<std::vector<std::string>> lines{{""}};
  bool comment = false;
  for (char c : text) {
    if (c == '\n') lines.push_back({""}), comment = false;
    else if (comment || c == '#') comment = true;
    else if (c == ' ' || c == '\t' || c == '\r') lines.back().push_back("");
    else lines.back().back() += c;
  }
  for (auto& words : lines) {
    std::erase(words, "");
    if (words.empty()) continue;
    if (words[0] == "end-of-day") {
      if (words.size() != 1) return {};
      s.end = true;
    } else if (words[0] == "stock") {
      if (words.size() != 3 || !name(words[2], 8, false)) return {};
      const auto n = number(words[1], kStocks);
      if (!n) return {};
      for (auto& [stock, called] : s.stocks)
        if (stock == *n || called == words[2]) return {};
      s.stocks[*n] = words[2];
    } else if (words[0] == "account") {
      if (words.size() != 5 || !name(words[1], 6, true) || !name(words[2], 10, true) || !name(words[4], 4, false)) return {};
      const auto n = number(words[3], kTraders);
      if (!n) return {};
      for (auto& [trader, u] : s.users) {
        bool same = u.login.user.size() == words[1].size();
        for (size_t i = 0; same && i < words[1].size(); i++) same = u.login.user[i] == words[1][i] || u.login.user[i] == other_case(words[1][i]);
        if (trader == *n || same || u.firm == words[4]) return {};
      }
      s.users[*n] = {{words[1], words[2]}, words[4]};
    } else {
      return {};
    }
  }
  return s;
}
std::string written(const Setup& s) {
  std::string out;
  for (auto& [stock, called] : s.stocks) out += "stock " + std::to_string(stock) + " " + called + "\n";
  for (auto& [trader, u] : s.users) out += "account " + u.login.user + " " + u.login.password + " " + std::to_string(trader) + " " + u.firm + "\n";
  return s.end ? out + "end-of-day\n" : out;
}
bool same(const Setup& a, const Setup& b) { return a.stocks == b.stocks && a.users == b.users && a.end == b.end; }

// Everybody logs in, to a server that has a seat for each.
void log_in(const Setup& s) {
  const soup::Stream stream("DAY");
  std::vector<soup::Seat> seats;
  for (auto& [trader, u] : s.users) seats.push_back({&u.login, &stream});
  auto come = [&](const std::string& user, const std::string& password) {
    soup::Server server(seats, 0);
    std::string out;
    soup::put(out, soup::LoginRequest{user, password, "", 1});
    server.receive(0, out, [](std::string_view) {});
    return server.logged_in() ? server.who() : nullptr;
  };
  const User* before = nullptr;
  for (auto& [trader, u] : s.users) {
    MUST(come(u.login.user, u.login.password) == &u.login && come(other_case(u.login.user), other_case(u.login.password)) == &u.login);
    if (before && !soup::same_word(before->login.password, u.login.password)) MUST(!come(before->login.user, u.login.password));
    before = &u;
  }
}
// The names go into the log, as Gate does it, and whoever follows that has the same names.
void into_the_log(const Setup& s) {
  nasdaq::Edge edge([](const std::string& session, u16) { return std::make_unique<soup::Stream>(session); }, 4);
  i64 t = 0;
  auto put = [&](Act act, u16 stock, u16 trader, std::string_view text) {
    Command c{};
    c.act = act, c.stock = stock, c.trader = trader, c.t = ++t, c.magic = kOutsideMagic;
    const std::string whole = with_text(c, nasdaq::stamped({t, 1, u64(t)}, text));
    memcpy(&c, whole.data(), sizeof c);
    edge.follow(c, std::string_view(whole).substr(sizeof c));
  };
  put(Act::Day, 0, 0, bytes(nasdaq::DayText{0, {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'}, {}}));
  for (auto& [stock, called] : s.stocks) put(Act::List, stock, 0, called);
  for (auto& [trader, u] : s.users) put(Act::Account, 0, trader, soup::pad_right(u.login.user, sizeof(nasdaq::AccountText::user)) + soup::pad_right(u.firm, sizeof(nasdaq::AccountText::firm)));
  put(Act::OpenDay, 0, 0, "");
  for (auto& [stock, called] : s.stocks) MUST(edge.name_of(stock) == called && edge.stock(called) == stock && nasdaq::Alpha<8>(called).text() == called);
  for (auto& [trader, u] : s.users) {
    const auto* a = edge.find(trader);
    MUST(a && a->user == u.login.user && a->firm == u.firm && ouch::known_firm(ouch::Firm(std::string_view(u.firm))));
  }
  MUST(edge.accounts().size() == s.users.size());
}
}  // namespace

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::string text(reinterpret_cast<const char*>(data), size);
  std::optional<Setup> got;
  try {
    got = Setup::read(text);
  } catch (const std::runtime_error&) {
  }
  const std::optional<Setup> want = slow(text);
  if (bool(got) != bool(want)) fprintf(stderr, "%s, and by the rules it is not\n", got ? "taken" : "refused");
  MUST(bool(got) == bool(want));
  if (!got) return 0;
  MUST(same(*got, *want) && same(Setup::read(written(*got)), *got));
  log_in(*got);
  into_the_log(*got);
  return 0;
}
