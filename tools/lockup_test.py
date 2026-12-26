#!/usr/bin/env python3
"""How often the ESP-NOW transmit path locks up, with 1 and with 2 frames in flight.
python3 tools/lockup_test.py SOCK_A SOCK_B OUT.jsonl [rounds]
Each round sends 2 s of 1440 B frames at every fixed rate and then the automatic rate, with the given
window, and logs per measurement the sender's watchdog firings, Wi-Fi restarts and whether it failed."""
import json, os, struct, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from l2_perf import Hci, node_addr  # noqa: E402
from radio_perf import cmd, measure  # noqa: E402

RATES = [3, 5, 7, 8, 12, 13, 14, 15, 16, 17, 18, 255]


def events(h):
    st, d = cmd(h, 0x1C)
    v = struct.unpack("<8I", d[:32])
    return (v[3] >> 8) & 0xF, (v[3] >> 12) & 0xF, v[4] >> 8 & 0xFFFFF


def main(sa, sb, out, rounds=3):
    a, b = Hci(sa), Hci(sb)
    dst = bytes(node_addr(b))
    for rnd in range(rounds):
        for w in (1, 2):
            for r in RATES:
                wd0, rs0, loops0 = events(a)
                rec = {"round": rnd, "window": w, "rate": r, "t": time.strftime("%H:%M:%S")}
                try:
                    m = measure(a, b, dst, 1440, 2000, r, w)
                    rec.update(sent=m["sent"], rx_kbps=m["rx_kbps"], failed=False)
                except RuntimeError as e:
                    rec.update(sent=0, rx_kbps=0, failed=True, error=str(e))
                    time.sleep(6)  # let a recovery (Wi-Fi restart or controller reset) and discovery run
                try:
                    wd1, rs1, loops1 = events(a)
                except Exception:  # the controller is resetting
                    time.sleep(4)
                    a = Hci(sa)
                    wd1, rs1, loops1 = events(a)
                rec.update(watchdog=(wd1 - wd0) % 16, wifi_restarts=(rs1 - rs0) % 16, controller_reset=loops1 < loops0)
                print(json.dumps(rec), flush=True)
                with open(out, "a") as f:
                    f.write(json.dumps(rec) + "\n")


if __name__ == "__main__":
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4]) if len(sys.argv) > 4 else 3)
