// The shape of every OUCH 5.0 message, typed in a second time from the document, and a
// slow reader that goes by it. The tests and the fuzzer hold ouch.hpp against this.
#pragma once
#include <set>
#include <string_view>
#include <vector>

#include "nasdaq/ouch.hpp"

namespace slow {
struct Message {
  bool from_client;
  char type;
  size_t fixed;       // Bytes before the length of the options.
  char options;       // '-' none, '+' their length is always there, '?' it may be left out.
  std::set<int> tag;  // The options that belong on it.
};
inline const std::vector<Message> kMessages{
    {true, 'O', 45, '+', {2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 15, 16, 17, 24, 25, 26, 28, 29, 30}},
    {true, 'U', 38, '+', {3, 5, 6, 12, 15, 16, 17, 13, 7, 9, 10, 11, 25, 26, 28, 27, 29, 30}},
    {true, 'X', 9, '?', {28}},
    {true, 'M', 10, '?', {28, 25, 26}},
    {true, 'C', 17, '+', {27, 24, 28}},
    {true, 'D', 9, '+', {28}},
    {true, 'E', 9, '+', {28}},
    {true, 'Q', 1, '?', {28}},
    {false, 'S', 10, '-', {}},
    {false, 'A', 62, '+', {2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 24, 25, 28, 29, 30}},
    {false, 'U', 66, '+', {2, 3, 5, 6, 12, 15, 16, 17, 18, 28, 29, 30}},
    {false, 'C', 18, '?', {28}},
    {false, 'D', 32, '?', {28}},
    {false, 'E', 34, '+', {28}},
    {false, 'B', 36, '?', {28}},
    {false, 'J', 29, '?', {28}},
    {false, 'P', 13, '?', {28}},
    {false, 'I', 13, '?', {28}},
    {false, 'T', 30, '?', {28}},
    {false, 'M', 18, '?', {28, 25, 26}},
    {false, 'R', 14, '+', {22, 23, 1, 28}},
    {false, 'X', 25, '+', {27, 24, 28}},
    {false, 'G', 17, '+', {28}},
    {false, 'K', 17, '+', {28}},
    {false, 'Q', 13, '?', {28}},
};
// The size of each option's value, by number. 0: there is no such option.
inline constexpr size_t kSize[31] = {0, 8, 4, 4, 1, 4, 1, 4, 0, 8, 1, 4, 1, 4, 4, 4, 1, 1, 1, 0, 0, 0, 4, 8, 2, 1, 4, 1, 1, 1, 2};
inline size_t option_size(int tag) { return tag < 31 ? kSize[tag] : 0; }

inline const Message* find(bool from_client, char type) {
  for (auto& m : kMessages)
    if (m.from_client == from_client && m.type == type) return &m;
  return nullptr;
}
// What read() should say about these bytes, and how many options it should have skipped.
inline std::pair<flux::ouch::Read, int> check(bool from_client, std::string_view in) {
  using enum flux::ouch::Read;
  if (in.empty()) return {TooShort, 0};
  const Message* m = find(from_client, in[0]);
  if (!m) return {UnknownType, 0};
  if (in.size() < m->fixed) return {TooShort, 0};
  std::vector<int> b;
  for (char c : in.substr(m->fixed)) b.push_back(static_cast<unsigned char>(c));
  if (m->options == '-') return {b.empty() ? Ok : TooLong, 0};
  if (b.empty() && m->options == '?') return {Ok, 0};
  if (b.size() < 2) return {TooShort, 0};
  if (size_t(b[0] * 256 + b[1]) != b.size() - 2) return {BadAppendage, 0};
  std::vector<std::pair<int, size_t>> all;
  size_t at = 2;
  while (at < b.size()) {
    if (b[at] < 1 || at + 1 + size_t(b[at]) > b.size()) return {BadAppendage, 0};
    all.push_back({b[at + 1], size_t(b[at] - 1)}), at += 1 + size_t(b[at]);
  }
  std::set<int> seen;
  flux::ouch::Read first = Ok;
  int skipped = 0;
  for (auto [tag, size] : all) {
    flux::ouch::Read bad = Ok;
    if (!m->tag.contains(tag)) from_client ? void(bad = UnknownOption) : void(skipped++);
    else if (size != option_size(tag)) bad = BadOption;
    else if (!seen.insert(tag).second) bad = RepeatedOption;
    if (first == Ok) first = bad;
  }
  return {first, skipped};
}
}  // namespace slow
