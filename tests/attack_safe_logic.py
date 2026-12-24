"""The attack of tests/attack_safe_logic.cpp on the real programs. Fails today.

    python3 tests/attack_safe_logic.py [--store memory] [--seconds 5]

The leader is paused and its cables are cut. The other machine takes over and trades.
Then that one is lost and comes back blank. The old leader wakes up and reaches it, but
not the witness. The blank machine confirms the old leader's term, so the old leader calls
its prices fresh for as long as this lasts. Nothing may carry a time after another
leader won.
"""

import argparse
import json
import random
import subprocess
import sys
import time

import venue
from safe import first_answer
from safe_rig import CONT, KILL, STOP, Rig

p = argparse.ArgumentParser()
p.add_argument("--store", choices=["disk", "memory"], default="disk")
p.add_argument("--seconds", type=float, default=5)
p.add_argument("--tries", type=int, default=5)
options = p.parse_args()
worst = 0
for n in range(options.tries):
    rig = Rig(venue.BUILD, options.store)
    try:
        rig.trade(random.Random(n), loads=1)
        rig.rest(1)
        old = rig.leader()
        rig.signal(old, STOP)
        time.sleep(0.01)  # What the others answered before the cut is still waiting for it.
        for link, proxy in rig.proxy.items():
            if old in link:
                proxy.mode = "close"
        first_answer(rig, time.monotonic())
        rig.rest(1)  # Trades that the old leader knows nothing of.
        new = max(rig.follower.last_sent)  # The session of the new leader, named by the time it began.
        assert rig.leader() == 1 - old
        rig.signal(1 - old, KILL)
        rig.start(1 - old, *rig.lose(1 - old, random.Random(n)))
        time.sleep(0.5)
        rig.proxy[old, 1 - old].mode = rig.proxy[1 - old, old].mode = "open"
        rig.signal(old, CONT)
        watch = [str(x) for x in (venue.BUILD / "venue_client", "--role", "watch", *rig.client_ports())]
        fresh = subprocess.Popen(watch, stdout=subprocess.PIPE, text=True)  # A price follower that starts only now.
        time.sleep(options.seconds)
        fresh.terminate()
        good = json.loads(fresh.communicate()[0])["good"]
        late = {s: (t - new) / 1e9 for s, t in rig.follower.last_sent.items() if s < new and t > new}
        now = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW) if sys.platform == "darwin" else time.monotonic_ns()
        print(f"try {n}: {rig.roles()[old][1]}. Calls prices fresh after another one won: {late}")
        ago = (now - max(t for s, t in rig.follower.last_sent.items() if s < new)) / 1e6
        print(f"   its newest price packet says it surely led {ago:.0f} ms ago")
        print(f"   the C++ follower calls its book good: {good}")
        worst = max([worst, *late.values()])
    finally:
        rig.close(False)
sys.exit(worst > 0)
