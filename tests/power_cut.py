"""Cuts the power for real, as far as one machine can. macOS only.

    python3 tests/power_cut.py [--cuts 12] [--bytes 4730] [--no-prune] [--build DIR]

The logs live on a small disk image. While everything runs, the image is copied
in one instant (a clone). The copy holds what had been handed to the disk at
that moment and nothing that was still in memory, which is what a power cut
leaves. Then each copy is started again, recorders first.

Every start must work, both logs must be readable, and no more than the last
second may be gone. Files are pruned meanwhile, so new files get the space of
old ones, and the cut comes just after a prune: whatever that relied on must be
on the disk. Messages are as long as Bitstamp's in the real recording, so many
of them lie on more than one page. Use --bytes 0 for short ones, twenty times as many.
It needs 1 GB of free disk and about 8 seconds a cut.
"""

import argparse
import json
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import break_it


def run(*command):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, check=True).stdout


def new_disk(image, size):
    how = ["-fs", "APFS", "-volname", "fluxcut", "-type", "UDIF", "-layout", "NONE"]
    run("hdiutil", "create", "-size", size, *how, image)


def tool(build, what, directory):
    out = subprocess.run([build / "tool", what, "--dir", directory], capture_output=True, text=True)
    return json.loads(out.stdout) if out.stdout else {}


def restart(build, directory, live, rate):
    """Starts what a machine would start after the cut. Returns what is wrong, if anything."""
    said = open(directory / "said", "w+")
    up = {}

    def started(name):
        if name == "engine":
            return tool(build, "view", directory).get("ready")
        return f"recorder {name}: starting" in (directory / "said").read_text()

    for name in ("A", "B", "engine"):
        command = [build / "engine"]
        if name != "engine":
            command = [build / "recorder", "--name", name, "--port", directory / "nobody", "--file-mb", "4"]
        up[name] = subprocess.Popen([*command, "--dir", directory], stderr=said)
        end = time.monotonic() + 20  # A busy machine takes its time.
        while up[name].poll() is None and not started(name) and time.monotonic() < end:
            time.sleep(0.05)
    dead = [name for name, p in up.items() if p.poll() is not None]
    lost = max(before - after for before, after in zip(live, tool(build, "view", directory)["seq"], strict=True))
    for p in up.values():
        p.kill()
        p.wait()
    said.close()
    proof = tool(build, "verify", directory)
    damaged, wrong = proof["damaged"], proof["answers_wrong"]
    last = (directory / "said").read_text().strip().splitlines()
    if dead or wrong or damaged != [0, 0] or lost > rate * 1.3:
        return {
            "would_not_start": dead,
            "damaged": damaged,
            "answers_wrong": wrong,
            "records_lost": lost,
            "said": last[0],
        }
    return None


def main(options):
    work = Path(tempfile.mkdtemp(prefix="flux-cut-"))
    disk, image = work / "disk", work / "disk.dmg"
    disk.mkdir()
    attach = ("hdiutil", "attach", "-nobrowse", "-mountpoint", disk)
    new_disk(image, "400m")
    run(*attach, image)
    mounted = True
    try:
        tempfile.tempdir = str(disk)
        rate = 1_000 if options.bytes else 20_000
        rig = break_it.Rig(rate * 3600, rate, seed=5, build=options.build, file_mb=4, pad=options.bytes)
        name, live, deleted = rig.dir.name, [], 0
        try:
            time.sleep(2)
            for cut in range(options.cuts):
                for _ in range(4):
                    time.sleep(0.2 + 0.013 * (cut % 16))
                    before = rig.view()["seq"]
                    if options.prune:
                        deleted += tool(options.build, "prune", rig.dir).get("deleted", 0)
                live.append(before)
                run("cp", "-c", image, work / f"cut{cut}.dmg")
        finally:
            rig.close(False)
        run("hdiutil", "detach", disk)
        mounted = False
        bad = 0
        for cut, seq in enumerate(live):
            run(*attach, work / f"cut{cut}.dmg")
            mounted = True
            wrong = restart(options.build, disk / name, seq, rate)
            print(json.dumps({"cut": cut, "live": seq, "passed": not wrong, **(wrong or {})}), flush=True)
            bad += bool(wrong)
            run("hdiutil", "detach", disk)
            mounted = False
            (work / f"cut{cut}.dmg").unlink()
        print(json.dumps({"cuts": len(live), "failed": bad, "files_pruned": deleted}))
        return bad > 0
    finally:
        if mounted:
            subprocess.run(["hdiutil", "detach", "-force", disk], capture_output=True)
        shutil.rmtree(work)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cuts", type=int, default=12)
    parser.add_argument("--bytes", type=int, default=4730, help="how long every message is, at least")
    parser.add_argument("--no-prune", dest="prune", action="store_false")
    parser.add_argument("--build", type=Path, default=break_it.BUILD)
    sys.exit(main(parser.parse_args()))
