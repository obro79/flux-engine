// What the program nasdaq_gate decides, without a socket, a file or a clock.
//
//   clients  --- OUCH in SoupBinTCP --->  Gate  --- commands ---> exchange ---> its log
//   clients  <--- streams of answers ---  Gate  <--- Edge  <--- every record of the log
//   anybody  <--- ITCH in MoldUDP64 ----  Gate
//
// It knows nothing that is not from the log, so nothing it says can be untrue later: a record is
// in there only once it is final. And it can be killed at any moment. The next one goes on from
// what was saved at some record (saved.hpp), reads the log from there, and has the same streams.
//
// When clients are let in. Not before three things are so: the exchange on this machine
// leads and has let us in, we have read its log up to the mark with which it began to lead,
// and then to its end. A leader that is cut off can still believe that it leads, while the
// other one goes on. A client that comes back from there names the session and a number past
// our end. In a pair that means that we are behind, so we hang up without a word and he goes
// back to the other machine. If one of the three ends, every client is cut off, and nothing they sent goes further.
// They log in again, here or at the other machine, and send again what has no answer.
//
// A number may be used up by a message although one with a lower number got lost: OUCH allows
// that. So of what one client sent, either all before a certain point gets into the log, or it
// could never send the rest. That is why there is one connection to the exchange, in order,
// and why a loss anywhere on it ends all of them.
#pragma once
#include <deque>
#include <set>

#include "edge.hpp"
#include "mold.hpp"

namespace flux::nasdaq {
struct User {
  soup::Account login;
  std::string firm;
  bool operator==(const User& o) const { return login.user == o.login.user && login.password == o.login.password && firm == o.firm; }
};
// The file that says who and what there is. One thing on a line, and # begins a comment:
//
//   stock 1 AAPL                     The exchange's number for a stock, and its name.
//   account MEMBR1 secret 7 FRMA     User name, password, trader, firm. One account for each trader.
//   end-of-day                       When this line is there the day ends. The next one needs new folders, for the exchange too.
//
// A user name and a password have only what everybody can type: ASCII, and no space.
//
// It is read at the start and at every SIGHUP. Stocks and accounts can be added during the
// day. The log keeps the names, but never a password. If a line for an account goes or
// changes, everybody has to log in again.
//
// The log remembers an account all day, also when its line is gone. So its firm and its user name can not
// go to another trader before the next day. Its orders stay in the book: the other machine may have
// an older setup, and orders must not go because of that. Whoever wants them gone puts the line back
// with a new password, logs in, and sends a mass cancel.
struct Setup {
  std::map<u16, std::string> stocks;
  std::map<u16, User> users;
  bool end = false;

  static Setup read(std::string_view text) {
    Setup s;
    std::set<std::string> names;
    int line = 0;
    while (!text.empty()) {
      line++;
      std::string_view rest = text.substr(0, text.find('\n'));
      text.remove_prefix(std::min(text.size(), rest.size() + 1));
      rest = rest.substr(0, rest.find('#'));
      std::vector<std::string> w;
      while (true) {
        rest.remove_prefix(std::min(rest.size(), rest.find_first_not_of(" \t\r")));
        if (rest.empty()) break;
        w.emplace_back(rest.substr(0, rest.find_first_of(" \t\r")));
        rest.remove_prefix(w.back().size());
      }
      auto must = [&](bool ok, const char* what) {
        if (!ok) throw std::runtime_error("line " + std::to_string(line) + " of the setup: " + what);
      };
      auto number = [&](const std::string& t, u16 end) {
        const auto n = soup::read_number(t);
        must(n && *n && *n < end, "a number that is not there");
        return u16(*n);
      };
      if (w.empty()) continue;
      if (w[0] == "stock" && w.size() == 3) {
        must(plain(w[2], 8), "a stock has up to 8 letters, none of them small");
        must(s.stocks.emplace(number(w[1], kStocks), w[2]).second && names.insert("stock " + w[2]).second, "this stock is there twice");
      } else if (w[0] == "account" && w.size() == 5) {
        must(w[1].size() <= soup::kUser && w[2].size() <= soup::kPassword, "a user name has up to 6 letters, a password 10");
        must(printable(w[1]) && printable(w[2]), "a user name or a password with something in it that nobody can type");  // Such as a space from a web page, which is not one of ours.
        must(plain(w[4], 4), "a firm has up to 4 letters, none of them small");
        std::string low = w[1];
        for (char& c : low) c = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
        must(names.insert("firm " + w[4]).second, "a firm has one account");  // Or its orders could trade with each other. See AIQ in rules.hpp.
        must(s.users.emplace(number(w[3], kTraders), User{{w[1], w[2]}, w[4]}).second && names.insert("user " + low).second, "this trader or user is there twice");
      } else if (w[0] == "end-of-day" && w.size() == 1) {
        s.end = true;
      } else {
        must(false, "not a stock, an account or end-of-day");
      }
    }
    return s;
  }
};

class Gate {
 public:
  struct Times {
    i64 ping = 50'000'000;          // We ask the exchange this often whether it still leads.
    i64 give_up = 1'000'000'000;    // It said nothing for this long, or a command is not in the log yet.
    i64 beat = 250'000'000;         // A heartbeat on the lines when nothing else was sent. The document says about once a second.
    i64 linger = 10'000'000'000;    // From the end of the day to the end of the session, to come back for what one missed.
    soup::Times soup;
  };
  static constexpr u64 kOnTheWay = 4000;  // Commands that are not in the log yet. With more, nobody is listened to.
  static constexpr u64 kAgain = 1000;     // Messages that a new leader sends once more on the lines.
  static constexpr size_t kLongest = 512;  // Bytes. No message of OUCH with every option once is that long.
  using Send = std::function<void(std::string_view packet)>;  // On lines A and B.

