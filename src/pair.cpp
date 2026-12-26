// Runs one node of a pair (or the witness) on real sockets and files.
//
//   pair --id 0 --dir d0 --listen 127.0.0.1:7100 --peers 127.0.0.1:7100,127.0.0.1:7101,127.0.0.1:7102 --new yes
//
// All decisions are in pair.hpp, and the files are in pair_files.hpp. This one moves
// bytes between machines, keeps time, and tells the operator what is going on.
#include <random>

#include "pair_net.hpp"
using namespace flux;
using pair::Journal;
using pair::Pair;

int main(int argc, char** argv) try {
  Args args(argc, argv,
            {{"id", ""}, {"dir", ""}, {"listen", ""}, {"peers", ""}, {"new", "no"}, {"rejoin", "no"}, {"beat-ms", "20"}, {"quiet-ms", "200"},
             {"flush", "disk"}, {"file-mb", "64"}, {"max-mb", "4096"}});
  stop_on_signals();
  const NodeId me = NodeId(args.num("id"));
  if (me > pair::kWitness) fail("--id is 0 or 1 for a copy, 2 for the witness");
  pair::Config config;
  config.beat = args.num("beat-ms") * 1'000'000;
  config.quiet = args.num("quiet-ms") * 1'000'000;
  config.max_bytes = size_t(args.num("max-mb")) << 20;
  const bool rejoin = args.str("rejoin") == "yes";
  std::random_device random;
  while (rejoin && !config.blank) config.blank = u64(random()) << 32 | random();
  if (rejoin && me == pair::kWitness) fail("a witness that forgot its votes may not vote again. Stop all three, check that both copies agree, and start a new pair");
  std::filesystem::create_directories(args.str("dir"));
  Journal journal(args.str("dir") + "/journal", args.str("new") == "yes" || rejoin, args.str("flush") == "disk");
  pair::Outside world(me, journal, args.str("listen"), args.str("peers"));
  Pair node(me, config);
  node.start(world, journal.stored);
  journal.stored = {};
  std::unique_ptr<LogWriter> log;
  if (const u64 file_bytes = u64(args.num("file-mb")) << 20; me != pair::kWitness) {
    pair::mend_released_log(args.str("dir"), node, file_bytes);
    log = std::make_unique<LogWriter>(args.str("dir"), 'R', file_bytes);
    node.known_released(log->seq());
  }
  fprintf(stderr, "pair %u: started in term %llu with %llu records\n", me, (unsigned long long)node.term(), (unsigned long long)node.last());

  pair::Status status;
  while (!stopping) {
    world.turn(node);
    status.look(node, config.quiet);
    if (std::string what = node.take_refusal(); !what.empty()) world.complain(what);
    while (log && log->seq() < node.released()) pair::add_released(*log, node);
    if (log) log->tidy();  // Makes the next files of R on another thread. A pause here would cost the lead.
  }
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "pair: %s\n", e.what());
  return 1;
}
