"""Breaks the snapshots of the exchange one line at a time, and checks that a test notices.

    python3 tests/snapshot_bugs.py            every bug
    python3 tests/snapshot_bugs.py lock sync  only bugs whose name has one of these words

Each bug replaces one piece of text in a copy of src/. Then one of build/snapshot,
build/feed, build/match and build/snapshot_files must fail. The bugs in REAL need the
real exchange: they name the test of venue.py that must fail, and run last, one at a time.
"""

# ruff: noqa: E501  A table of source lines reads best with one line for each.
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).parent
MATCH, VENUE, SNAP = "match.hpp", "venue.hpp", "venue_snapshot.hpp"
DISK, LOG, FEED = "disk.hpp", "log.hpp", "feed.hpp"
LAST_REPORT = "return n > forgotten_ ? (*this)[n - 1].session : kept_.empty() ? 0 : kept_.front().previous;"
READ_ORDER = "      for (Order o; n; n--) {\n        io(o);\n"
BUGS = [
    (
        "orders at a price are written newest first",
        MATCH,
        "for (u32 i = q.first; i; i = orders_[i].after) f(i);",
        "for (u32 i = q.last; i; i = orders_[i].before) f(i);",
    ),
    (
        "forgets how much of an order has traded",
        MATCH,
        READ_ORDER,
        READ_ORDER + "        o.filled = 0;\n",
    ),
    (
        "forgets which orders are post-only",
        MATCH,
        READ_ORDER,
        READ_ORDER + "        o.post = false;\n",
    ),
    (
        "the newest time is left out",
        VENUE,
        "io(session_), io(md_first_), io(newest_t_);",
        "io(session_), io(md_first_);",
    ),
    (
        "the number of the next change is left out",
        VENUE,
        "io(session_), io(md_first_), io(newest_t_);",
        "io(session_), io(newest_t_);",
    ),
    (
        "who may trade is left out",
        VENUE,
        "io(t.taken), io(t.program), io.list(t.replaced)",
        "io(t.taken), io.list(t.replaced)",
    ),
    ("who was replaced is left out", VENUE, "io(t.program), io.list(t.replaced), t.", "io(t.program), t."),
    ("the count of forgotten reports is left out", VENUE, "io(forgotten_), io.list(kept_);", "io.list(kept_);"),
    (
        "the session of the last forgotten report is not known",
        VENUE,
        LAST_REPORT,
        "return n > forgotten_ ? (*this)[n - 1].session : 0;",
    ),
    (
        "keeps one report too few",
        VENUE,
        "kept_.size() > keep; forgotten_++",
        "kept_.size() >= keep && kept_.size() > 1; forgotten_++",
    ),
    (
        "lets a trader in whose next report is gone",
        VENUE,
        "return login.id >= all.forgotten() && login.id",
        "return login.id",
    ),
    (
        "steps over reports that are gone",
        VENUE,
        "if (t.sent < t.reports.forgotten()) {",
        "t.sent = std::max(t.sent, t.reports.forgotten());\n      if (false) {",
    ),
    ("a trader far behind gets only slices", VENUE, "const u64 slice = std::max<u64>(256, 2 * (t.reports.size() - std::exchange(t.seen, t.reports.size())));", "const u64 slice = 256;"),
    ("which changes are held is left out", VENUE, "io(session_), io(first_), io(last_);", "io(session_), io(last_);"),
    ("answers with a change it no longer has", VENUE, "ask.first < first_) {", "ask.first + 1 < first_) {"),
    ("the log is not on the disk before the snapshot", SNAP, "  full.save(0, full.size(), full.fd());\n", ""),
    ("the snapshot is not on the disk before its name", SNAP, "    sync_disk(file.fd);\n", ""),
    ("written under its real name", SNAP, 'unnamed = path_of(dir, name, 0) + ".new";', "unnamed = path;"),
    ("only the newest is kept", SNAP, "seq != kept[0].seq && seq != kept[1].seq", "seq != kept[1].seq"),
    ("deletes what the older one needs", SNAP, "std::min(kept[0].file, read)", "std::min(kept[1].file, read)"),
    ("deletes what the repair service reads", SNAP, "std::min(kept[0].file, read)", "kept[0].file"),
    (
        "deletes while another program reads",
        SNAP,
        '"somebody reads the old files");',
        '"somebody reads the old files", LOCK_SH);',
    ),
    ("deletes log files unasked", SNAP, "  if (logs) delete_logs(", "  delete_logs("),
    ("no check for damage", SNAP, "if (crc32(r.in.data(), r.in.size()) != sum) throw", "if (false) throw"),
    ("no check that it belongs to the log", SNAP, "  LogReader(dir, name, s.at).resume();", "  //"),
    (
        "its place is one record too far",
        SNAP,
        "now_ns() >= due_) take(before, repair_reads, false);",
        "now_ns() >= due_) {\n      Place far = log_.place();\n      far.file--;\n      take(far, repair_reads, false);\n    }",
    ),
    ("the same one again counts as two", SNAP, "before.seq > saved_.seq && now_ns() >= due_)", "before.seq && now_ns() >= due_)"),
    (
        "gives up after a bad one",
        SNAP,
        'fprintf(stderr, "snapshot %s is not used: %s\\n", path.c_str(), e.what());',
        "return nullptr;",
    ),
    # From here on: bugs that these tests once missed, or that were real.
    (
        "only the first 64 traders",
        VENUE,
        "for (auto& t : trader_) {\n      io(t.taken)",
        "for (auto& t : trader_) {\n      if (&t - trader_.data() < 64) io(t.taken)",
    ),
    (
        "program names are cut to 32 bits",
        VENUE,
        "io(t.taken), io(t.program)",
        "t.program = i64(u32(t.program)), io(t.taken), io(t.program)",
    ),
    (
        "prices are cut to 16 bits",
        MATCH,
        READ_ORDER,
        READ_ORDER + "        o.price &= 65535;\n",
    ),
    (
        "only the low byte of what has traded",
        MATCH,
        READ_ORDER,
        READ_ORDER + "        o.filled &= 255;\n",
    ),
    (
        "repair answers under an old name",
        VENUE,
        "io(session_), io(first_), io(last_);",
        "io(session_), io(first_), io(last_), live_ = true;",
    ),
    (
        "keeps what an earlier run was told to keep",
        VENUE,
        "if constexpr (Io::kReads) t.reports.trim(keep_);",
        "",
    ),
    (
        "a failed snapshot counts",
        SNAP,
        "    const Written w = save(dir_, name_, {end, state_of(venue_), state_of(repair_), {}}, step_);\n    older_ = std::exchange(saved_, end), weight_ = w.size;",
        "    older_ = std::exchange(saved_, end);\n    const Written w = save(dir_, name_, {end, state_of(venue_), state_of(repair_), {}}, step_);\n    weight_ = w.size;",
    ),
    (
        "a failed snapshot keeps its room",
        SNAP,
        'std::filesystem::remove(path_of(dir_, name_, 0) + ".new", none);',
        "",
    ),
    ("reads what another version wrote", SNAP, "if (magic != kMagic) throw", "if (false) throw"),
    ("the new name is not on the disk", DISK, "  sync_disk(File(to.substr(0, to.rfind('/')), O_RDONLY).fd);\n", ""),
    ("no pause between two snapshots", SNAP, "due_ = soonest_ = began + choice_.every;", "due_ = soonest_ = 0;"),
    ("falls behind if saving is slow", SNAP, "if (choice_.every) due_ = std::max(due_, now + (now - began));", "(void)now;"),
    ("old files only go after a new snapshot", SNAP, "if (older_.seq) delete_old(", "if (false) delete_old("),
    ("after a restart old files only go after a new snapshot", SNAP, "older_ = s->at;", "older_ = {};"),
    ("a hole far back is not found", LOG, "u64 from = known.seq ? known.file : last", "u64 from = last"),
    ("damage before the snapshot cuts the log", LOG, "known.seq && i == from && good_head", "false && good_head"),
    (
        "goes on without reports unasked",
        FEED,
        "go_on_without(u64 /*first*/, u64 /*last*/) { return false; }",
        "go_on_without(u64 /*first*/, u64 /*last*/) { return true; }",
    ),
    ("a program that has traded goes on without reports", FEED, "if (ready_ || !go_on_without", "if (!go_on_without"),
    # From here on: many stocks, and a snapshot of their prices in parts.
    ("forgets which stock an order is for", MATCH, READ_ORDER, READ_ORDER + "        o.stock = 1;\n"),
    ("goes on from the last part and not from the first", FEED, "next_ = first_part_ + 1;", "next_ = h.first + 1;"),
    ("calls the books good before they have caught up with the last part", FEED, "newest_ = std::max(newest_, h.first);  // The books", "// The books"),
    ("forgets how many orders wait at a price", FEED, "l.qty = m.qty, l.count = m.orders;", "l.qty = m.qty;"),
    ("takes a part that it did not ask for", FEED, "if (h.spot != spot_ || h.first", "if (h.first"),
    ("the first part is called the last", VENUE, "if (!more && !answer_.empty()) answer_", "if (!answer_.empty()) answer_"),
    ("each part begins with the last price of the one before", FEED, "Matcher::spot(end.stock, end.side, end.price) + 1", "Matcher::spot(end.stock, end.side, end.price)"),
    ("a part has no end", VENUE, "if (more = answer_.size() == part_; !more)", "if (more = false; !more)"),
    ("reads a log from before there were stocks", "venue_proto.hpp", "if (from_version_1(c)) throw", "if (from_version_1(c)) return c;\n  if (false) throw"),
    ("keeps what only a later part of the snapshot had", FEED, " && last_part_ < h.since;", ";"),
    ("a book counts as whole before the changes up to its newest part are in it", FEED, "return joined_ && next_ > last_part_;", "return joined_;"),
    ("room for each order only once", FEED, "prices_(2 * size_t(orders))", "prices_(size_t(orders))"),
    ("no look whether there is room", FEED, "    if (!there && prices_.full()) return false;\n", ""),
    ("takes a part that is older than the first", FEED, "h.first < (spot_ ? first_part_ : next_)", "(!spot_ && h.first < next_)"),
    ("asks for one snapshot after another", FEED, " && !catching_up_)", ")"),
    ("a follower without the last price", FEED, "m.price >= kPrices ||", "m.price >= kPrices - 1 ||"),
    ("a follower without the last stock", FEED, "m.stock >= kStocks) return", "m.stock >= kStocks - 1) return"),
    ("a secret of 32 bits", MATCH, "(u64(std::random_device()()) << 32 | std::random_device()()) | 1;", "u64(std::random_device()()) | 1;"),
    ("no secret", MATCH, "(u64(std::random_device()()) << 32 | std::random_device()()) | 1;", "1;"),
    ("a short old question waits for ever", "venue_io.hpp", "if (have >= sizeof h.magic &&", "if (have >= sizeof h &&"),
    (
        "a heavy snapshot for each log file",
        SNAP,
        "if (!choice_.every) return true;",
        "return true;",
    ),
    ("a heavy snapshot lets the log grow without end", SNAP, "std::min(weight_, choice_.log_most)", "weight_"),
    ("no hurry when memory is full", SNAP, "return choice_.hurry && *choice_.hurry;", "return false;"),
    ("in a hurry it takes one after another", SNAP, " && now_ns() >= soonest_) take", ") take"),
    ("in a hurry it takes the same one again", SNAP, "in_a_hurry() && before.seq > saved_.seq", "in_a_hurry()"),
    ("in a hurry it takes one at each end of a file", SNAP, "return in_a_hurry() ? grown / 8 >= choice_.log_most : ", "return "),
    ("in a hurry it takes one long before all is read", SNAP, "grown / 8 >= choice_.log_most", "grown / 2 >= choice_.log_most"),
    ("in a hurry it takes none until all is read", SNAP, "in_a_hurry() ? grown / 8 >= choice_.log_most", "in_a_hurry() ? false"),
    (
        "after a start the weight of the last snapshot is not known",
        SNAP,
        "    weight_ = from->venue.size() + from->repair.size();\n",
        "",
    ),
]
REAL = [
    ("the audit of a working exchange compares two moments", "venue.cpp", "while (log.seq() < until && log.next(r, p))", "while (log.next(r, p))", "audited"),
    ("the audit writes down more commands than it has replayed", "venue.cpp", "while (second.seq() < commands && second.next(r, p))", "while (second.next(r, p))", "audited"),
    ("whoever is far behind gets more than a slice", VENUE, "t.sent < t.reports.size() && n < slice; n++", "t.sent < t.reports.size() && (n < slice || t.reports.size() - t.sent > keep_ / 2); n++", "all_back"),
]