  Gate(Edge::Make make, u32 orders, Times times) : edge_(std::move(make), orders), times_(times) {}

  // ---- The setup. False: everybody was cut off, because somebody's account is another one now.
  bool configure(Setup s) {
    bool same = true;
    for (auto& [trader, u] : setup_.users) {
      const auto i = s.users.find(trader);
      same &= i != s.users.end() && i->second == u;
    }
    if (!same) cut_all(), setup_.users.clear();
    setup_.users.merge(s.users);  // Leaves those that are there where they are: connections point at them.
    setup_.stocks = std::move(s.stocks), setup_.end = s.end;
    asked_ = false;
    return same;
  }

  // ---- The log.
  void follow(const Command& c, std::string_view tails) {
    edge_.follow(c, tails);
    if (from_outside(c) && edge_.newest().gate == name_ && edge_.newest().n > logged_ && edge_.newest().n <= said_) logged_ = edge_.newest().n, moved_ = now_;
  }
  // There was nothing more to read.
  void at_end(i64 now) {
    now_ = now;
    if (welcome_ && edge_.exchange() == exchange_) ready_ = true;
  }

  // ---- The exchange. `name` has to be higher than all before it on this machine.
  void exchange_opened(i64 now, i64 name) {
    now_ = now;
    cut_all();
    connected_ = true, welcome_ = ready_ = asked_ = false;
    name_ = name, said_ = logged_ = 0, heard_ = sure_ = moved_ = now;
    in_.clear(), out_.clear();
    ping(now);
  }
  void exchange_said(i64 now, std::string_view bytes_in) {
    now_ = now;
    in_ += bytes_in;
    size_t at = 0;
    for (Report r; connected_ && in_.size() - at >= sizeof r; at += sizeof r) {
      memcpy(&r, in_.data() + at, sizeof r);
      if (r.magic != kReportMagic || r.what != What::Welcome || (welcome_ && r.session != exchange_)) {
        exchange_lost();
        return;
      }
      if (!welcome_) sent_ = 0;
      welcome_ = true, exchange_ = r.session, heard_ = now, sure_ = std::max(sure_, r.program);
    }
    in_.erase(0, at);
  }
  void exchange_lost() {
    cut_all();
    connected_ = welcome_ = ready_ = false;
    in_.clear(), out_.clear();
  }
  bool connected() const { return connected_; }  // False: the connection is to be closed, and another one tried.
  std::string& to_exchange() { return out_; }    // Whoever sends it takes away what was sent.

