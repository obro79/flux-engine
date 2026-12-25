// A recorded Nasdaq day, for our exchange. Two things can be done with one:
//
//     gzip -dc FILE.gz | build/day check
//     gzip -dc FILE.gz | build/day cut --from 09:30 --minutes 5 --out DAY.tape
//
// "check" sends the whole day straight through our matching core, without a network
// or a log, and says how many executions came out as at Nasdaq, how many did not and
// why, and how many can not be compared. It returns 1 if the file is not whole, if our
// book is not Nasdaq's at some point, or if our core broke its own rule.
//
// "cut" writes a tape of some minutes. It begins with the orders that wait at the
// start. --stocks takes "all" or a list like AAPL,MSFT. --part 2/3 takes the second of
// three parts of them, for several exchanges side by side: a stock is in the same part
// of three all day long.
//
// What comes out of a real file is Nasdaq's data too. It does not belong in this repository.
#include <cinttypes>
#include <memory>
#include <sstream>

#include "../wire.hpp"
#include "translate.hpp"
using namespace flux;
using namespace flux::day;

namespace {
constexpr i64 kSecond = 1'000'000'000, kMinute = 60 * kSecond;

std::string clock_text(i64 t) {
  char s[40];
  snprintf(s, sizeof s, "%02d:%02d:%02d.%09d", int(t / kMinute / 60), int(t / kMinute % 60), int(t / kSecond % 60), int(t % kSecond));
  return s;
}
i64 clock_time(const std::string& s) {
  int h = 0, m = 0, sec = 0, n = 0;
  if ((sscanf(s.c_str(), "%d:%d%n", &h, &m, &n) != 2 || size_t(n) != s.size()) && (sscanf(s.c_str(), "%d:%d:%d%n", &h, &m, &sec, &n) != 3 || size_t(n) != s.size()))
    throw std::runtime_error("a time is like 09:30 or 09:30:15, not \"" + s + "\"");
  if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 59) throw std::runtime_error("there is no time " + s);
  return ((h * 60 + m) * 60 + sec) * kSecond;
}

struct Input {
  FILE* file;
  itch::FileReader reader;
  explicit Input(const std::string& path) : file(path == "-" ? stdin : fopen(path.c_str(), "rb")), reader(file) {
    if (!file) fail(path);
  }
  // Why there is no next message, or empty if there is one.
  std::string next(std::string_view& m) {
    const auto got = reader.next(m);
    if (reader.packed()) return "this file is still packed. Use: gzip -dc FILE | day ...";
    if (got == reader.Cut) return "the file ends in the middle of a message";
    if (got == reader.AfterEnd) return "there is more after the end mark";
    return got == reader.End ? "the end" : "";
  }
};

