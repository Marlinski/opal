#!/usr/bin/env python3
"""How often the ESP-NOW transmit path locks up, depending on frames in flight, rate and retries.
python3 tools/lockup_test.py SOCK_A SOCK_B OUT.jsonl [--rounds N] [--windows 1,2] [--rates 3,5,...,255]
                             [--retries on,off] [--hold off,on]
Each round sends 2 s of 1440 B frames from A to B for every combination, and logs per measurement the
sender's watchdog firings, Wi-Fi restarts, controller resets and whether the measurement failed.
--hold on: a peer's rate changes only with nothing in flight (RADIO.DEBUG 4/5).
Defaults: 3 rounds, windows 1 and 2, every fixed rate then automatic, retries on, hold off."""
import argparse, itertools, json, os, struct, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from l2_perf import Hci, node_addr  # noqa: E402
from radio_perf import cmd, measure  # noqa: E402

RATES = [3, 5, 7, 8, 12, 13, 14, 15, 16, 17, 18, 255]


def debug(h, arg=b""):
    st, d = cmd(h, 0x1C, arg)
    v = struct.unpack("<8I", d[:32])
    return (v[3] >> 8) & 0xF, (v[3] >> 12) & 0xF, v[4] >> 8 & 0xFFFFF


def ints(s):
    return [int(x) for x in s.split(",")]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("sock_a")
    ap.add_argument("sock_b")
    ap.add_argument("out")
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--windows", type=ints, default=[1, 2])
    ap.add_argument("--rates", type=ints, default=RATES)
    ap.add_argument("--retries", default="on", help="on, off, or on,off to alternate")
    ap.add_argument("--hold", default="off", help="off, on, or off,on to alternate")
    a_ = ap.parse_args()
    a, b = Hci(a_.sock_a), Hci(a_.sock_b)
    dst = bytes(node_addr(b))
    for rnd, hold, retries, w, r in itertools.product(range(a_.rounds), a_.hold.split(","), a_.retries.split(","),
                                                      a_.windows, a_.rates):
        debug(a, b"\x03" if retries == "on" else b"\x02")  # RADIO.DEBUG 3/2: retries on/off
        debug(a, b"\x04" if hold == "on" else b"\x05")  # 4/5: hold rate changes on/off
        wd0, rs0, loops0 = debug(a)
        rec = {"round": rnd, "window": w, "rate": r, "retries": retries, "hold": hold,
               "t": time.strftime("%H:%M:%S")}
        try:
            m = measure(a, b, dst, 1440, 2000, r, w)
            rec.update(sent=m["sent"], rx_kbps=m["rx_kbps"], failed=False)
        except RuntimeError as e:
            rec.update(sent=0, rx_kbps=0, failed=True, error=str(e))
            time.sleep(8)  # let a recovery (Wi-Fi restart or controller reset) and discovery run
        try:
            wd1, rs1, loops1 = debug(a)
        except Exception:  # the controller is resetting
            time.sleep(4)
            a = Hci(a_.sock_a)
            wd1, rs1, loops1 = debug(a)
        rec.update(watchdog=(wd1 - wd0) % 16, wifi_restarts=(rs1 - rs0) % 16, controller_reset=loops1 < loops0)
        print(json.dumps(rec), flush=True)
        with open(a_.out, "a") as f:
            f.write(json.dumps(rec) + "\n")
    debug(a, b"\x03")  # leave retries on
    debug(a, b"\x05")  # and rate changes not held


if __name__ == "__main__":
    main()
