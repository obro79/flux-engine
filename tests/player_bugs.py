"""Breaks the player, and what it needs from the exchange, one line at a time, and checks that a test notices.

    python3 tests/player_bugs.py             every bug
    python3 tests/player_bugs.py login due   only bugs whose name has one of these words

Works as safe_bugs.py does. sim_player has to notice a bug in the rules, and prints how many
runs it took and which check it was. For the program around them, one test of player.py has to.
"""

# ruff: noqa: E501  A table of source lines reads best with one line for each.
import json
import re
import shutil
import subprocess
import sys

from safe_bugs import plant

RUNS = "3000"  # Of each part of sim_player.
PLAYER, SAFE, VENUE = "day/player.hpp", "safe.hpp", "venue.hpp"
PROGRAM = "day/player.cpp"
BUGS = [
    ("a machine that lost the lead keeps its connections", SAFE, "      if (before) lost_ = true, forget_connections();\n", ""),
    ("orders are dropped while a second login is on its way", VENUE, "      if (t.coming == c.program) t.asks = 0;\n", ""),
    ("an order that finds the log full is dropped, and the next one is taken", VENUE, "    if (!put_forward(w, c)) t.at = 0;\n", "    put_forward(w, c);\n"),
    ("sends again before everybody is logged in", PLAYER, "    if (++way.in < way.traders.size()) return;\n", "    ++way.in;\n"),
    ("sends again only what comes after the break", PLAYER, "way.up = true, way.cursor = way.first;", "way.up = true, way.cursor = way.fresh;"),
    ("sends again what the exchange has", PLAYER, "        if (number_[line] <= std::max(t.taken, t.done)) continue;  // It has this one.\n", ""),
    ("sends new lines first, and then the old ones", PLAYER, "const u32 line = way.lines[way.cursor];", "const u32 line = way.lines[way.cursor < way.fresh ? way.first + way.fresh - 1 - way.cursor : way.cursor];"),
    ("goes on with a machine that is silent", PLAYER, "        if (owes(way)) leave(w, way);\n        else ask(w, way);", "        ask(w, way);"),
    ("stays with one machine", PLAYER, "    way.machine = (way.machine + 1) % config_.machines;\n", ""),
    ("believes an old leader that everything was heard", PLAYER, "    else if (r.session < newest_ && r.what == What::Welcome) leave(w, way);  // It led once, and does not know that another one does.\n", ""),
    ("does not ask at the end whether a report is missing", PLAYER, "      for (auto& each : ways_) each.at = 0, each.up = false, each.open_at = 0;", "      over_ = ways_.size();"),
    ("does not see that a report is missing", PLAYER, "    if (r.number != t.seen + 1 || r.previous != t.session) return leave(w, way);  // One is missing. After a login it comes again.\n", ""),
    ("the plan moves when a line is late", PLAYER, "        on_first_send(w, line);\n", "        on_first_send(w, line);\n        if (start_ && w.now() > due(line) + 20'000'000) start_ += w.now() - due(line);\n"),
    ("a line goes out a little early", PLAYER, "now >= not_before(way.lines[way.ready])) way.ready++;", "now + 100'000 >= not_before(way.lines[way.ready])) way.ready++;"),
    ("does not look at the clock while the exchange is gone", PLAYER, "      if (way.ready < way.lines.size()) first =", "      if (way.at && way.ready < way.lines.size()) first ="),
    ("the day begins before the standing orders are answered", PLAYER, "if (!start_ && answered_ == head_.standing) begin(w);", "if (!start_) begin(w);"),
    ("the plan is made before the exchange is there", PLAYER, "      if (!way.up) return;\n    start_", "      if (false) return;\n    start_"),
    ("listens to a connection that it has left", PLAYER, "if (from != way.at || r.magic", "if (r.magic"),
    ("a replaced order is named by its old number", PLAYER, "c.target = l.target ? number_[l.target - 1] : 0", "c.target = l.target ? number_[l.target - 1] - (l.act == u8(Act::Cancel) && number_[l.target - 1] > 1) : 0"),
    ("waits before it knocks again", PLAYER, "way.open_at = std::max(w.now(), way.opened + config_.retry);", "way.open_at = std::max(w.now(), way.opened + config_.retry) + 300'000'000;"),
    ("asks whether anybody is there, and does not mind silence", PLAYER, "way.waiting || way.asked || last_round_", "way.waiting || last_round_"),
    ("more lines on their way than allowed", PLAYER, "way.waiting >= config_.most || way.cursor == way.ready", "way.cursor == way.ready"),
    ("does not say that the exchange lost orders", PLAYER, "    if (r.order < t.done) throw", "    if (false) throw"),
    ("does not say that another program plays", PLAYER, "    if (r.why == Why::TakenOver) throw", "    if (false) throw"),
    ("does not learn from reports who led last", PLAYER, "    newest_ = std::max(newest_, r.session);\n", ""),
    ("blames the exchange for its own slow sending", PLAYER, "      if (!way.up || way.waiting >= config_.most)\n", ""),
    ("the notes hide that the player was late", PROGRAM, "notes.ready.at(line), now, __ATOMIC_RELEASE", "notes.ready.at(line), std::max<i64>(due(line), 1), __ATOMIC_RELEASE"),
    ("the notes say sent a millisecond too late", PROGRAM, "notes.sent.at(line), now, __ATOMIC_RELEASE", "notes.sent.at(line), now + 1'000'000, __ATOMIC_RELEASE"),
    ("the notes say heard too early", PROGRAM, "notes.hear(m, player.heard_at = now_ns());", "notes.hear(m, player.heard_at = now);"),
    ("the printed delay counts from when a line was sent", PROGRAM, "answer.add(heard_at - due(line));", "answer.add(heard_at - *notes.sent.at(line));"),
    ("the speed loses its fraction", PROGRAM, "config.speed = u64(speed * 1000 + 0.5);", "config.speed = u64(speed) * 1000;"),
    ("a day that was stopped looks whole", PROGRAM, "return whole ? 0 : 1;", "return 0;"),
    ("the notes lack the welcomes", PROGRAM, "        notes.hear(m, player.heard_at = now_ns());", "        player.heard_at = now_ns();\n        if (u64 n; memcpy(&n, m.data(), sizeof n), n) notes.hear(m, player.heard_at);"),
    ("blames the exchange when it stood still itself", PROGRAM, "    if (stood > 10'000'000) moved += stood;", "   "),
]  # fmt: skip


