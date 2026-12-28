// A recorded Nasdaq day, for our exchange. Two things can be done with one:
//
//     gzip -dc FILE.gz | build/day check
//     gzip -dc FILE.gz | build/day cut --from 09:30 --minutes 5 --out DAY.tape
//     gzip -dc FILE.gz | build/day cut --from 09:29:50 --to 09:35 --out DAY.tape
//     gzip -dc FILE.gz | build/day cut --from 04:00 --to end --most 16000000 --out DAY.tape
//
// "check" sends the whole day straight through our matching core, without a network
// or a log, and says how many executions came out as at Nasdaq, how many did not and
// why, and how many can not be compared. It returns 1 if the file is not whole, if our
// book is not Nasdaq's at some point, if our core broke its own rule, or if there was
// nothing to judge.
//
// "cut" writes a tape of some minutes. It begins with the orders that wait at the
// start. --stocks takes "all" or a list like AAPL,MSFT. --part 2/3 takes the second of
// three parts of them, for several exchanges side by side: a stock is in the same part
// of three all day long. --traders is 2, one who only waits and one who only takes, or up
// to 240. "check --stocks FILE" lists all stocks, the busiest first, to choose from.
//
// A day can be too long for the disk. With --most LINES it becomes several tapes, DAY.tape.1 and
// so on, and with --split 09:28,16:00 a new one begins at these times too. Each begins
// with the orders that waited when the one before it ended, so together they are the day.
// If there is no room for all of them either, --only 3 writes just the third and ends after it.
//
// What comes out of a real file is Nasdaq's data too. It does not belong in this repository.
#include <cinttypes>
#include <memory>
#include <set>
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
  // Never one half without the other. The second alone looks perfect whatever Nasdaq did.
  const u64 same = day.count(Same) + day.count(SameParts) + day.count(SameOther), first = same + day.count(Ours) + day.count(Crossed), judged = same + day.count(Different);
  auto percent = [](u64 part, u64 of) { return double(part * 10'000 / of) / 100; };  // Rounded down: 100.00 only if it is so.
  if (judged) printf("Of %" PRIu64 " visible executions, %.2f%% went to the order that is first by price and then by age\n", judged, percent(first, judged));
  if (first) printf("On those %" PRIu64 ", our core picked the same order for the same shares in %.2f%%\n", first, percent(same, first));
  if (const u64 left = day.count(WhileHalted) + day.count(FarTrade)) printf("Not in these numbers: %" PRIu64 " executions in a halted stock or at a price out of our range\n", left);
  printf("Our exchange got %u lines. %" PRIu64 " of these orders had been held back at first\n", day.lines(), day.sent_later);
}
void print_difference(FILE* f, const Translator& day, const Difference& d) {
  fprintf(f, "message %" PRIu64 ", %s, %s: %c, order %" PRIu64 " (from message %" PRIu64 ") to %s %u at %s traded at %s. %s. %u before it, %u of them with a lower number. First is order %" PRIu64 " (from message %" PRIu64 ") at %s\n",
          d.message, clock_text(d.t).c_str(), day.name(d.stock).c_str(), d.type, d.order, d.born, d.side ? "sell" : "buy", d.shares, nasdaq::decimal(d.price, 4).c_str(), nasdaq::decimal(d.traded_at, 4).c_str(),
          kCauseName[d.cause], d.ahead, d.ahead_lower, d.first, d.first_born, nasdaq::decimal(d.first_price, 4).c_str());
}

void print_stocks(const std::string& path, const Translator& day) {
  std::vector<const Translator::Stock*> all;
  for (auto& s : day.stocks())
    if (!s.name.empty()) all.push_back(&s);
  std::stable_sort(all.begin(), all.end(), [](auto* a, auto* b) { return a->messages > b->messages; });
  FILE* f = fopen(path.c_str(), "w");
  if (!f) fail(path);
  fprintf(f, "stock,messages,same,different,halts\n");
  for (auto* s : all) fprintf(f, "%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n", s->name.c_str(), s->messages, s->same, s->different, s->halts);
  const bool bad = ferror(f);
  if (fclose(f) || bad) fail(path);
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
  const i64 minutes = args.num("compare-every"), step = minutes * kMinute;
  if (minutes < 0 || minutes > 1440) throw std::runtime_error("--compare-every is from 0 to 1440 minutes, and 0 is only at the end");
  i64 next = step;
  std::string_view m;
  std::string end, wrong;
  size_t most = 0;
  char last = 0;
  u64 compared = 0;
  while (wrong.empty() && (end = in.next(m)).empty()) {
    if (last == 'C') {
      wrong = "there are messages after the day's last event";
      break;
    }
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
  if (!args.str("stocks").empty()) print_stocks(args.str("stocks"), *day);
  u64 boxes = 0;
  for (int b = 0; b < kBoxes; b++) boxes += day->count(Box(b));
  printf("Messages %" PRIu64 ". Most orders waiting at once %zu, at the end %zu. Books compared %" PRIu64 " times, order by order\n", day->messages(), most, day->waiting(), compared);
  if (wrong.empty() && boxes != day->messages()) wrong = "the boxes do not add up to all messages";
  if (wrong.empty() && day->count(Ours)) wrong = "our core broke its own rule";
  if (wrong.empty() && (day->count(MovedWrong) || day->not_done)) wrong = "our core did not do as told";
  if (wrong.empty() && !(day->count(Same) + day->count(SameParts) + day->count(SameOther) + day->count(Different))) wrong = "there was no execution to judge";
  if (list && (fflush(list.get()) || ferror(list.get()))) wrong = "the list of differences could not be written";
  if (wrong.empty()) return 0;
  fflush(stdout);
  fprintf(stderr, "day: %s\n", wrong.c_str());
  return 1;
}

int run_cut(const Args& args) {
  const std::string& until = args.str("to");
  const i64 from = clock_time(args.str("from")), to = until == "end" ? INT64_MAX : until.empty() ? from + args.num("minutes") * kMinute : clock_time(until);
  if (to <= from) throw std::runtime_error("--minutes is at least 1, and --to is later than --from");
  u32 part = 0, parts = 0;
  int n = 0;
  if (const std::string& s = args.str("part"); sscanf(s.c_str(), "%u/%u%n", &part, &parts, &n) != 2 || size_t(n) != s.size() || !part || part > parts)
    throw std::runtime_error("--part is like 1/2, not \"" + s + "\"");
  std::set<std::string, std::less<>> wanted;
  std::stringstream names(args.str("stocks"));
  for (std::string name; std::getline(names, name, ',');) wanted.insert(name);
  const bool every = wanted == std::set<std::string, std::less<>>{"all"};
  if (args.str("out").empty() || wanted.empty()) throw std::runtime_error("cut needs --out FILE, and at least one stock");

  const i64 most = args.num("most");
  if (most < 0 || most > UINT32_MAX) throw std::runtime_error("--most is a number of lines, and 0 is no limit");
  std::vector<i64> splits;
  std::stringstream times(args.str("split"));
  for (std::string t; std::getline(times, t, ',');) splits.push_back(clock_time(t));
  if (!std::is_sorted(splits.begin(), splits.end())) throw std::runtime_error("the times of --split come one after another");
  const bool several = most || !splits.empty();
  const i64 only = args.num("only");
  if (only < 0 || (only && !several)) throw std::runtime_error("--only is the number of a tape, where --most or --split make several");
  u32 tapes = 0;
  std::string name;
  auto new_tape = [&]() -> std::unique_ptr<TapeWriter> {
    name = args.str("out") + (several ? "." + std::to_string(++tapes) : "");
    if (only && tapes != only) return nullptr;
    return std::make_unique<TapeWriter>(name, args.yes("made-up") ? From::MadeUp : From::Nasdaq, kTicks);
  };

  Input in(args.str("file"));
  auto tape = new_tape();
  auto day = std::make_unique<Translator>(tape.get());
  const i64 traders = args.num("traders");
  if (traders < 2 || traders > 240) throw std::runtime_error("--traders is from 2 to 240");
  day->makers = u8(traders * 5 / 6), day->takers = u8(traders - day->makers);
  u32 stocks = 0;
  std::set<std::string, std::less<>> missing = every ? decltype(wanted){} : wanted;
  day->choose = [&](u16 locate, std::string_view stock) {
    if (auto it = missing.find(stock); it != missing.end()) missing.erase(it);
    const bool yes = (every || wanted.contains(stock)) && locate % parts == part - 1;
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
  // Ends a tape. The books have to be the same here, or the next part would begin with something else than this one left.
  auto finish = [&]() -> std::string {
    if (std::string wrong = day->compare(); !wrong.empty()) throw std::runtime_error(wrong);
    if (day->count(Ours) || day->count(MovedWrong) || day->not_done) throw std::runtime_error("our core broke its own rule. Try day check");
    if (!day->lines()) throw std::runtime_error(std::to_string(stocks) + " stocks are in this part, and they give no orders in these minutes");
    if (!tape) return name + " was not asked for";
    const TapeHead head = tape->finish();
    return name + ": " + std::to_string(stocks) + " stocks, " + std::to_string(standing) + " orders wait at the start, " + std::to_string(head.lines - standing) + " lines after that, " + std::to_string(head.trades) + " expected trades";
  };
  size_t split = 0;
  std::string_view m;
  while (true) {
    if (std::string end = in.next(m); !end.empty()) {
      if (until == "end" && end == "the end") break;
      throw std::runtime_error("the file is over before " + (until == "end" ? "its end" : clock_text(to)) + ": " + end);
    }
    if (m.size() < sizeof(itch::Head)) throw std::runtime_error("a message is too short");
    itch::Head head;
    memcpy(&head, m.data(), sizeof head);
    const i64 t = i64(u64(head.time));
    if (!playing && t >= from) begin();
    if (t >= to) break;
    // Never between two messages of one time. They may be one order that came in.
    const bool time_for_it = split < splits.size() && t >= splits[split];
    if (playing && t > day->time() && (time_for_it || (most && day->lines() >= most))) {
      while (split < splits.size() && t >= splits[split]) split++;
      day->flush();
      if (day->lines() > standing) {
        printf("%s\n", finish().c_str());
        fflush(stdout);  // Who plays the parts one by one waits for this.
        if (only && tapes == only) return 0;
        tape = new_tape();
        day->go_on(tape.get()), standing = day->lines();
        if (most && standing >= most) throw std::runtime_error("more orders wait than --most allows for a whole part");
      }
    }
    day->take(m);
  }
  if (!missing.empty()) throw std::runtime_error("no stock is called " + *missing.begin());
  if (only > tapes) throw std::runtime_error("there are only " + std::to_string(tapes) + " tapes");
  const std::string last = finish();
  print_boxes(*day);
  printf("%s\n", last.c_str());
  return 0;
}
}  // namespace

int main(int argc, char** argv) try {
  const std::string what = argc > 1 ? argv[1] : "";
  if (what == "check") return run_check(Args(argc - 1, argv + 1, {{"file", "-"}, {"show", "20"}, {"differences", ""}, {"stocks", ""}, {"compare-every", "30"}}));
  if (what == "cut")
    return run_cut(Args(argc - 1, argv + 1, {{"file", "-"}, {"out", ""}, {"from", "09:30"}, {"minutes", "5"}, {"to", ""}, {"most", "0"}, {"split", ""}, {"only", "0"}, {"stocks", "all"}, {"part", "1/1"}, {"traders", "2"}, {"show", "20"}, {"made-up", "no"}}));
  fprintf(stderr, "day: check or cut. The top of src/day/day.cpp says more\n");
  return 2;
} catch (const std::exception& e) {
  fflush(stdout);
  fprintf(stderr, "day: %s\n", e.what());
  return 1;
}