void print_boxes(const Translator& day) {
  u64 all = 0;
  auto line = [&](Box b) {
    std::string letters;
    for (char c : std::string_view("AFECXDUPQBHhSRYLVWKJINO"))
      if (u64 n = day.count(b, c)) letters += std::string(" ") + c + " " + std::to_string(n);
    printf("  %-52s %12" PRIu64 "  %s\n", kBoxName[b], day.count(b), letters.c_str());
    all += day.count(b);
  };
  auto lines = [&](const char* title, int from, int to) {
    printf("%s\n", title);
    for (int b = from; b <= to; b++) line(Box(b));
  };
  lines("Executions of visible orders, judged:", Same, Different);
  for (int c = 1; c < kCauses; c++)
    if (day.count(Cause(c))) printf("    %-68s %12" PRIu64 "\n", kCauseName[size_t(c)], day.count(Cause(c)));
  lines("Trades that can not be compared:", Hidden, FarTrade);
  lines("Orders that came, changed or went:", Moved, Far);
  lines("The rest:", Halts, Notices);
  printf("%-54s %12" PRIu64 "\n", "All boxes together", all);
  const u64 different = day.count(Different), judged = day.count(Same) + day.count(SameParts) + day.count(SameOther) + different;
  // Rounded down: 100.00% is only printed when it is so.
  if (judged) printf("The same in %.2f%% of the %" PRIu64 " that were judged\n", double((judged - different) * 10'000 / judged) / 100, judged);
  printf("Our exchange got %u lines. Of these %" PRIu64 " were held back at first, and %" PRIu64 " put our book right after a difference\n", day.lines(), day.sent_later, day.repairs);
}
void print_difference(FILE* f, const Translator& day, const Difference& d) {
  fprintf(f, "message %" PRIu64 ", %s, %s: %c, order %" PRIu64 " (from message %" PRIu64 ") to %s %u at %s traded at %s. %s. %u before it, %u of them with a lower number. First is order %" PRIu64 " (from message %" PRIu64 ") at %s\n",
          d.message, clock_text(d.t).c_str(), day.name(d.stock).c_str(), d.type, d.order, d.born, d.side ? "sell" : "buy", d.shares, nasdaq::decimal(d.price, 4).c_str(), nasdaq::decimal(d.traded_at, 4).c_str(),
          kCauseName[d.cause], d.ahead, d.ahead_lower, d.first, d.first_born, nasdaq::decimal(d.first_price, 4).c_str());
}

int run_check(const Args& args) {
  Input in(args.str("file"));
  auto day = std::make_unique<Translator>();
  const std::string& path = args.str("differences");
  std::unique_ptr<FILE, int (*)(FILE*)> list(path.empty() ? nullptr : fopen(path.c_str(), "w"), [](FILE* f) { return f ? fclose(f) : 0; });
  if (!path.empty() && !list) fail(path);
  i64 show = args.num("show");
  day->different = [&](const Difference& d) {
    if (show-- > 0) print_difference(stdout, *day, d);
    if (list) print_difference(list.get(), *day, d);
  };
  day->start();
  const i64 step = args.num("compare-every") * kMinute;
  i64 next = step;
  std::string_view m;
  std::string end, wrong;
  size_t most = 0;
  char last = 0;
  u64 compared = 0;
  while (wrong.empty() && (end = in.next(m)).empty()) {
    if (m[0] == 'S' && m.size() == sizeof(itch::SystemEvent)) last = m.back();
    day->take(m);
    most = std::max(most, day->waiting());
    if (step && day->time() >= next) {
      wrong = day->compare(), compared++;
      if (!wrong.empty()) wrong = "at " + clock_text(day->time()) + " " + wrong;
      while (next <= day->time()) next += step;
    }
  }
  if (wrong.empty()) wrong = day->compare(), compared++;
  if (wrong.empty() && end != "the end") wrong = end;
  if (wrong.empty() && last != 'C') wrong = "the day ends without its last event";
  print_boxes(*day);
  u64 boxes = 0;
  for (int b = 0; b < kBoxes; b++) boxes += day->count(Box(b));
  printf("Messages %" PRIu64 ". Most orders waiting at once %zu, at the end %zu. Books compared %" PRIu64 " times, order by order\n", day->messages(), most, day->waiting(), compared);
  if (wrong.empty() && boxes != day->messages()) wrong = "the boxes do not add up to all messages";
  if (wrong.empty() && day->count(Ours)) wrong = "our core broke its own rule";
  if (wrong.empty() && day->count(MovedWrong)) wrong = "our core did not do as told";
  if (wrong.empty()) return 0;
  fflush(stdout);
  fprintf(stderr, "day: %s\n", wrong.c_str());
  return 1;
}

int run_cut(const Args& args) {
  const i64 from = clock_time(args.str("from")), to = from + args.num("minutes") * kMinute;
  if (to <= from) throw std::runtime_error("--minutes is at least 1");
  u32 part = 0, parts = 0;
  int n = 0;
  if (const std::string& s = args.str("part"); sscanf(s.c_str(), "%u/%u%n", &part, &parts, &n) != 2 || size_t(n) != s.size() || !part || part > parts)
    throw std::runtime_error("--part is like 1/2, not \"" + s + "\"");
  std::set<std::string, std::less<>> wanted;
  std::stringstream names(args.str("stocks"));
  for (std::string name; std::getline(names, name, ',');) wanted.insert(name);
  const bool every = wanted == std::set<std::string, std::less<>>{"all"};
  if (args.str("out").empty() || wanted.empty()) throw std::runtime_error("cut needs --out FILE, and at least one stock");

  Input in(args.str("file"));
  TapeWriter tape(args.str("out"), args.yes("made-up") ? From::MadeUp : From::Nasdaq, kTicks);
  auto day = std::make_unique<Translator>(&tape);
  u32 stocks = 0;
  std::set<std::string, std::less<>> missing = every ? decltype(wanted){} : wanted;
  day->choose = [&](u16 locate, std::string_view name) {
    if (auto it = missing.find(name); it != missing.end()) missing.erase(it);
    const bool yes = (every || wanted.contains(name)) && locate % parts == part - 1;
    stocks += yes;
    return yes;
  };
  i64 show = args.num("show");
  day->different = [&](const Difference& d) {
    if (show-- > 0) print_difference(stdout, *day, d);
  };
  bool playing = false;
  u32 standing = 0;
  auto begin = [&] { day->start(), playing = true, standing = day->lines(); };
  std::string_view m;
  while (true) {
    if (std::string end = in.next(m); !end.empty()) throw std::runtime_error("the file is over before " + clock_text(to) + ": " + end);
    if (m.size() < sizeof(itch::Head)) throw std::runtime_error("a message is too short");
    itch::Head head;
    memcpy(&head, m.data(), sizeof head);
    const i64 t = i64(u64(head.time));
    if (!playing && t >= from) begin();
    if (t >= to) break;
    day->take(m);
  }
  if (std::string wrong = day->compare(); !wrong.empty()) throw std::runtime_error(wrong);
  if (!missing.empty()) throw std::runtime_error("no stock is called " + *missing.begin());
  if (day->count(Ours) || day->count(MovedWrong)) throw std::runtime_error("our core broke its own rule. Try day check");
  const TapeHead head = tape.finish();
  print_boxes(*day);
  printf("%s: %u stocks, %u orders wait at the start, %" PRIu64 " lines after that, %" PRIu64 " expected trades\n", args.str("out").c_str(), stocks, standing, head.lines - standing, head.trades);
  if (day->count(Different)) printf("An exchange that does everything right trades otherwise than this tape expects %" PRIu64 " times\n", day->count(Different));
  return 0;
}
}  // namespace

int main(int argc, char** argv) try {
  const std::string what = argc > 1 ? argv[1] : "";
  if (what == "check") return run_check(Args(argc - 1, argv + 1, {{"file", "-"}, {"show", "20"}, {"differences", ""}, {"compare-every", "30"}}));
  if (what == "cut")
    return run_cut(Args(argc - 1, argv + 1, {{"file", "-"}, {"out", ""}, {"from", "09:30"}, {"minutes", "5"}, {"stocks", "all"}, {"part", "1/1"}, {"show", "20"}, {"made-up", "no"}}));
  fprintf(stderr, "day: check or cut. The top of src/day/day.cpp says more\n");
  return 2;
} catch (const std::exception& e) {
  fflush(stdout);
  fprintf(stderr, "day: %s\n", e.what());
  return 1;
}
