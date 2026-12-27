// SoupBinTCP 3.00, the layer under Nasdaq's orders: who is there, and which message is next.
//
// The server's messages are numbered from 1 in each session, and it keeps them all.
// A client that comes back after a break says which number it needs next, and goes on
// from there. So it gets each of them once. What a client sends has no number and may
// be lost in a break: the layer above has to notice and send it again.
//
// A packet is two bytes of length (big-endian, of all that follows), one byte that says
// what it is, and the rest. The numbers do not travel with the messages. Both sides count.
//
// Both sides here are state machines without a socket and without a clock:
//
//     from the socket  -> receive(now, bytes, f)   any piece of the stream, cut anywhere
//     often            -> tick(now)                after new messages, and some times a second
//     to the socket    <- output(), then sent(now, how many bytes the socket took)
//     close the socket <- should_close()
//
// Read the socket before tick(), or a program that was asleep takes its own silence for the
// other side's. f gets each message of the layer above. It may send, but not call receive().
// If it throws, call lost(): the client then asks for that message again.
//
// https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/soupbintcp.pdf
// Where that document is silent or says two things, NASDAQ-ORDERS.md has what was chosen.
#pragma once
#include <algorithm>
#include <limits>
#include <optional>
#include <vector>

#include "../common.hpp"

namespace flux::soup {
enum class Type : char {
  Debug = '+',  // Text for people, from either side at any time. Programs ignore it.
  // From the server.
  LoginAccepted = 'A', LoginRejected = 'J', SequencedData = 'S', ServerHeartbeat = 'H', EndOfSession = 'Z',
  // From the client.
  LoginRequest = 'L', UnsequencedData = 'U', ClientHeartbeat = 'R', LogoutRequest = 'O',
};
enum class Reject : char { None = 0, NotAuthorized = 'A', SessionNotAvailable = 'S' };

inline constexpr size_t kUser = 6, kPassword = 10, kSession = 10, kNumber = 20;  // Field sizes.
inline constexpr size_t kMaxMessage = 65'534;  // The length is 16 bits and counts the type too.
// We count no further than this, so a counter can not wrap round. The field has room for more.
inline constexpr u64 kMaxNumber = std::numeric_limits<i64>::max();

inline constexpr i64 kSecond = 1'000'000'000;
struct Times {
  i64 heartbeat = kSecond;     // Send something after this long.
  i64 silence = 15 * kSecond;  // Hearing nothing for this long means that the line is dead.
  i64 login = 30 * kSecond;    // How long a server waits for the login.
};

inline void put_packet(std::string& out, Type type, std::string_view rest = {}) {
  if (rest.size() > kMaxMessage) throw std::length_error("a SoupBinTCP message has at most 65534 bytes");
  const size_t n = rest.size() + 1;
  out += char(n >> 8), out += char(n), out += char(type), out += rest;
}
inline std::string pad_right(std::string_view s, size_t size) {
  if (s.size() > size) throw std::length_error("too long for its field: " + std::string(s));
  return std::string(s).append(size - s.size(), ' ');
}
inline std::string pad_left(std::string_view s, size_t size) {
  if (s.size() > size) throw std::length_error("too long for its field: " + std::string(s));
  return std::string(size - s.size(), ' ').append(s);
}
inline std::string_view trim_left(std::string_view s) {
  while (s.starts_with(' ')) s.remove_prefix(1);
  return s;
}
inline std::string_view trim(std::string_view s) {
  s = trim_left(s);
  while (s.ends_with(' ')) s.remove_suffix(1);
  return s;
}
// Digits. All numbers above kMaxNumber are read as kMaxNumber: they are past the end of any session.
inline std::optional<u64> read_number(std::string_view s) {
  u64 n = 0;
  if (s.empty()) return {};
  for (char c : s) {
    if (c < '0' || c > '9') return {};
    const u64 digit = u64(c - '0');
    n = n > (kMaxNumber - digit) / 10 ? kMaxNumber : n * 10 + digit;
  }
  return n;
}
inline bool same_word(std::string_view a, std::string_view b) {  // User names and passwords have no upper and lower case.
  auto low = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; };
  while (a.ends_with(' ')) a.remove_suffix(1);
  while (b.ends_with(' ')) b.remove_suffix(1);
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); i++)
    if (low(a[i]) != low(b[i])) return false;
  return true;
}