def for_real(box, name, test):
    made = subprocess.run(["make", "-C", box, "CXXFLAGS=-O2 -Wno-error", "build/venue", "build/venue_client"], capture_output=True, text=True)
    assert made.returncode == 0, f"{name}: {made.stderr[-600:]}"
    ran = subprocess.run([sys.executable, "-B", box / "tests/venue.py", test], capture_output=True, text=True, timeout=300)
    for kept in re.findall(r"^  kept (.*)", ran.stdout, re.M):
        shutil.rmtree(kept)
    return ran.returncode and f"venue.py {test}: {json.loads(ran.stdout.splitlines()[0])['why'].strip()[:200]}"


def check(bug):
    name, file, right, wrong, *test = bug
    box = Path(tempfile.mkdtemp(prefix="flux-bug-"))
    try:
        for part in ("src", "tests"):
            shutil.copytree(HERE.parent / part, box / part)
        shutil.copy(HERE.parent / "Makefile", box)
        text = (box / "src" / file).read_text()
        assert text.count(right) == 1, f"{name}: its text is there {text.count(right)} times"
        (box / "src" / file).write_text(text.replace(right, wrong))
        if test:
            return name, for_real(box, name, *test)
        # snapshot_files last: about once in ten runs it fails with nothing planted, with "file 1 is missing".
        # Its life() takes the newest snapshot away for a moment, and the log writer may sync the folder just then.
        for program in ("snapshot", "feed", "match", "snapshot_files"):
            # Without warnings as errors: a bug can leave a name unused.
            command = ["make", "-C", box, "CXXFLAGS=-O2 -Wno-error", f"build/{program}"]
            made = subprocess.run(command, capture_output=True, text=True)
            assert made.returncode == 0, f"{name}: {made.stderr[-600:]}"
            env = {**os.environ, "TMPDIR": str(box)}  # What a failed test leaves goes with it.
            ran = subprocess.run([box / "build" / program], capture_output=True, text=True, timeout=900, env=env)
            if ran.returncode:
                lines = (ran.stdout + ran.stderr).strip().splitlines()
                return name, f"{program}: {lines[-1][:150] if lines else ran.returncode}"
        return name, None
    finally:
        shutil.rmtree(box)


if __name__ == "__main__":
    bugs, real = [[b for b in some if not sys.argv[1:] or any(word in b[0] for word in sys.argv[1:])] for some in (BUGS, REAL)]
    missed = 0
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for some in (pool.map(check, bugs), map(check, real)):
            for name, said in some:
                missed += not said
                print(f"{name}\n    {said or 'NOT FOUND'}", flush=True)
    bugs += real
    print(f"{len(bugs) - missed} of {len(bugs)} found")
    sys.exit(missed != 0)
