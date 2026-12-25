// The log as one copy of the pair holds it in memory: records 1, 2, 3...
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

class MemoryLog {
 public:
  u64 last() const { return log_.size(); }
  size_t bytes() const { return bytes(0, last()); }
  size_t bytes(u64 after, u64 end) const { return (end ? at(end).upto : 0) - (after ? at(after).upto : 0); }
  const Entry& at(u64 seq) const { return log_[seq - 1]; }
  u64 term_at(u64 seq) const { return seq ? at(seq).term : 0; }
  u32 sum_at(u64 seq) const { return seq ? at(seq).sum : 0; }
  u64 newest_from(NodeId client) const {
    auto i = newest_.find(client);
    return i == newest_.end() ? 0 : i->second;
  }
  void add(const EntryHead& h, std::string_view data) {
    log_.push_back({h.term, h.n, h.client, std::string(data), bytes() + sizeof(Entry) + data.size(), crc32(data.data(), data.size(), crc32(&h, sizeof h, sum_at(last())))});
    newest_[h.client] = h.n;
  }
  // Drops record `seq` and everything after it.
  void cut(u64 seq) {
    for (; last() >= seq; log_.pop_back()) newest_[log_.back().client] = log_.back().n - 1;  // It must be able to come again.
  }
  // The last record, up to `seq`, that is not newer than `term`. Terms never go
  // down along a log, so it can be searched for. Past it, two logs cannot agree.
  u64 last_at_most(u64 seq, u64 term) const {
    auto end = log_.begin() + i64(std::min(seq, last()));
    return u64(std::partition_point(log_.begin(), end, [&](const Entry& e) { return e.term <= term; }) - log_.begin());
  }
  // The records after `seq` up to `end`, as many as fit in one message. Moves `seq` past them.
  std::string batch(u64& seq, u64 end) const {
    std::string out;
    while (seq < end && out.size() < kBatch) {
      const Entry& e = at(++seq);
      add_entry(out, {e.term, e.n, e.client, u32(e.data.size())}, e.data);
    }
    return out;
  }

 private:
  std::deque<Entry> log_;
  std::map<NodeId, u64> newest_;
};
}  // namespace flux::pair