  // ---- The clients.
  bool open() const { return ready_ && edge_.opened(); }  // Whether somebody who connects now can be let in.
  bool waits() const { return said_ > logged_; }  // For the log.
  bool listens() const { return said_ - logged_ < kOnTheWay; }
  void client_opened(u32 id, i64 now) {
    now_ = now;
    clients_.try_emplace(id, std::make_unique<soup::Server>(seats(), now, times_.soup));
  }
  void client_said(u32 id, i64 now, i64 wall, std::string_view bytes_in) {
    now_ = now;
    const auto i = clients_.find(id);
    if (i == clients_.end() || !open()) return;
    soup::Server& c = *i->second;
    const bool was_in = c.logged_in();
    c.receive(now, bytes_in, [&](std::string_view m) {
      if (ending_) return;  // Its answer would come after the end.
      const u16 trader = trader_of(c);
      Translated t;
      const std::string& firm = setup_.users.at(trader).firm;
      if (m.size() > kLongest) t.ignored = "a message that is too long";
      else t = to_command(m, trader, ouch::Firm(std::string_view(firm)), [&](const ouch::Symbol& s) { return edge_.stock(s.view()); });
      if (t.ignored) return ignored++, c.debug(std::string("ignored: ") + t.ignored);
      say(t.c, wall, m);
    });
    if (was_in || !c.logged_in()) return;
    // An account has one connection. The newest counts, because the client may not have noticed that the old one broke.
    for (auto& [other, x] : clients_)
      if (other != id && x->logged_in() && x->who() == c.who()) x->lost();
  }
  void client_closed(u32 id) { clients_.erase(id); }
  // Who has to go when there is no room for one more: whoever has been here longest without a
  // login, or is gone already. Nobody who still has to hear the end of his session. 0 if there is none.
  u32 to_make_room() const {
    for (auto& [id, c] : clients_)
      if (!c->who() || c->should_close()) return id;
    return 0;
  }
  // Null if it is gone. Whoever has the socket sends output(), calls sent(), and closes when it says so.
  soup::Server* client(u32 id) {
    const auto i = clients_.find(id);
    return i == clients_.end() ? nullptr : i->second.get();
  }

  // ---- Often: after everything above, and some times in each ping.
  // `midnight` gives the one before a time, in New York. Both in nanoseconds since 1970.
  template <class Midnight>
  void tick(i64 now, i64 wall, Midnight midnight) {
    now_ = now;
    if (connected_ && (now - heard_ > times_.give_up || (welcome_ && now - sure_ > times_.give_up) || (said_ > logged_ && now - moved_ > times_.give_up))) exchange_lost();
    if (connected_ && now - pinged_ >= times_.ping) ping(now);
    if (ready_ && !asked_) asked_ = true, ask_for_day(wall, midnight);
    if (edge_.over() && !over_at_) over_at_ = now;
    // First no more orders are taken, and those on their way get their answers. Then it ends.
    if (over_at_ && now - *over_at_ >= times_.linger) ending_ = true;
    if (ending_ && !(connected_ && waits()) && !edge_.prices().over()) {
      edge_.prices().end();
      for (auto& [trader, a] : edge_.accounts()) a.stream->end();
    }
    for (auto& [id, c] : clients_) c->tick(now);
  }
  // The prices, right after tick(). Orders and answers go first: those are one send, and this is two for each packet.
  void publish(i64 now, const Send& send) {
    if (ready_ && edge_.begun()) lines(now, send);
  }
  // Anybody may ask, and either machine answers. True if there is an answer.
  bool answer(std::string& out, std::string_view question) {
    if (!edge_.begun()) return false;
    soup::Messages& p = edge_.prices();
    return mold::answer(out, question, mold::Session(edge_.session()), 1, p.next(), [&](u64 n) { return p.at(n); });
  }

  Edge& edge() { return edge_; }
  bool of_a_pair = false;  // Another machine has the same streams, and can be further than this one.
  std::vector<std::string> take_complaints() { return std::exchange(complaints_, {}); }
  u64 ignored = 0;

 private:
  Edge edge_;
  const Times times_;
  Setup setup_;
  std::map<u32, std::unique_ptr<soup::Server>> clients_;
  std::vector<std::string> complaints_;
  i64 now_ = 0;
  bool connected_ = false, welcome_ = false, ready_ = false;
  bool asked_ = false;  // For what the setup has and the log does not.
  i64 name_ = 0, exchange_ = 0;  // Of our connection, and of the exchange's session.
  u64 said_ = 0, logged_ = 0;    // Commands on this connection, and those of them that are in the log.
  i64 heard_ = 0, sure_ = 0, moved_ = 0, pinged_ = 0;
  std::string in_, out_;
  u64 sent_ = 0;  // The next message for the lines. 0: not known yet.
  i64 beat_ = 0;
  std::optional<i64> over_at_;
  bool ending_ = false;  // The session is about to end, and nobody is listened to any more.

