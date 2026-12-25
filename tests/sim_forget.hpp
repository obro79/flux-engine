// When a disk breaks its word: what still has to hold, and from when on not all of it.
//
// A machine starts again without records, notes or votes that its disk had confirmed. It
// can not know that. Nothing is lost as long as it does not decide an election: a copy by
// winning, or any node with the only vote for the winner. For a copy that danger ends when
// the leader has filled it up and written "either" again, for the witness when it has the
// newest note and term. If it did decide one, `decided` is set, and records may be gone.
#pragma once
#include <array>
#include <functional>
#include <optional>

#include "pair.hpp"
#include "sim.hpp"

namespace flux::sim {
class Forgetful {
  using Pair = pair::Pair;
  const Sim& sim_;
  const NodeId first_;                       // Copy 0 has this number in the pretend world.
  std::function<const Pair*(NodeId)> node_;  // The one that is up now, or nullptr.

 public:
  bool decided = false;
  Forgetful(const Sim& sim, NodeId first, decltype(node_) node) : sim_(sim), first_(first), node_(std::move(node)) {}

  void forgot(NodeId i) { lacks_[i] = newest_note_; }
  // After every event.
  void look() {
    if (decided) return;
    for (NodeId i = 0; i < 3; i++)
      if (auto* p = node_(i)) {
        newest_term_ = std::max(newest_term_, p->term());
        if (p->note().newer_than(newest_note_)) newest_note_ = p->note();
      }
    for (NodeId i : {0u, 1u}) {
      auto* p = node_(i);
      const u64 leads = p && p->role() == Pair::Leader ? p->term() : 0;
      if (std::exchange(led_[i], leads) != leads && leads && by_a_forgetful_one(i, leads)) return void(decided = true);
      if (p && lacks_[i] && p->note().only == pair::kNobody && p->note().newer_than(*lacks_[i])) lacks_[i].reset();  // Filled up, says its leader.
    }
    if (auto* p = node_(2); p && lacks_[2] && p->note() == newest_note_ && p->term() == newest_term_) lacks_[2].reset();
  }

 private:
  // Did copy `i` win without a memory of its own, or without a vote of a node that has one?
  bool by_a_forgetful_one(NodeId i, u64 term) const {
    if (lacks_[i]) return true;
    auto counts = [&](NodeId v) { return !lacks_[v] && voted(v, term, i); };
    return (lacks_[1 - i] || lacks_[2]) && !counts(1 - i) && !counts(2);
  }
  // What a node has on its disk says for whom it voted.
  bool voted(NodeId voter, u64 term, NodeId who) const {
    bool did = false;
    pair::each_stored(sim_.disk(first_ + voter), [&](u64 what, std::string_view body) {
      pair::State s;
      if (what == pair::kState || what == pair::kPart) memcpy(&s, body.data(), sizeof s), did |= s.term == term && s.vote == who;
    });
    return did;
  }
  std::array<std::optional<pair::Note>, 3> lacks_;  // For each that forgot, the newest note at that time.
  pair::Note newest_note_;
  u64 newest_term_ = 0;
  std::array<u64, 2> led_{};
};
}  // namespace flux::sim
