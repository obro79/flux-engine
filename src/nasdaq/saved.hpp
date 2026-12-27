// What a gateway keeps on its disk, so that it needs the log only from some record on. The
// exchange forgets the start of its log, but a client may ask for message 1 all day.
//
//   the messages   One file with those of all streams, in blocks of 256 of one stream. A block
//                  goes to the end of the file when it is full, so the order of the log decides
//                  where it is. The file of the other machine has the same bytes.
//   two states     All that the gateway had in its memory after a certain record: the orders,
//                  the streams' last messages, and where in the file each block is, with a
//                  checksum. A state counts only if its record is still in the log.
//
// So a gateway begins in one of three ways, and after each it is the same as if it had read
// the log from the first record:
//   1  with its own newest good state, and reads the log from there,
//   2  with the first record, if the log still has that,
//   3  with a state of the gateway on the other machine. It copies that, and those blocks that
//      its own file lacks. Each block has to have the checksum that the state names.
// If something it needs is gone or damaged while it runs, it begins anew, and then tries 3 first.
//
// How long the log waits for a gateway is a number of bytes (--keep-mb of `safe` and `venue`).
// So one that died can not fill the disk. One that comes back too late needs the third way.
#pragma once
#include <map>
#include <optional>

#include "../venue_snapshot.hpp"
#include "edge.hpp"

namespace flux::nasdaq {
class Disk {
 public:
  virtual ~Disk() = default;
  // ---- The messages. Less than asked for: the file ends there.
  virtual std::string read(u64 at, size_t most) = 0;
  virtual void write(u64 at, std::string_view bytes) = 0;
  // ---- The states, by the number of their record, oldest first.
  virtual std::vector<u64> states() = 0;
  virtual std::string state(u64 seq, u64 from, size_t most) = 0;  // A piece of one. Empty: it is not there.
  virtual u64 size_of(u64 seq) = 0;                               // Of a state.
  // First all messages are safe, then this under its name. A kill or a power cut leaves either all
  // or nothing of it. Then all states but the two newest go.
  virtual void keep(u64 seq, std::string_view whole) = 0;
  virtual void drop(u64 seq) = 0;
};

// The file with the messages, and which blocks it has.
struct Block {
  u64 at;
  u32 size, sum;
  bool right(std::string_view bytes) const { return bytes.size() == size && crc32(bytes.data(), bytes.size()) == sum; }
};
class Tape {
  Disk& disk_;
  const u64 each_;             // Messages in a block.
  std::vector<Block> blocks_;  // From the first byte to the last one, without holes.

  class Stream : public soup::Messages {
    struct Open {
      std::string bytes;    // Each message behind its length in two bytes.
      std::vector<u32> at;  // Where each one's length is.
      size_t size(size_t from) const { return size_t(u8(bytes[from])) << 8 | u8(bytes[from + 1]); }
      std::string_view get(size_t i) const { return std::string_view(bytes).substr(at.at(i) + 2, size(at[i])); }
      void find() {
        at.clear();
        for (size_t from = 0; from + 2 <= bytes.size(); from += 2 + size(from)) at.push_back(u32(from));
      }
    };
    Tape& tape_;
    std::vector<u32> full_;  // Which blocks of the tape are its own.
    Open newest_;            // Of what is not in the file yet.
    mutable Open read_;
    mutable u64 which_ = ~u64(0);  // The one in read_.

    u64 count() const override { return full_.size() * tape_.each_ + newest_.at.size(); }
    void put(std::string_view m) override {
      newest_.at.push_back(u32(newest_.bytes.size()));
      newest_.bytes += char(m.size() >> 8), newest_.bytes += char(m.size());
      newest_.bytes += m;
      if (newest_.at.size() < tape_.each_) return;
      full_.push_back(tape_.add(newest_.bytes));
      newest_.bytes.clear(), newest_.at.clear();
    }

   public:
    Stream(std::string session, Tape& tape) : Messages(std::move(session)), tape_(tape) {}
    std::string_view at(u64 number) const override {
      if (!number || number >= next()) throw std::out_of_range("no such message");
      const u64 b = (number - 1) / tape_.each_;
      if (b < full_.size() && b != which_) {
        which_ = ~u64(0), read_.bytes = tape_.block(full_[b]);
        read_.find(), which_ = b;
      }
      return (b < full_.size() ? read_ : newest_).get((number - 1) % tape_.each_);
    }
    std::string state() const override {
      snapshot::Writer w;
      w.list(full_), w.text(newest_.bytes);
      return std::move(w.out);
    }
    void go_on(std::string_view state) override {
      snapshot::Reader r{state};
      r.list(full_), r.text(newest_.bytes), newest_.find();
    }
  };

  u32 add(std::string_view bytes) {
    disk_.write(end(), bytes);
    blocks_.push_back({end(), u32(bytes.size()), crc32(bytes.data(), bytes.size())});
    return u32(blocks_.size() - 1);
  }
  std::string block(u32 which) const {
    const Block& b = blocks_.at(which);
    std::string bytes = disk_.read(b.at, b.size);
    if (!b.right(bytes)) throw StartAgain{"messages on the disk are damaged"};
    return bytes;
  }