  void ping(i64 now) {
    Command c{};
    c.act = Act::Gate, c.id = u64(name_), c.magic = kOutsideMagic;
    out_ += bytes(c), pinged_ = now;
  }
  void say(const Command& c, i64 wall, std::string_view text) {
    if (said_ == logged_) moved_ = now_;
    out_ += with_text(c, stamped({wall, name_, ++said_}, text));
  }
  void cut_all() {
    for (auto& [id, c] : clients_) c->lost();
  }
  u16 trader_of(const soup::Server& c) const {
    for (auto& [trader, u] : setup_.users)
      if (&u.login == c.who()) return trader;
    throw std::logic_error("a client without an account");
  }
  // Those whom the log knows as the setup does.
  std::vector<soup::Seat> seats() {
    std::vector<soup::Seat> all;
    for (auto& [trader, u] : setup_.users)
      if (auto* a = edge_.find(trader); a && a->user == u.login.user && a->firm == u.firm) all.push_back({&u.login, a->stream.get(), of_a_pair});
    return all;
  }
  template <class Midnight>
  void ask_for_day(i64 wall, Midnight midnight) {
    Command c{};
    c.magic = kOutsideMagic;
    auto put = [&](Act act, std::string_view text) { c.act = act, say(c, wall, text); };
    if (edge_.over()) {
      if (!setup_.end) complaints_.push_back("the day in this log is over, and no other can begin in it. The next day needs new folders, for the exchange too");
      return;
    }
    // One of two clocks is wrong, and the log does not say which. Time does not go back, so it stands still.
    if (const i64 ahead = edge_.last() - wall; edge_.begun() && ahead > 1'000'000'000)
      complaints_.push_back("the newest message is from " + std::to_string(ahead / 1'000'000'000) + " s after what this machine's clock says. All messages have that time until the clock is there");
    if (!edge_.begun()) {
      // The name is new each time: it is the time, in microseconds, in digits from 0 to Z.
      DayText d{midnight(wall), {}, {}};
      u64 n = u64(wall / 1000);
      for (size_t i = sizeof d.session; i-- > 0; n /= 36) d.session[i] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"[n % 36];
      put(Act::Day, bytes(d));
    } else {
      put(Act::Day, "");  // It has begun. This only says what time it is, by the clock of this machine.
    }
    for (auto& [stock, name] : setup_.stocks) {
      const std::string has = edge_.name_of(stock);
      const u16 other = edge_.stock(name);
      if ((!has.empty() && has != name) || (other && other != stock)) complaints_.push_back("stock " + std::to_string(stock) + " can not be " + name + " today: the log has another name or number for it");
      else if (has.empty()) c.stock = stock, put(Act::List, name);
    }
    c.stock = 0;
    for (auto& [trader, u] : setup_.users) {
      if (auto* a = edge_.find(trader)) {
        if (a->user != u.login.user || a->firm != u.firm) complaints_.push_back("trader " + std::to_string(trader) + " can not be " + u.login.user + " today: the log has another name or firm for it");
        continue;
      }
      if (auto* a = edge_.find(u.login.user, u.firm)) {
        complaints_.push_back("trader " + std::to_string(trader) + " can not be " + u.login.user + " of " + u.firm + " today: the log has trader " + std::to_string(a->trader) + " as " + a->user + " of " + a->firm);
        continue;
      }
      if (edge_.book().waiting(trader) && !edge_.is_outside(trader)) complaints_.push_back("trader " + std::to_string(trader) + " has orders in the exchange's own format, so it can not be an account");
      c.trader = trader, put(Act::Account, soup::pad_right(u.login.user, sizeof(AccountText::user)) + soup::pad_right(u.firm, sizeof(AccountText::firm)));
    }
    c.trader = 0;
    for (auto& [trader, a] : edge_.accounts())
      if (const u32 n = edge_.book().waiting(trader); n && !setup_.users.contains(trader))
        complaints_.push_back(a.user + " is not in the setup any more, and has " + std::to_string(n) + " orders that wait. To cancel them put its line back, with a new password");
    if (!edge_.opened()) put(Act::OpenDay, "");
    if (setup_.end) put(Act::EndDay, "");
  }
  void lines(i64 now, const Send& send) {
    soup::Messages& p = edge_.prices();
    const mold::Session session(edge_.session());
    // The other machine led before, and nobody knows what was the last thing it sent. Listeners throw away what they have.
    if (!sent_) sent_ = p.next() > kAgain ? p.next() - kAgain : 1;
    while (sent_ < p.next()) {
      mold::Writer w(session, sent_);
      while (sent_ < p.next() && w.add(p.at(sent_))) sent_++;
      send(w.packet()), beat_ = now;
    }
    if (now - beat_ >= times_.beat) send(p.over() ? mold::end_of_session(session, sent_) : mold::heartbeat(session, sent_)), beat_ = now;
  }
};
}  // namespace flux::nasdaq
