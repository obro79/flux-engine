"""Cuts the power for real, as far as one machine can. macOS only.

    python3 tests/power_cut.py [--cuts 8] [--no-prune] [--build DIR]

The logs live on a small disk image. While everything runs, the image is copied
in one instant (a clone). The copy holds what had been handed to the disk at
that moment and nothing that was still in memory, which is what a power cut
leaves. Then each copy is started again, recorders first.

Every start must work, both logs must be readable, and no more than the last
second may be gone. Files are pruned meanwhile, so new files get the space of
old ones. It needs 1 GB of free disk and about 40 seconds.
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

RATE = 20_000


def run(*command):
    return subprocess.run([str(c) for c in command], capture_output=True, text=True, check=True).stdout


def new_disk(image, size):
    how = ["-fs", "APFS", "-volname", "fluxcut", "-type", "UDIF", "-layout", "NONE"]
    run("hdiutil", "create", "-size", size, *how, image)


def tool(build, what, directory):
    out = subprocess.run([build / "tool", what, "--dir", directory], capture_output=True, text=True)
    return json.loads(out.stdout) if out.stdout else {}


def restart(build, directory, live):
    """Starts what a machine would start after the cut. Returns what is wrong, if anything."""
    said = open(directory / "said", "w+")
    up = {}
    for name in ("A", "B", "engine"):
        command = [build / "engine"]
        if name != "engine":
            command = [build / "recorder", "--name", name, "--port", directory / "nobody", "--file-mb", "4"]
        up[name] = subprocess.Popen([*command, "--dir", directory], stderr=said)
        time.sleep(0.5)
    dead = [name for name, p in up.items() if p.poll() is not None]
    lost = max(before - after for before, after in zip(live, tool(build, "view", directory)["seq"], strict=True))
    for p in up.values():
        p.kill()
        p.wait()
    said.close()
    proof = tool(build, "verify", directory)
    damaged, wrong = proof["damaged"], proof["answers_wrong"]
    last = (directory / "said").read_text().strip().splitlines()
    if dead or wrong or damaged != [0, 0] or lost > RATE * 1.3:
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
        rig = break_it.Rig(RATE * 60, RATE, seed=5, build=options.build, file_mb=4)
        name, live, deleted = rig.dir.name, [], 0
        try:
            time.sleep(2)
            for cut in range(options.cuts):
                for _ in range(4):
                    time.sleep(0.2 + 0.013 * cut)
                    if options.prune:
                        deleted += tool(options.build, "prune", rig.dir).get("deleted", 0)
                live.append(rig.view()["seq"])
                run("cp", "-c", image, work / f"cut{cut}.dmg")
        finally:
            rig.close(False)
        run("hdiutil", "detach", disk)
        mounted = False
        bad = 0
        for cut, seq in enumerate(live):
            run(*attach, work / f"cut{cut}.dmg")
            mounted = True
            wrong = restart(options.build, disk / name, seq)
            print(json.dumps({"cut": cut, "live": seq, "passed": not wrong, **(wrong or {})}), flush=True)
            bad += bool(wrong)
            run("hdiutil", "detach", disk)
            mounted = False
        print(json.dumps({"cuts": len(live), "failed": bad, "files_pruned": deleted}))
        return bad > 0
    finally:
        if mounted:
            subprocess.run(["hdiutil", "detach", "-force", disk], capture_output=True)
        shutil.rmtree(work)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cuts", type=int, default=8)
    parser.add_argument("--no-prune", dest="prune", action="store_false")
    parser.add_argument("--build", type=Path, default=break_it.BUILD)
    sys.exit(main(parser.parse_args()))
