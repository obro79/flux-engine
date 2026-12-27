"""Bugs planted in the part where the gateway and an exchange that forgets are joined. The list of nasdaq_bugs.py does not have them.

    python3 tests/nasdaq_more_bugs.py          every bug
    python3 tests/nasdaq_more_bugs.py lock     only bugs whose name has one of these words

The same way of planting. Then outside, saved and sim_nasdaq look at those in QUICK, and nasdaq_forgets.py (steps, away,
new_disk, damaged and late) at those in LIVE. What says NOT FOUND is something that no test of the gateway sees.
"""

# ruff: noqa: E501
import os
import re
import shutil
import subprocess
import sys

import nasdaq_bugs
from nasdaq_bugs import EDGE, FILES, MAIN, SAVED, plant

SNAP, SAFE_FILES = "venue_snapshot.hpp", "safe_files.hpp"
QUICK = [
    ("goes on without whether an order was immediate", EDGE, "io(l.named), io(l.ioc);", "io(l.named);"),
    ("goes on without the capacity of an order", EDGE, "io(l.side), io(l.capacity), ", "io(l.side), "),
    ("the time of the day begins anew after a start", EDGE, "io(midnight_), io(time_), ", "io(midnight_), "),
    ("a start does not know which session of the exchange it is", EDGE, "io(exchange_), ", ""),
    ("asks the other gateway only after its own ways, also when they just failed", SAVED, "asks_(other && again)", "asks_(false)"),
    ("keeps a newer state of its own beside the one it has copied", SAVED, "      if (seq > place_of(got_)->seq) disk_.drop(seq);", "      (void)seq;"),
    ("what was copied is not saved as a state of its own", SAVED, "disk_.keep(place_of(got_)->seq, got_), copied_ = true;", "copied_ = true;"),
]
LIVE = [
    ("the full log file is not on the disk before the state", MAIN, "        log.save(0, log.size(), log.fd());\n", ""),
    ("does not see that the log is another one now", MAIN, 'if (!std::filesystem::exists(log_path(dir, name, log.place().file))) throw StartAgain{"the log is another one now"};', ""),
    ("ends when the log can not be read on", MAIN, 'throw StartAgain{"the log can not be read on from here"};', "throw;"),
    ("a new gateway does not wait for the copy that is still saving", MAIN, "if (tries == 100 || stopping) throw;", "throw;"),
    ("the copy that saves keeps our sockets open", MAIN, "for (int fd : sockets) close(fd);", "(void)sockets;"),
    ("a single exchange keeps no old log for a gateway", SNAP, "if (logs) delete_logs(dir, name, std::min(kept[0].file, read), keep, step);", "if (logs) (void)keep, delete_logs(dir, name, std::min(kept[0].file, read), 0, step);"),
    ("a single exchange keeps all of the old log", SNAP, "    if (bytes <= keep) return;\n", "    if (keep || bytes <= keep) return;\n"),
    ("a machine of two keeps all of the old log", SAFE_FILES, "if (file != ~u64(0)) snapshot::delete_logs", "if (false) snapshot::delete_logs"),
    ("the folder is not synced after a state has its name", FILES, 'put_in_place(unnamed, path(seq)), step_("named");', 'std::filesystem::rename(unnamed, path(seq)), step_("named");'),
]


def live(box):
    """Each part alone, because `away` fails now and then on a busy machine, whatever the bug. Beside nasdaq_forgets.py also two of
    nasdaq_breaks.py, so that one sees whether a test could notice."""
    env, found = {**os.environ, "TMPDIR": str(box)}, []
    parts = [("nasdaq_forgets.py", x) for x in ("steps", "late", "new_disk", "damaged", "away")] + [("nasdaq_breaks.py", x) for x in ("beside", "frozen")]
    for test, part in parts:
        ran = subprocess.run([sys.executable, "-B", box / "tests" / test, part], capture_output=True, text=True, env=env)
        said = [x.strip() for x in ran.stderr.splitlines() if re.match(r"\w+(Error|Exception)\b", x) or x.lstrip().startswith("assert ")]
        if ran.returncode or "FOUND" in ran.stdout:
            found.append(f"{test} {part}: {said[-1][:200] if said else ran.stdout[:200]}")
    return "\n    ".join(found)


def main():
    missed = total = 0
    for programs, table, look in ((("sim_nasdaq", "outside", "saved"), QUICK, nasdaq_bugs.found), (("venue", "nasdaq_gate", "safe", "pair", "venue_client"), LIVE, live)):
        for bug in table:
            if sys.argv[1:] and not any(word in bug[0] for word in sys.argv[1:]):
                continue
            box = plant(programs, *bug)
            said = look(box)
            shutil.rmtree(box)
            total, missed = total + 1, missed + (not said)
            print(f"{bug[0]}\n    {said or 'NOT FOUND'}", flush=True)
    print(f"{total - missed} of {total} found")


if __name__ == "__main__":
    main()
