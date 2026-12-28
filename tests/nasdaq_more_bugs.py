"""Bugs planted in the part where the gateway and an exchange that forgets are joined. The list of nasdaq_bugs.py does not have them.

    python3 tests/nasdaq_more_bugs.py          every bug, about 40 minutes
    python3 tests/nasdaq_more_bugs.py lock     only bugs whose name has one of these words
    python3 tests/nasdaq_more_bugs.py --long   what the long tests say about those in LIVE. Hours

The same way of planting. Then outside, saved and sim_nasdaq look at those in QUICK. Those in LIVE have the name of the test
that has to notice in front: saved, shelf, or one of nasdaq_joined.py or nasdaq_breaks.py. Only that one is asked, so it notices for its own reason
and not because something else was slow. What says NOT FOUND is something that no test of the gateway sees.
"""

# ruff: noqa: E501
import os
import re
import shutil
import subprocess
import sys

import nasdaq_bugs
from nasdaq_bugs import EDGE, FILES, MAIN, SAVED, plant

SNAP, SAFE_FILES, VENUE_MAIN, SAFE_MAIN = "venue_snapshot.hpp", "safe_files.hpp", "venue.cpp", "safe.cpp"
REAL = "venue", "nasdaq_gate", "safe", "pair", "venue_client"
# "Goes on without whether an order was immediate", io(l.ioc) in Edge::carry(), was in this list. It changes nothing that anybody can
# see, so no test can notice it. Only why an order was canceled with nothing more to trade depends on it, and that happens in the record
# that brought the order, where it is set just before. After that record the order has traded, is canceled, or was not immediate.
QUICK = [
    ("goes on without the capacity of an order", EDGE, "io(l.side), io(l.capacity), ", "io(l.side), "),
    ("the time of the day begins anew after a start", EDGE, "io(midnight_), io(time_), ", "io(midnight_), "),
    ("a start does not know which session of the exchange it is", EDGE, "io(exchange_), ", ""),
    ("asks the other gateway only after its own ways, also when they just failed", SAVED, "asks_(other && again)", "asks_(false)"),
    ("keeps a newer state of its own beside the one it has copied", SAVED, "      if (seq > place_of(got_)->seq) disk_.drop(seq);", "      (void)seq;"),
    ("does not look at its start whether messages are gone", SAVED, "!again_ && lacks_messages()", "false && lacks_messages()"),
    ("notices that messages are gone, and asks nobody", SAVED, "again_ = true, asks_ = other_, complaint", "again_ = true, complaint"),
    ("what was copied is not saved as a state of its own", SAVED, "disk_.keep(place_of(got_)->seq, got_), copied_ = true;", "copied_ = true;"),
]
LIVE = [
    ("saved", "the full log file is not on the disk before the state", MAIN, "        log.save(0, log.size(), log.fd());\n", ""),
    ("another", "does not see that the log is another one now", MAIN, 'if (!std::filesystem::exists(log_path(dir, name, log.place().file))) throw StartAgain{"the log is another one now"};', ""),
    ("gap", "ends when the log can not be read on", MAIN, 'throw StartAgain{"the log can not be read on from here"};', "throw;"),
    ("saves", "a new gateway does not wait for the copy that is still saving", MAIN, "if (tries == most || stopping) throw;", "throw;"),
    ("busy_disk", "a new gateway waits only five seconds for the copy that is still saving", MAIN, 'lock("nasdaq_gate", INT_MAX)', 'lock("nasdaq_gate", 100)'),
    ("rested", "takes the time until the next save for time that saving took", MAIN, "    saver.look(now_ns());\n", ""),
    ("saved", "nobody gets an answer from a gateway that waits for one", MAIN, "      else giver.look(disk);", "      else (void)giver;"),
    ("shelf", "what R has before the snapshot goes when it is written again", "pair_files.hpp", "leads = true, front.assign", "front.assign"),
    ("saves", "the copy that saves keeps our sockets open", MAIN, "for (int fd : sockets) close(fd);", "(void)sockets;"),
    ("room", "a single exchange keeps no old log for a gateway", SNAP, "if (logs) delete_logs(dir, name, std::min(kept[0].file, read), keep,", "if (logs) (void)keep, delete_logs(dir, name, std::min(kept[0].file, read), 0,"),
    ("room", "a single exchange keeps all of the old log", SNAP, "    if (bytes <= keep) return;\n", "    if (keep || bytes <= keep) return;\n"),
    ("shelf", "a machine of two keeps all of the old log", SAFE_FILES, "if (file != ~u64(0)) snapshot::delete_logs", "if (false) snapshot::delete_logs"),
    ("saved", "the folder is not synced after a state has its name", FILES, 'put_in_place(unnamed, path(seq)), step_("named");', 'std::filesystem::rename(unnamed, path(seq)), step_("named");'),
    ("saved", "nobody may order while a copy saves", MAIN, "waitpid(copy_, nullptr, WNOHANG)", "waitpid(copy_, nullptr, 0)"),
    ("saved", "the next life begins while the copy of the last one still saves", MAIN, "    if (copy_ > 0) waitpid(copy_, nullptr, 0);\n", ""),
    ("saved", "saves all the time when saving is slow", MAIN, "std::max(began_ + every_, now + (now - began_))", "began_ + every_"),
    ("saved", "a state is saved although its log file is gone", MAIN, 'if (!log) throw std::runtime_error("the log file is gone");\n        log.save(', "if (log) log.save("),
    ("saved", "a log whose start is a hole counts as whole", MAIN, "if (!at.seq) return map_log(log_path(dir, name, 1)).word(0);", "if (!at.seq) return bool(map_log(log_path(dir, name, 1)));"),
    ("saved", "a state of a record that is gone ends the gateway", MAIN, "  } catch (const std::exception&) {\n    return false;", "  } catch (const std::exception&) {\n    throw;"),
    ("saved", "waits for ever for another gateway that hangs", MAIN, " || now_ns() - heard > 1'000'000'000) return false;", ") return false;"),
    ("saved", "asks again on a line that has failed", MAIN, "if (!fine) link = Socket(), in.clear();", "if (!fine) in.clear();"),
    ("saved", "believes any size that the other gateway names", MAIN, "fine = h.size <= nasdaq::kPiece;", "fine = true;"),
    ("saved", "a line that hangs keeps the other gateway out", MAIN, "const int fd = knocks ? accept", "const int fd = knocks && link.fd < 0 ? accept"),
    ("saved", "the end of a question is lost if it comes in two parts", "nasdaq/saved.hpp", "    in += bytes_in;", "    if (!bytes_in.empty()) in = bytes_in;"),
    ("saved", "an unfinished state from before is mixed into the next", FILES, "const File f(unnamed, O_RDWR | O_CREAT | O_TRUNC);", "const File f(unnamed, O_RDWR | O_CREAT);"),
    ("saved", "the state is saved while the thread still owes messages", FILES, "behind_.finish(), sync_disk", "sync_disk"),
    ("saved", "the copy that saves does not write what the thread owes", FILES, "      for (const Piece& p : waiting_) put(p.at, p.bytes);\n", ""),
    ("saved", "what the thread owes is not read from memory", FILES, "return waits ? *waits : piece(", "return (void)waits, piece("),
    ("saved", "of two messages for one place the older one is read", FILES, "i = waiting_.rbegin(); i != waiting_.rend()", "i = waiting_.begin(); i != waiting_.end()"),
    ("saved", "a part of what the thread owes is read before it is there", FILES, "return finish(), nullptr;", "return nullptr;"),
    ("saved", "a write counts as done before it is", FILES, """        try {
          put(at, together);
        } catch (const std::exception&) {
          bad_ = errno ? errno : EIO;
        }
        if (!bad_) done_ += i - first;
""", """        done_ += i - first;
        try {
          put(at, together);
        } catch (const std::exception&) {
          bad_ = errno ? errno : EIO;
        }
"""),
    ("saved", "at the end the thread leaves what it owes", FILES, "if (todo_.empty()) return;", "if (over_) return;"),
    ("saved", "nobody hears that the thread could not write", FILES, 'if (const int why = bad_) errno = why, fail("write messages");', ""),
    ("saved", "more and more waits for a slow disk", FILES, "    if (size_ > kMost) finish();\n", ""),
    ("saved", "what is written still counts as waiting", FILES, "size_ -= waiting_.front().bytes.size(), waiting_.pop_front();", "waiting_.pop_front();"),
    ("saved", "a write goes behind the one before, wherever it belongs", FILES, "now[i]->at == at + together.size() && ", ""),
    ("saved", "--store memory still empties the cache of the drive", MAIN, '  forced = args.str("store") == "disk";\n', ""),
    ("saved", "whoever says nothing about --store gets memory", MAIN, '{"store", "disk"}', '{"store", "memory"}'),
    ("saved", "rests on states that --store memory left in the cache of the drive", FILES, "    sync_disk(File(dir, O_RDONLY).fd);", "    //"),
    ("saved", "gives the state of no use again when a newer one is wanted", SAVED, "if (!q.state && h.state <= q.newer_than)", "if (!q.state && h.state < q.newer_than)"),
    ("saves", "two copies save at the same time", MAIN, "if (!saver.may(now_ns())) return;", "(void)saver.may(now_ns());"),
    ("saves", "the copy holds the lines of the clients", MAIN, "for (auto& [id, s] : clients) sockets.push_back(s.fd);", ""),
    ("saves", "the copy holds the line to the other gateway", MAIN, "prices.socket(1), giver.door.fd, giver.link.fd, exchange.fd};", "prices.socket(1), giver.door.fd, exchange.fd};"),
    ("unsaved", "forces the new log file onto the disk and not the full one", MAIN, "save(before, before.file);", "save(before, log.place().file);"),
    ("asked", "saves again and again after the other gateway asked once", MAIN, "sockets), giver.save = false;", "sockets);"),
    ("asked", "a state for the other gateway waits for the end of a log file", MAIN, "if (giver.save) save(log.place(), 0);", ""),
    ("hole", "goes back to its own state after it was of no use", MAIN, "for (bool again = false;; again = true) try {", "for (bool again = false;;) try {"),
    ("room", "one file more of the log stays than was asked for", SNAP, "    if (bytes <= keep) return;\n", "    if (bytes <= keep + size) return;\n"),
    ("room", "a single exchange takes the megabytes for kilobytes", VENUE_MAIN, 'u64(args.num("keep-mb")) << 20', 'u64(args.num("keep-mb")) << 10'),
    ("room_two", "a machine of two takes the megabytes for kilobytes", SAFE_MAIN, 'u64(a.num("keep-mb")) << 20', 'u64(a.num("keep-mb")) << 10'),
]


