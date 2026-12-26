// The seam between decisions and the outside world.
//
// Code that has to survive failures is written as a Node: it is told what
// happened and says what to do. It never asks the time, opens a socket or
// touches a file itself. The real programs give it real ones. The simulator
// gives it a pretend world where time, loss and crashes follow a seed, so any
// failure it finds can be repeated exactly.
#pragma once
#include <string_view>

#include "common.hpp"

namespace flux {
using NodeId = u32;

class World {
 public:
  virtual ~World() = default;
  virtual i64 now() = 0;
  // May be lost, repeated, delayed or reordered. An altered one is lost, because the real
  // connections between machines have a checksum. (The one of a trader has only that of TCP:
  // see venue_proto.hpp.)
  virtual void send(NodeId to, std::string_view message) = 0;
  // Calls wake() at or after this time. A newer call replaces an older one.
  virtual void wake_at(i64 time) = 0;
  // Appends to this node's own storage. Survives a crash of the program. What
  // was not yet flushed is lost if the whole machine goes. If there is no room it throws,
  // perhaps with a part of the record written. A node lets that through, and the program
  // ends: it could keep no promise, and the other machine takes over.
  virtual void append(std::string_view record) = 0;
  virtual void flush() = 0;
};

class Node {
 public:
  virtual ~Node() = default;
  // Called once per life, with everything this node had stored before.
  virtual void start(World& world, std::string_view stored) = 0;
  virtual void receive(World& world, NodeId from, std::string_view message) = 0;
  virtual void wake(World& world) = 0;
};
}  // namespace flux