 public:
  explicit Tape(Disk& d, u64 each = 256) : disk_(d), each_(each) {}  // Tests want small blocks.
  u64 end() const { return blocks_.empty() ? 0 : blocks_.back().at + blocks_.back().size; }
  const std::vector<Block>& blocks() const { return blocks_; }
  Edge::Make make() {
    return [this](const std::string& session, u16) { return std::make_unique<Stream>(session, *this); };
  }
  template <class Io>
  void carry(Io& io) {
    io.list(blocks_);
  }
};

// ---- A state: a checksum of the rest, what it is, its record, the blocks, and what Edge::carry() says.
inline constexpr u64 kStateMagic = 0x32305441544e4600;  // Change it when anything in there changes, or what the gateway makes of a record.
constexpr size_t kStateHead = sizeof(u32) + sizeof(u64) + sizeof(Place);
inline std::string pack(const Place& at, Tape& tape, Edge& edge) {
  snapshot::Writer w;
  w(u32(0)), w(kStateMagic), w(at);
  tape.carry(w), edge.carry(w);
  const u32 sum = crc32(w.out.data() + sizeof sum, w.out.size() - sizeof sum);
  memcpy(w.out.data(), &sum, sizeof sum);
  return std::move(w.out);
}
struct Beginning {
  Place at;           // Of the last record that is in it.
  std::string whole;  // The state. Empty: begin with the first record.
};
// Makes the two what they were then. They have to be new.
inline void put_into(Tape& tape, Edge& edge, const Beginning& b) {
  if (b.whole.empty()) return;
  snapshot::Reader r{std::string_view(b.whole).substr(kStateHead)};
  tape.carry(r), edge.carry(r);
}
inline std::optional<Place> place_of(std::string_view front) {
  if (front.size() < kStateHead) return {};
  Place at;
  memcpy(&at, front.data() + kStateHead - sizeof at, sizeof at);
  return at;
}
inline bool good_state(std::string_view whole) {
  snapshot::Reader r{whole};
  u32 sum;
  u64 magic;
  if (whole.size() < kStateHead) return false;
  r(sum);
  if (crc32(r.in.data(), r.in.size()) != sum) return false;
  return r(magic), magic == kStateMagic;
}
inline std::vector<Block> blocks_of(std::string_view whole) {
  std::vector<Block> all;
  snapshot::Reader r{whole.substr(kStateHead)};
  return r.list(all), all;
}

// ---- What one gateway asks the other, and what it gets. The question comes back in front of
// the answer, so an old answer is known as one.
struct Question {
  u64 magic;
  u64 state;       // Which one. 0: the newest one. ~0: it is about the messages.
  u64 newer_than;  // Only for the newest one: this one was of no use.
  u64 from;        // The first byte wanted.
  bool operator==(const Question&) const = default;
};
struct AnswerHead {
  Question question;
  u64 state;  // Which one it is.
  u64 whole;  // Its size.
  u64 size;   // Bytes that follow. 0: ask again later.
};
inline constexpr u64 kGiveMagic = 0x31305649474e4600;
inline constexpr size_t kPiece = 1 << 20;

// The answer. `save` is set if a new state is needed for it: there is a newer record than in the newest one.
inline std::string give(Disk& disk, const Question& q, u64 followed, bool& save, size_t piece = kPiece) {
  AnswerHead h{q, q.state, 0, 0};
  std::string bytes_out;
  if (q.state == ~u64(0)) {
    bytes_out = disk.read(q.from, piece);
  } else {
    const auto all = disk.states();
    if (!h.state && !all.empty()) h.state = all.back();
    if (!q.state && h.state <= q.newer_than) save |= followed > h.state;
    else bytes_out = disk.state(h.state, q.from, piece), h.whole = disk.size_of(h.state);
  }
  h.size = bytes_out.size();
  return std::string(bytes(h)).append(bytes_out);
}

// Finds a way to begin. It decides, and who runs it has the clock, the log and the connection.
class Finder {
 public:
  using InLog = std::function<bool(const Place&)>;  // Can the log be read from the record after this one? Place{}: from the first.
  static constexpr i64 kPatience = 1'000'000'000;   // Without news from the other gateway for this long, our own disk is looked at again.
  static constexpr i64 kPause = 20'000'000;         // Before the same question is asked again.

  // `again`: the last life ended because something was gone or damaged.
  Finder(Disk& disk, InLog in_log, bool other, bool again) : disk_(disk), in_log_(std::move(in_log)), other_(other), again_(again), asks_(other && again) {}