struct LoginRequest {
  std::string user, password, session;  // An empty session means the one that is running.
  u64 number = 1;                       // The next one wanted. 0: begin with the newest there is.
};
inline void put(std::string& out, const LoginRequest& m) {
  put_packet(out, Type::LoginRequest,
             pad_right(m.user, kUser) + pad_right(m.password, kPassword) + pad_left(m.session, kSession) + pad_left(std::to_string(m.number), kNumber));
}
inline void put_accepted(std::string& out, std::string_view session, u64 number) {
  put_packet(out, Type::LoginAccepted, pad_left(session, kSession) + pad_left(std::to_string(number), kNumber));
}

// One session: every message the server has said in it, numbered from 1. Where they are kept
// is up to whoever makes one.
class Messages {
  std::string name_;
  u64 end_ = 0;  // The number after the last one, once the session is over.

 public:
  explicit Messages(std::string name) : name_(std::move(name)) {
    if (name_.empty() || name_.size() > kSession || name_.find(' ') != std::string::npos)
      throw std::invalid_argument("a session is named by 1 to 10 letters and digits, not \"" + name_ + "\"");
  }
  virtual ~Messages() = default;
  // What is added after the end is kept, but nobody hears of it. Each gateway ends the session by
  // its own clock, and what it keeps has to be the same as what the other one keeps.
  void add(std::string_view message) {
    if (message.size() > kMaxMessage) throw std::length_error("a SoupBinTCP message has at most 65534 bytes");
    put(message);
  }
  // Nothing more will come. Whoever is logged in still gets the rest, but nobody can log in
  // any more. So call this when every client has had time to come back for what it missed.
  void end() { end_ = next(); }
  bool over() const { return end_; }
  const std::string& name() const { return name_; }
  u64 next() const { return end_ ? end_ : count() + 1; }
  virtual std::string_view at(u64 number) const = 0;  // Good until the next call of anything here.
  // What another one like this needs to go on from here. Only for a stream that is saved: see saved.hpp.
  virtual std::string state() const { throw std::logic_error("this stream can not be saved"); }
  virtual void go_on(std::string_view) { throw std::logic_error("this stream can not be saved"); }

 protected:
  virtual u64 count() const = 0;
  virtual void put(std::string_view message) = 0;
};
class Stream : public Messages {  // In memory.
  std::vector<std::string> messages_;
  u64 count() const override { return messages_.size(); }
  void put(std::string_view message) override { messages_.emplace_back(message); }

 public:
  using Messages::Messages;
  std::string_view at(u64 number) const override { return messages_.at(number - 1); }
};

enum class Closed : u8 {
  No,
  BadPacket,    // The other side sent what this side can not get at this point.
  Silent,       // It sent nothing for too long.
  NoLogin,      // It connected and never logged in.
  Refused,      // The login was refused.
  LoggedOut,    // The client asked for this.
  SessionOver,  // Everything was said.
  OtherStart,   // The server wants to start at another place than was asked. Messages are missing somewhere.
  Lost,         // The connection broke.
  Behind,       // The client knows more of this session than we have. Another server has the rest.
};

// What both sides have in common.
class Connection {
 public:
  std::string_view output() const { return out_; }
  void sent(i64 now, size_t bytes) {
    out_.erase(0, bytes);
    if (bytes) last_sent_ = now;
  }
  // Nobody needs these. So they are left out when much is waiting, or somebody who sends and never
  // reads could fill our memory with them.
  void debug(std::string_view text) {
    if (why_ == Closed::No && out_.size() < kAhead) put_packet(out_, Type::Debug, text);
  }
  void lost() { close(Closed::Lost, false); }  // The socket is gone.
  Closed why() const { return why_; }
  bool should_close() const { return why_ != Closed::No && out_.empty(); }

 protected:
  static constexpr size_t kAhead = 1 << 16;  // Waiting for the socket. A slow reader costs no more memory than this and one message.
  Times times_;
  std::string held_;  // The start of a packet whose end has not come yet. Never more than one packet.
  std::string out_;
  i64 now_ = 0, last_sent_ = 0, last_heard_ = 0, closed_at_ = 0;
  Closed why_ = Closed::No;

