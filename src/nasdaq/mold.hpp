// MoldUDP64 1.00: how Nasdaq sends numbered messages to many listeners by UDP.
// https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/moldudp64.pdf
//
// Every packet starts with the same 20 bytes: session, number of its first message,
// count. Then come `count` messages, each behind its length in two bytes. A count of 0
// is a heartbeat, and 65,535 says that the session is over. Both carry the number that
// the next message has or would have. A listener that missed something sends those 20
// bytes as a question, and gets a normal packet back.
// There is no checksum. Whoever can send to the listener can lie to it.
//
// Where the document says nothing, this is what is done here:
//   - The first message of a session is number 1. (A listener can be told otherwise.)
//   - A session name is compared as all its ten bytes, spaces included. It is called "ANUM",
//     so it has to be printable. (So are the messages, which are plainly not. Those can be any bytes.)
//   - A packet with bytes left over after its last message is damaged. So is a
//     heartbeat with anything behind it. A damaged packet is not used at all.
//   - A question that can not be answered gets no answer: another session, a count of
//     0, a number not sent yet or no longer kept, or a message too large for one packet.
//     An answer without messages would be a heartbeat, and say something untrue.
//   - The document's example of a listener throws away what comes after a hole. This one
//     keeps it, so it only has to ask for the hole. It does not say when to ask, so
//     that is up to the caller.
//   - It also stops at a packet from another session. This one does not use such a
//     packet and tells the caller, or one stray packet could end it.
#pragma once
#include <map>

#include "fields.hpp"

namespace flux::mold {
using nasdaq::Alpha, nasdaq::Big;
using Session = Alpha<10>;

struct Header {  // Of a packet. A question is this and nothing more.
  Session session;
  Big<8> first;  // The number of the first message, or of the next one to come.
  Big<2> count;
};
static_assert(sizeof(Header) == 20);
inline constexpr u16 kHeartbeat = 0, kEnd = 0xFFFF;
inline constexpr u16 kMostMessages = 0xFFFE;  // One more would mean the end.
inline constexpr size_t kPacket = 1472;       // Fits one Ethernet frame. The sender may choose, up to 65,507.

inline std::string bare(const Session& s, u64 number, u16 count) { return std::string(nasdaq::raw(Header{s, number, count})); }
inline std::string heartbeat(const Session& s, u64 next) { return bare(s, next, kHeartbeat); }
inline std::string end_of_session(const Session& s, u64 next) { return bare(s, next, kEnd); }
inline std::string question(const Session& s, u64 first, u16 count) { return bare(s, first, count); }

// Fills one packet. With no message in it, it is a heartbeat.
class Writer {
  std::string out_;
  Header head_;
  size_t most_;

 public:
  Writer(const Session& s, u64 first, size_t most = kPacket) : out_(sizeof head_, 0), head_{s, first, 0}, most_(most) {}
  u16 count() const { return u16(head_.count); }
  // False if there is no room. Then nothing was added.
  bool add(std::string_view m) {
    if (m.size() > 0xFFFF || out_.size() + 2 + m.size() > most_ || count() == kMostMessages) return false;
    out_.append(nasdaq::raw(Big<2>(m.size()))).append(m);
    head_.count = count() + 1;
    return true;
  }
  const std::string& packet() {
    const std::string_view h = nasdaq::raw(head_);
    std::copy(h.begin(), h.end(), out_.begin());
    return out_;
  }
};

// True if this is one whole packet, with all the messages that it says it has.
inline bool read_header(std::string_view p, Header& h) {
  if (p.size() < sizeof h) return false;
  memcpy(&h, p.data(), sizeof h);
  p.remove_prefix(sizeof h);
  if (!nasdaq::printable({h.session.c, sizeof h.session.c})) return false;
  const u64 n = h.count == kEnd ? 0 : u64(h.count);
  if (h.first > ~u64(0) - n) return false;  // There are no such numbers.
  for (u64 i = 0; i < n; i++) {
    Big<2> size;
    if (p.size() < sizeof size) return false;
    memcpy(&size, p.data(), sizeof size);
    if (p.size() - sizeof size < size) return false;
    p.remove_prefix(sizeof size + size);
  }
  return p.empty();
}
// Calls f(number, message) for each. Only for a packet that read_header took.
template <class F>
void each_message(std::string_view p, const Header& h, F f) {
  p.remove_prefix(sizeof h);
  for (u64 n = h.first; !p.empty(); n++) {
    Big<2> size;
    memcpy(&size, p.data(), sizeof size);
    f(n, p.substr(sizeof size, size));
    p.remove_prefix(sizeof size + size);
  }
}

// Answers a question with as many of the wanted messages as fit whole into one packet
// of `most` bytes. The rest has to be asked for again. We have the messages from `oldest`
// up to, but not including, `next`, and get(number) gives one. False: no answer.
template <class Get>
bool answer(std::string& out, std::string_view asked, const Session& s, u64 oldest, u64 next, Get get, size_t most = kPacket) {
  Header h;
  if (asked.size() != sizeof h) return false;
  memcpy(&h, asked.data(), sizeof h);
  if (!(h.session == s) || h.first < oldest || h.first >= next) return false;
  Writer w(s, h.first, most);
  for (u64 n = h.first; n < next && w.count() < h.count; n++)
    if (!w.add(get(n))) break;
  out = w.packet();
  return w.count() > 0;
}

// Listens to any number of lines with the same messages, normally two. Gives each
// message once, in order, as soon as one line has brought it. It has no socket and
// no clock: the caller brings packets, from the lines and the answers alike, and
// sends what ask() returns.
class Receiver {
 public:
  enum class Got {
    Used,          // Brought at least the next message.
    Held,          // Came after a hole. Kept, if there is room.
    Old,           // Nothing new.
    Damaged,       // Not a packet. Not used.
    OtherSession,  // Not used. The document wants the listener to stop here and say so.
    AfterEnd,      // Does not go with where the session was said to end. Not used.
  };
  // With no session, the first packet decides. A hole is first left alone for
  // `patience`, as the other line may fill it. An answer may take up to `again`.
  Receiver(i64 patience, i64 again, u64 next = 1) : patience_(patience), again_(again), next_(next), known_(next) {}
  Receiver(i64 patience, i64 again, u64 next, const Session& s) : Receiver(patience, again, next) { session_ = s, any_session_ = false; }
  virtual ~Receiver() = default;
  virtual void on_message(u64 number, std::string_view m) = 0;

