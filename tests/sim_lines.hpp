// What the real connections make of a message that was altered on its way, for the
// pretend network. Between the machines of a pair, and to a pair's own clients, that is
// the code that the real programs use too (src/pair_msg.hpp). Prices and questions about
// them have a checksum inside, so they arrive altered, and whoever reads them has to
// notice. An order has none of its own: TCP finds the damage and sends it again. That is
// an assumption (see venue_proto.hpp), and `guarded` is what it comes to.
#pragma once
#include "pair_msg.hpp"
#include "sim.hpp"
#include "venue_proto.hpp"

namespace flux::sim {
inline std::string framed(std::string_view m) {
  std::string out;
  return pair::add_frame(out, m), out;
}
// The real one hangs up when something is wrong, and the message is lost. It must never
// wait for the rest of a message that is already all there: then it would hear nothing more.
inline bool unframed(Sim& sim, std::string& bytes, size_t sent) {
  std::string_view m;
  std::string wrong;
  const bool whole = pair::take_frame(bytes, m, wrong);
  sim.check(whole || !wrong.empty() || bytes.size() < sent, "a wrong length is believed, and its rest is waited for");
  if (whole) bytes = std::string(m);
  return whole;
}
// An answer about prices comes over TCP too. It arrives altered, but the program has to see
// where it ends (see packet_size), and hangs up if it can not.
inline bool answered(Sim& sim, const std::string& bytes, size_t sent) {
  try {
    const size_t size = packet_size(bytes.data(), bytes.size());
    sim.check(size == bytes.size() || bytes.size() < sent, "a wrong count is believed, and its rest is waited for");
    return size == bytes.size();
  } catch (const std::invalid_argument&) {
    return false;
  }
}
inline std::string guarded(std::string_view m) {
  const u32 sum = crc32(m.data(), m.size());
  return std::string(pair::bytes_of(sum)).append(m);
}
inline bool unguarded(std::string& m) {
  u32 sum;
  if (m.size() < sizeof sum) return false;
  memcpy(&sum, m.data(), sizeof sum), m.erase(0, sizeof sum);
  return sum == crc32(m.data(), m.size());
}
}  // namespace flux::sim
