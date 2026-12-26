"""Breaks the player, and what it needs from the exchange, one line at a time, and checks that sim_player notices.

    python3 tests/player_bugs.py             every bug
    python3 tests/player_bugs.py login due   only bugs whose name has one of these words

Works as safe_bugs.py does. Prints how many runs it took and which check it was.
"""

# ruff: noqa: E501  A table of source lines reads best with one line for each.
import re
import shutil
import subprocess
import sys

from safe_bugs import plant

RUNS = "3000"  # Of each part of sim_player.
PLAYER, SAFE, VENUE = "day/player.hpp", "safe.hpp", "venue.hpp"
BUGS = [
    ("a machine that lost the lead keeps its connections", SAFE, "      if (before) lost_ = true, forget_connections();\n", ""),
    ("orders are dropped while a second login is on its way", VENUE, "      if (t.coming == c.program) t.asks = 0;\n", ""),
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
    ("a line goes out a little early", PLAYER, "now >= not_before(way.lines[way.ready]); way.ready++)", "now + 100'000 >= not_before(way.lines[way.ready]); way.ready++)"),
    ("does not look at the clock while the exchange is gone", PLAYER, "      if (way.ready < way.lines.size()) first =", "      if (way.at && way.ready < way.lines.size()) first ="),
    ("the day begins before the standing orders are answered", PLAYER, "if (!start_ && answered_ == head_.standing) begin(w);", "if (!start_) begin(w);"),
    ("the plan is made before the exchange is there", PLAYER, "      if (!way.up) return;\n    start_", "      if (false) return;\n    start_"),
    ("listens to a connection that it has left", PLAYER, "if (from != way.at || r.magic", "if (r.magic"),
    ("a replaced order is named by its old number", PLAYER, "c.target = l.target ? number_[l.target - 1] : 0", "c.target = l.target ? number_[l.target - 1] - (l.act == u8(Act::Cancel) && number_[l.target - 1] > 1) : 0"),
]  # fmt: skip


def found(box):
    with subprocess.Popen(
        [box / "build/sim_player", "--runs", RUNS, "--threads", "2"],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    ) as p:
        for line in p.stdout:
            if line.startswith("by hand, FAILS"):
                p.kill()
                return line.strip()
            if hit := re.search(r"^(.*?): seed (\d+) FAILS: (.*)", line):
                p.kill()  # It would go on to cut the failure down.
                return f"{hit[1]}, run {int(hit[2]):,}: {hit[3]}"
            if "crashed while" in line:
                return "crashed"
    return None


def main():
    bugs = [b for b in BUGS if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])]
    missed = 0
    for bug in bugs:
        box = plant(*bug, "sim_player")
        said = found(box)
        shutil.rmtree(box)
        missed += not said
        print(f"{bug[0]}\n    {said or 'NOT FOUND'}", flush=True)
    print(f"{len(bugs) - missed} of {len(bugs)} found")
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