def said(ran):
    all = [x.strip() for x in ran.stderr.splitlines() if re.match(r"\w+(Error|Exception)\b", x) or x.lstrip().startswith("assert ")]
    return all[-1] if all else (ran.stdout + ran.stderr).strip()[-200:]


def joined(who, box):
    """Asks only the test that has to notice."""
    if who in ("saved", "shelf"):
        says = nasdaq_bugs.noticed(box, who)
        return says and f"{who}: {says}"
    test = "nasdaq_breaks.py" if who == "busy_disk" else "nasdaq_joined.py"
    ran = subprocess.run([sys.executable, "-B", box / "tests" / test, who], capture_output=True, text=True, env={**os.environ, "TMPDIR": str(box)}, timeout=600)
    return ran.returncode and f"{test} {who}: {said(ran)}"


def live(box):
    """Each part alone, because `away` fails now and then on a busy machine, whatever the bug. Beside nasdaq_forgets.py also two of
    nasdaq_breaks.py, so that one sees whether a test could notice."""
    env, found = {**os.environ, "TMPDIR": str(box)}, []
    parts = [("nasdaq_forgets.py", x) for x in ("steps", "late", "new_disk", "damaged", "away")] + [("nasdaq_breaks.py", x) for x in ("beside", "frozen")]
    for test, part in parts:
        ran = subprocess.run([sys.executable, "-B", box / "tests" / test, part], capture_output=True, text=True, env=env)
        if ran.returncode or "FOUND" in ran.stdout:
            found.append(f"{test} {part}: {said(ran)[:200]}")
    return "\n    ".join(found)


def main():
    words, long = [w for w in sys.argv[1:] if w != "--long"], "--long" in sys.argv
    missed = total = 0
    for bug in ([] if long else [("", *b) for b in QUICK]) + LIVE:
        who, name = bug[:2]
        if words and not any(word in name for word in words):
            continue
        box = plant(REAL if long else ("sim_nasdaq", "outside", "saved") if not who else (who,) if who in ("saved", "shelf") else REAL, *bug[1:])
        says = live(box) if long else joined(who, box) if who else nasdaq_bugs.found(box)
        shutil.rmtree(box)
        total, missed = total + 1, missed + (not says)
        print(f"{name}\n    {says or 'NOT FOUND'}", flush=True)
    print(f"{total - missed} of {total} found")


if __name__ == "__main__":
    main()