  explicit Connection(Times times) : times_(times) {}
  void close(Closed why, bool say_the_rest) {
    if (why_ != Closed::No) return;
    why_ = why, closed_at_ = now_;
    if (!say_the_rest) out_.clear();
  }
  template <class F>
  void packets(i64 now, std::string_view bytes, F f) {
    if (why_ != Closed::No || bytes.empty()) return;
    now_ = last_heard_ = now;
    held_ += bytes;
    size_t at = 0;
    while (why_ == Closed::No && held_.size() - at >= 2) {
      const size_t n = size_t(u8(held_[at])) << 8 | u8(held_[at + 1]);
      if (!n) {  // Not even a type. We no longer know where packets start.
        close(Closed::BadPacket, false);
        break;
      }
      if (held_.size() - at - 2 < n) break;
      f(Type(held_[at + 2]), std::string_view(held_).substr(at + 3, n - 1));
      at += 2 + n;
    }
    held_.erase(0, at);
  }
  // True if the connection goes on.
  bool still_there(i64 now) {
    now_ = now;
    if (why_ == Closed::No && now - last_heard_ >= times_.silence) close(Closed::Silent, false);
    // Last words that nobody reads must not hold the socket open for ever.
    if (why_ != Closed::No && now - closed_at_ >= times_.silence) out_.clear();
    return why_ == Closed::No;
  }
  void beat(i64 now, Type type) {
    if (out_.empty() && now - last_sent_ >= times_.heartbeat) put_packet(out_, type);
  }
};

struct Account {
  std::string user, password;
};

// Who may log in, and to what. Both must outlive the connection.
struct Seat {
  const Account* account;
  const Messages* stream;
  bool shared = false;  // Another server has the same stream, and can be further than we are.
};
// The server's end of one connection.
class Server : public Connection {
  const std::vector<Seat> seats_;
  const Seat* seat_ = nullptr;  // The one that is taken.
  i64 started_;
  u64 next_ = 0;  // The number of the next message for this client. 0: not logged in.

  void refuse(Reject why) {
    put_packet(out_, Type::LoginRejected, {reinterpret_cast<const char*>(&why), 1});
    close(Closed::Refused, true);
  }
  void login(std::string_view p) {
    if (p.size() != kUser + kPassword + kSession + kNumber) return close(Closed::BadPacket, false);
    // The document does not say on which side these two have their spaces, so both are right.
    const std::string_view session = trim(p.substr(kUser + kPassword, kSession));
    const std::optional<u64> number = read_number(trim(p.substr(kUser + kPassword + kSession)));
    const auto seat = std::find_if(seats_.begin(), seats_.end(), [&](const Seat& s) { return same_word(p.substr(0, kUser), s.account->user) && same_word(p.substr(kUser, kPassword), s.account->password); });
    if (seat == seats_.end()) return refuse(Reject::NotAuthorized);
    const Messages& stream = *seat->stream;
    if (stream.over() || (!session.empty() && session != stream.name()) || !number) return refuse(Reject::SessionNotAvailable);
    if (seat->shared && !session.empty() && *number > stream.next()) return close(Closed::Behind, false);
    // Somebody who has more than there is gets told the true next number, and can see that something was lost.
    seat_ = &*seat;
    next_ = *number ? std::min(*number, stream.next()) : std::max<u64>(stream.next() - 1, 1);
    put_accepted(out_, stream.name(), next_);
  }

 public:
  Server(std::vector<Seat> seats, i64 now, Times times = {}) : Connection(times), seats_(std::move(seats)), started_(now) { now_ = last_sent_ = last_heard_ = now; }
  Server(const Account& account, const Messages& stream, i64 now, Times times = {}) : Server(std::vector<Seat>{{&account, &stream}}, now, times) {}
  Server(const Server&) = delete;
  const Account* who() const { return seat_ ? seat_->account : nullptr; }  // Nobody before the login.
  bool logged_in() const { return next_ && why_ == Closed::No; }
  u64 next() const { return next_; }
  bool behind() const { return logged_in() && next_ < seat_->stream->next(); }  // The next tick() has more for it.