  // Call this until there is one. It can take a while each time, because it reads much.
  std::optional<Beginning> find(i64 now) {
    if (!news_) news_ = now;
    if (blocks_) compare(now);
    else if (whole_ && got_.size() == whole_) look_at_state(now);
    if (copied_) return Beginning{*place_of(got_), std::move(got_)};
    if (asks_ && now - news_ < kPatience) return {};
    if (auto b = again_ ? first_record() : own()) return b;
    if (auto b = again_ ? own() : first_record()) return b;
    if (other_ && !asks_) complaint = "no way to begin on this machine. Asks the other gateway";
    if (!other_ && !said_) complaint = "the log has lost its start, and there is no state to go on from. It stays closed", said_ = true;
    asks_ = other_, news_ = now;
    return {};
  }
  // What to ask now, if anything.
  std::optional<Question> ask(i64 now) {
    if (!asks_ || now < quiet_until_ || (!blocks_ && whole_ && got_.size() == whole_)) return {};
    quiet_until_ = now + kPause;
    return asked_ = blocks_ ? Question{kGiveMagic, ~u64(0), 0, next_ < blocks_->size() ? (*blocks_)[next_].at : 0} : Question{kGiveMagic, seq_, newer_than_, got_.size()};
  }
  void hear(i64 now, std::string_view answer) {
    AnswerHead h;
    if (answer.size() < sizeof h) return;
    memcpy(&h, answer.data(), sizeof h);
    answer.remove_prefix(sizeof h);
    if (h.question != asked_ || h.size != answer.size() || h.question.magic != kGiveMagic) return;
    asked_ = {};
    if (blocks_) return take(now, h.question.from, answer);
    if (!h.size) return forget_state(newer_than_);  // It does not have it any more, or not yet.
    seq_ = h.state, whole_ = h.whole;
    got_ += answer, news_ = now, quiet_until_ = 0;
  }
  std::string complaint;  // For people. Whoever prints it clears it.
  u64 fetched = 0;        // Blocks that came from the other gateway.

 private:
  Disk& disk_;
  const InLog in_log_;
  const bool other_, again_;
  bool asks_, said_ = false, copied_ = false;
  i64 news_ = 0, quiet_until_ = 0;
  Question asked_{};
  // The state that is on its way.
  u64 seq_ = 0, newer_than_ = 0, whole_ = 0;
  std::string got_;
  i64 full_at_ = 0;
  std::optional<std::vector<Block>> blocks_;  // When it is here and of use: what the file has to have.
  size_t next_ = 0;                           // The first that was not compared yet.

  std::optional<Beginning> own() {
    const auto all = disk_.states();
    for (size_t i = all.size(); i-- > 0;) {
      const auto at = place_of(disk_.state(all[i], 0, kStateHead));
      if (!at || !in_log_(*at)) continue;
      Beginning b{*at, disk_.state(all[i], 0, ~size_t(0))};
      if (!good_state(b.whole)) continue;
      // The newer ones are of no use. They would only stand in the way of those that we save.
      for (size_t k = i + 1; k < all.size(); k++) disk_.drop(all[k]);
      return b;
    }
    return {};
  }
  std::optional<Beginning> first_record() {
    if (!in_log_({})) return {};
    for (u64 seq : disk_.states()) disk_.drop(seq);
    return Beginning{};
  }

  void forget_state(u64 newer_than) { seq_ = whole_ = 0, full_at_ = 0, got_.clear(), newer_than_ = newer_than; }
  void look_at_state(i64 now) {
    if (!full_at_ && !good_state(got_)) return forget_state(seq_);
    if (!full_at_) full_at_ = now;
    // The other gateway can be ahead of our log for a moment. Or our log begins after that record.
    if (in_log_(*place_of(got_))) return void((blocks_ = blocks_of(got_), next_ = 0));
    if (now - full_at_ > kPatience / 2) forget_state(seq_), news_ = now;
  }
  // Goes on to the first block that our file does not have. If it has all, we are done.
  void compare(i64 now) {
    for (int n = 0; n < 4096 && next_ < blocks_->size(); n++, next_++) {
      const Block& b = (*blocks_)[next_];
      if (!b.right(disk_.read(b.at, b.size))) return;
      news_ = now;
    }
    if (next_ < blocks_->size()) return;
    // One of ours that is newer was of no use, or we would not be here.
    for (u64 seq : disk_.states())
      if (seq > place_of(got_)->seq) disk_.drop(seq);
    disk_.keep(place_of(got_)->seq, got_), copied_ = true;
  }
  void take(i64 now, u64 from, std::string_view bytes) {
    for (; next_ < blocks_->size(); next_++) {
      const Block& b = (*blocks_)[next_];
      if (b.at < from || b.at + b.size > from + bytes.size()) break;
      const auto part = bytes.substr(b.at - from, b.size);
      if (!b.right(part)) return void(complaint = "the other gateway has damaged messages");
      news_ = now, quiet_until_ = 0;
      if (!b.right(disk_.read(b.at, b.size))) disk_.write(b.at, part), fetched++;
    }
  }
};
}  // namespace flux::nasdaq
