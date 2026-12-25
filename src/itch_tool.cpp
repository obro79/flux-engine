// Reads one of Nasdaq's day files, as src/nasdaq/itch.hpp describes them, and counts what is in it:
//
//     gzip -dc FILE.gz | build/itch_tool
//     build/itch_tool --file FILE [--strict yes]
//
// It follows every order. At the first message that is wrong or does not fit the
// book it stops, says where, and returns 1. What only looks odd is listed at the
// end. With --strict yes it stops at that too.
#include <cinttypes>

#include "nasdaq/itch_day.hpp"
#include "wire.hpp"
using namespace flux;

namespace {
constexpr std::pair<char, const char*> kNames[] = {
    {'S', "system event"}, {'R', "stock directory"}, {'H', "trading action"}, {'Y', "short sale restriction"},
    {'L', "participant position"}, {'V', "breaker levels"}, {'W', "breaker status"}, {'K', "IPO quoting period"},
    {'J', "auction collar"}, {'h', "operational halt"}, {'A', "order added"}, {'F', "order added, with a name"},
    {'E', "order executed"}, {'C', "order executed at another price"}, {'X', "order cancelled in part"}, {'D', "order deleted"},
    {'U', "order replaced"}, {'P', "hidden trade"}, {'Q', "cross"}, {'B', "trade broken"},
    {'I', "imbalance"}, {'N', "retail interest"}, {'O', "direct listing"}};

void print(const itch::Day& day) {
  auto line = [](const char* what, u64 orders, u64 shares) { printf("%-32s %12" PRIu64 " %16" PRIu64 "\n", what, orders, shares); };
  for (auto [type, name] : kNames)
    if (day.count(type)) printf("%c %-30s %12" PRIu64 "\n", type, name, day.count(type));
  const auto& s = day.shares();
  auto n = [&](char type) { return day.count(type); };
  printf("%-32s %12s %16s\n", "", "messages", "shares");
  line("added, replacements included", n('A') + n('F') + n('U'), s.added);
  line("executed", n('E') + n('C'), s.executed);
  line("cancelled", n('X'), s.cancelled);
  line("deleted", n('D'), s.deleted);
  line("replaced", n('U'), s.replaced);
  line("hidden", n('P'), s.hidden);
  line("crossed", n('Q'), s.crossed);
  line("broken", n('B'), s.broken);
  printf("%-32s %12zu %16" PRIu64 "\n", "orders left on the book", day.orders().size(), day.left());
  // As the document asks: what a cross tells again is not counted twice.
  printf("%-32s %12s %16" PRIu64 "\n", "volume", "", s.executed - s.not_printed + s.hidden + s.crossed - s.broken);
  printf("%-32s %12zu\n", "stocks", day.stocks());
}
}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv, {{"file", "-"}, {"strict", "no"}});
  const std::string& path = args.str("file");
  FILE* f = path == "-" ? stdin : fopen(path.c_str(), "rb");
  if (!f) fail(path);
  itch::FileReader file(f);
  itch::Day day;
  std::string_view m;
  std::string wrong;
  auto got = file.next(m);
  for (; got == file.Message; got = file.next(m)) {
    wrong = day.take(m);
    if (wrong.empty() && args.yes("strict") && !day.odd().empty()) wrong = day.odd().begin()->first;
    if (!wrong.empty()) break;
  }
  u64 number = day.messages();
  if (got != file.Message) {
    number++;
    if (got == file.Cut) wrong = "the file ends in the middle of a message";
    if (got == file.AfterEnd) wrong = "there is more after the end mark";
    if (got == file.End) wrong = day.finish();
  }
  if (file.packed()) wrong = "this file is still packed. Use: gzip -dc FILE | itch_tool";
  print(day);
  for (auto& [what, odd] : day.odd()) printf("odd: %s, %" PRIu64 " times, first in message %" PRIu64 "\n", what.c_str(), odd.count, odd.first);
  if (wrong.empty()) return 0;
  fflush(stdout);
  fprintf(stderr, "itch_tool: message %" PRIu64 ", at byte %" PRIu64 ": %s\n", number, file.place(), wrong.c_str());
  return 1;
} catch (const std::exception& e) {
  fprintf(stderr, "itch_tool: %s\n", e.what());
  return 1;
}