  // f(message) for each message from the client.
  template <class F>
  void receive(i64 now, std::string_view bytes, F f) {
    packets(now, bytes, [&](Type type, std::string_view p) {
      if (type == Type::Debug) return;
      if (!next_ && type == Type::LoginRequest) return login(p);
      if (next_ && type == Type::UnsequencedData) return void(f(p));
      if (next_ && type == Type::ClientHeartbeat && p.empty()) return;
      if (next_ && type == Type::LogoutRequest && p.empty()) return close(Closed::LoggedOut, false);
      close(Closed::BadPacket, false);
    });
  }
  void tick(i64 now) {
    if (why_ == Closed::No && !next_) {  // No heartbeats yet: the answer to the login has to be the first packet.
      now_ = now;
      if (now - started_ >= times_.login) close(Closed::NoLogin, false);
      return;
    }
    if (!still_there(now)) return;
    const Messages& stream = *seat_->stream;
    while (next_ < stream.next() && out_.size() < kAhead) put_packet(out_, Type::SequencedData, stream.at(next_++));
    if (stream.over() && next_ == stream.next()) {
      put_packet(out_, Type::EndOfSession);
      return close(Closed::SessionOver, true);
    }
    beat(now, Type::ServerHeartbeat);
  }
};

// The client's end. One object for all its connections, because it remembers what comes next.
class Client : public Connection {
  std::string user_, password_, session_;
  u64 next_ = 1;
  bool in_ = false, leaving_ = false;
  Reject reject_ = Reject::None;

  void accepted(std::string_view p) {
    if (p.size() != kSession + kNumber) return close(Closed::BadPacket, false);
    // Here it does: on the left, and with spaces, not with zeros. The first number of a session is 1.
    const std::string_view session = trim_left(p.substr(0, kSession)), digits = trim_left(p.substr(kSession));
    const std::optional<u64> number = read_number(digits);
    const bool text = std::all_of(session.begin(), session.end(), [](char c) { return c >= ' ' && c <= '~'; });
    if (session.empty() || session.ends_with(' ') || !text || !number || digits[0] == '0' || *number == kMaxNumber) return close(Closed::BadPacket, false);
    if ((!session_.empty() && session != session_) || (next_ && *number != next_)) return close(Closed::OtherStart, false);
    session_ = session, next_ = *number, in_ = true;
  }

 public:
  Client(std::string user, std::string password, Times times = {}) : Connection(times), user_(std::move(user)), password_(std::move(password)) {
    if (user_.size() > kUser || password_.size() > kPassword) throw std::length_error("a user name has at most 6 characters, a password 10");
    why_ = Closed::Lost;
  }
  // Forgets the session. The next login asks for the one that is running then, from this number on.
  // Needed after SessionNotAvailable and after OtherStart, and up to whoever owns this: the
  // rest of the old session may be lost, so it is not done quietly.
  void start_over(u64 number = 1) { session_.clear(), next_ = number; }

  // A new connection is there. What the last one left half said or half heard is gone.
  void connected(i64 now) {
    if (why_ == Closed::SessionOver) start_over();
    held_.clear(), out_.clear();
    why_ = Closed::No, reject_ = Reject::None, in_ = leaving_ = false;
    now_ = last_sent_ = last_heard_ = now;
    put(out_, LoginRequest{user_, password_, session_, next_});
  }
  bool logged_in() const { return in_ && why_ == Closed::No; }
  const std::string& session() const { return session_; }
  u64 next() const { return next_; }
  Reject reject() const { return reject_; }

  // False if it can not be sent now. True does not mean that it will arrive.
  bool send(std::string_view message) {
    if (!logged_in() || leaving_) return false;
    put_packet(out_, Type::UnsequencedData, message);
    return true;
  }
  void logout() {
    if (logged_in() && !std::exchange(leaving_, true)) put_packet(out_, Type::LogoutRequest);
  }
  // f(number, message) for each message from the server.
  template <class F>
  void receive(i64 now, std::string_view bytes, F f) {
    packets(now, bytes, [&](Type type, std::string_view p) {
      if (type == Type::Debug) return;
      if (!in_ && type == Type::LoginAccepted) return accepted(p);
      if (!in_ && type == Type::LoginRejected && (p == "A" || p == "S")) return reject_ = Reject(p[0]), close(Closed::Refused, false);
      if (in_ && type == Type::SequencedData) return f(next_, p), void(next_++);
      if (in_ && type == Type::ServerHeartbeat && p.empty()) return;
      if (in_ && type == Type::EndOfSession && p.empty()) return close(Closed::SessionOver, false);
      close(Closed::BadPacket, false);
    });
  }
  void tick(i64 now) {
    if (still_there(now) && in_ && !leaving_) beat(now, Type::ClientHeartbeat);
  }
};
}  // namespace flux::soup