def found_outside(box):
    """What failed first in player.py, which is asked for each of its tests until one fails."""
    for test in ("alone", "frozen", "stopped", "two", "killed"):
        command = [sys.executable, box / "tests/player.py", test, "--seed", "11"]
        out = subprocess.run(command, capture_output=True, text=True).stdout
        for line in out.splitlines():
            if line.startswith("  kept "):
                shutil.rmtree(line.split()[1])
        for said in (json.loads(line) for line in out.splitlines() if line.startswith('{"test"')):
            if not said["ok"]:
                return f"{test}: {said['why']}"
    return None


def found(box):
    with subprocess.Popen(
        [box / "build/sim_player", "--runs", RUNS, "--threads", "2"],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    ) as p:
        said = ""  # The last words of a program that ends by itself.
        for line in p.stdout:
            said = line.split("what():")[1].strip() if "what():" in line else said
            if line.startswith("by hand, FAILS"):
                p.kill()
                return line.strip()
            if hit := re.search(r"^(.*?): seed (\d+) FAILS: (.*)", line):
                p.kill()  # It would go on to cut the failure down.
                return f"{hit[1]}, run {int(hit[2]):,}: {hit[3]}"
            if "crashed while" in line:
                return f"crashed: {said}"
    return None


def check(bug):
    """What noticed the bug, or nothing."""
    outside = bug[1] == PROGRAM
    box = plant(*bug, *(("player", "venue", "safe", "pair") if outside else ("sim_player",)))
    said = found_outside(box) if outside else found(box)
    shutil.rmtree(box)
    return said


def main():
    bugs = [b for b in BUGS if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    missed = 0
    for bug in bugs:
        said = check(bug)
        missed += not said
        print(f"{bug[0]}\n    {said or 'NOT FOUND'}", flush=True)
    print(f"{len(bugs) - missed} of {len(bugs)} found")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
