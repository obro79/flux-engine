// The log as one copy of the pair holds it in memory: records 1, 2, 3... Or, once a
// snapshot covers the first of them, only those after that.
#pragma once
#include <algorithm>
#include <deque>
#include <map>

#include "pair_msg.hpp"

namespace flux::pair {
struct Entry {
  u64 term, n;
  NodeId client;
  std::string data;
  size_t upto;  // Bytes of memory that this record and all before it take.
  u32 sum;      // A checksum of this record and all before it.
};
inline constexpr u64 kForgotten = ~u64(0);

class MemoryLog {
 public:
  u64 begin() const { return begin_; }  // The last record that is forgotten, or 0. Its term and `sum` are still known.
  u64 last() const { return begin_ + log_.size(); }
  size_t bytes() const { return bytes(begin_, last()); }
  size_t bytes(u64 after, u64 end) const { return upto(end) - upto(after); }
  const Entry& at(u64 seq) const { return log_[seq - begin_ - 1]; }
  u64 term_at(u64 seq) const {  // Also of one that is forgotten.
    if (seq > begin_) return at(seq).term;
    if (seq == begin_) return begin_term_;
    const auto after = std::partition_point(reigns_.begin(), reigns_.end(), [&](const Reign& r) { return r.first <= seq; });
    return after == reigns_.begin() ? 0 : std::prev(after)->term;
  }
  u32 sum_at(u64 seq) const { return seq == begin_ ? begin_sum_ : at(seq).sum; }
  bool has(u64 seq, u64 term) const { return seq >= begin_ && had(seq, term); }
  bool had(u64 seq, u64 term) const { return seq <= last() && term_at(seq) == term; }  // Has it, or has forgotten it.
  u64 newest_from(NodeId client) const {
    auto i = newest_.find(client);
    return i == newest_.end() ? 0 : i->second;
  }
  void add(const EntryHead& h, std::string_view data) {
    log_.push_back({h.term, h.n, h.client, std::string(data), upto(last()) + sizeof(Entry) + data.size(), crc32(data.data(), data.size(), crc32(&h, sizeof h, sum_at(last())))});
    newest_[h.client] = h.n;
    if (reigns_.empty() || reigns_.back().term != h.term) reigns_.push_back({h.term, last(), sum_at(last()), 0});
  }
  // Drops record `seq` and everything after it.
  void cut(u64 seq) {
    if (seq <= begin_) throw std::logic_error("asked to cut a record that a snapshot covers");
    for (; last() >= seq; log_.pop_back()) newest_[log_.back().client] = log_.back().n - 1;  // It must be able to come again.
    while (!reigns_.empty() && reigns_.back().first > last()) reigns_.pop_back();
  }
  // Drops the records up to `seq` from the front.
  void forget(u64 seq) {
    for (; begin_ < seq; begin_++, log_.pop_front()) {
      const Entry& e = log_.front();
      begin_term_ = e.term, begin_sum_ = e.sum, begin_upto_ = e.upto, begin_newest_[e.client] = e.n;
    }
  }
  // Forgets everything, and goes on after record `seq`.
  void begin_at(u64 seq, u64 term, u32 sum, const std::vector<Newest>& clients, const std::vector<Reign>& reigns) {
    log_.clear(), newest_.clear(), reigns_ = reigns;
    begin_ = seq, begin_term_ = term, begin_sum_ = sum, begin_upto_ = 0;
    for (auto& c : clients) newest_[c.client] = c.n;
    begin_newest_ = newest_;
  }
  std::vector<Reign> reigns_to(u64 seq) const { return up_to(reigns_, seq); }
  // Whether a log with these reigns has the same records as this one up to `seq`.
  bool same_to(u64 seq, const std::vector<Reign>& reigns) const { return up_to(reigns_, seq) == up_to(reigns, seq); }
  // The newest record of each client up to `seq`. Counted from the end of the log that is nearer.
  std::vector<Newest> newest_at(u64 seq) const {
    auto then = seq - begin_ < last() - seq ? begin_newest_ : newest_;
    if (seq - begin_ < last() - seq)
      for (u64 i = begin_ + 1; i <= seq; i++) then[at(i).client] = at(i).n;
    else
      for (u64 i = last(); i > seq; i--) then[at(i).client] = at(i).n - 1;
    std::vector<Newest> all;
    for (auto& [client, n] : then)
      if (n) all.push_back({n, client, 0});
    return all;
  }
  // The last record, up to `seq`, that is not newer than `term`. Terms never go
  // down along a log, so it can be searched for. Past it, two logs cannot agree.
  // kForgotten if that is further back than this log goes.
  u64 last_at_most(u64 seq, u64 term) const {
    if (seq < begin_ || term < begin_term_) return kForgotten;
    auto end = log_.begin() + i64(std::min(seq, last()) - begin_);
    return begin_ + u64(std::partition_point(log_.begin(), end, [&](const Entry& e) { return e.term <= term; }) - log_.begin());
  }
  // The records after `seq` up to `end`, as many as fit in one message. Moves `seq` past them.
  std::string batch(u64& seq, u64 end) const {
    std::string out;
    while (seq < end && out.size() < kBatch) add_to(out, ++seq);
    return out;
  }
  void add_to(std::string& out, u64 seq) const {
    const Entry& e = at(seq);
    add_entry(out, {e.term, e.n, e.client, u32(e.data.size())}, e.data);
  }

 private:
  static std::vector<Reign> up_to(std::vector<Reign> all, u64 seq) {
    while (!all.empty() && all.back().first > seq) all.pop_back();
    return all;
  }
  size_t upto(u64 seq) const { return seq == begin_ ? begin_upto_ : at(seq).upto; }
  std::deque<Entry> log_;
  std::vector<Reign> reigns_;  // Since record 1. A few for each takeover, so they are never forgotten.
  std::map<NodeId, u64> newest_, begin_newest_;  // At the end of the log, and at its begin.
  u64 begin_ = 0, begin_term_ = 0;
  u32 begin_sum_ = 0;
  size_t begin_upto_ = 0;
};
}  // namespace flux::pair