  Got receive(std::string_view packet, i64 now) {
    Header h;
    if (!read_header(packet, h)) return Got::Damaged;
    if (any_session_) session_ = h.session, any_session_ = false;
    if (!(h.session == session_)) return Got::OtherSession;
    const bool ends = h.count == kEnd;
    const u64 after = h.first + (ends ? 0 : u64(h.count));
    if ((ends && after < known_) || (over_ && after > known_)) return Got::AfterEnd;
    over_ |= ends;
    known_ = std::max(known_, after);
    heard_ = now;
    const u64 before = next_;
    bool held = false;
    if (!ends) each_message(packet, h, [&](u64 n, std::string_view m) {
      if (n == next_) next_++, on_message(n, m);
      else if (n > next_) held = true, hold(n, m);
    });
    while (!held_.empty() && held_.begin()->first <= next_) {
      auto first = held_.extract(held_.begin());
      held_bytes_ -= first.mapped().size();
      if (first.key() == next_) next_++, on_message(first.key(), first.mapped());
    }
    if (next_ == known_) due_ = kNever;
    else if (due_ == kNever) due_ = now + patience_, asked_ = false;
    else if (asked_ && next_ > asked_for_) due_ = now, asked_ = false;  // The answer had no room for the rest.
    return next_ > before ? Got::Used : held ? Got::Held : Got::Old;
  }

  // The time at which ask() has something to send. kNever if nothing is missing.
  static constexpr i64 kNever = INT64_MAX;
  i64 due() const { return due_; }
  // A question for the first hole, or nothing if it is not time yet.
  std::string ask(i64 now) {
    if (now < due_) return "";
    const u64 to = held_.empty() ? known_ : held_.begin()->first;
    asked_ = true, asked_for_ = next_, due_ = now + again_;
    return question(session_, next_, u16(std::min<u64>(to - next_, kMostMessages)));
  }

  u64 next() const { return next_; }    // The number that comes next.
  u64 known() const { return known_; }  // The number after the last one that we know of.
  bool finished() const { return over_ && next_ == known_; }  // The session is over and nothing is missing.
  size_t held() const { return held_.size(); }  // Messages kept from after a hole.
  i64 heard() const { return heard_; }  // When a good packet last came. Heartbeats come about once a second.
  const Session& session() const { return session_; }

 private:
  // A liar can send any number, so what is kept has a limit. The highest go first:
  // the lowest are needed soonest, and anything thrown away can be asked for.
  static constexpr size_t kMostHeld = 1 << 16, kMostHeldBytes = 1 << 22;
  void hold(u64 n, std::string_view m) {
    if (!held_.try_emplace(n, m).second) return;
    held_bytes_ += m.size();
    while (held_.size() > kMostHeld || held_bytes_ > kMostHeldBytes) {
      held_bytes_ -= std::prev(held_.end())->second.size();
      held_.erase(std::prev(held_.end()));
    }
  }

  const i64 patience_, again_;
  Session session_{""};
  bool any_session_ = true, over_ = false, asked_ = false;
  u64 next_, known_, asked_for_ = 0;
  i64 due_ = kNever, heard_ = INT64_MIN;
  std::map<u64, std::string> held_;
  size_t held_bytes_ = 0;
};
}  // namespace flux::mold
