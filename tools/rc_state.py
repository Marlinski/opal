#!/usr/bin/env python3
"""The automatic rate controller's state for one neighbour (RADIO.RC, 0x1F).
python3 tools/rc_state.py SOCK DST_ADDR"""
import os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from l2_perf import Hci  # noqa: E402
from radio_perf import RATES, cmd  # noqa: E402


def rc_state(h, mac):
    st, r = cmd(h, 0x1F, bytes(mac))
    if st != 0:
        return None
    cur, n = r[0], r[1]
    steps = []
    for i in range(n):
        rate, p, dt, age = struct.unpack("<BHII", r[2 + 11 * i:13 + 11 * i])
        steps.append({"rate": RATES[rate], "p": round(p / 1024, 3), "dt_us": dt, "age_ms": age})
    return {"cur": steps[cur]["rate"], "steps": steps}


if __name__ == "__main__":
    s = rc_state(Hci(sys.argv[1]), bytes.fromhex(sys.argv[2].replace(":", "")))
    print("current:", s["cur"])
    for x in s["steps"]:
        print(f'  {x["rate"]:10s} p {x["p"]:5.3f}  dt {x["dt_us"]:6d} us  age {x["age_ms"]} ms')
