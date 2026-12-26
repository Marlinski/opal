#!/usr/bin/env python3
"""On-chip L2 throughput test: the sending dongle generates the frames itself (HCI PERF.TX) and the
receiving dongle counts them (HCI PERF.RX), so the USB link and the host are out of the measurement.
Both dongles are reached through opald's control sockets.

  radio_perf.py TX_SOCK RX_SOCK [--size 1440] [--ms 3000] [--rate R] [--window W] [--runs N] [--json]
  radio_perf.py TX_SOCK RX_SOCK --sweep-rates [--windows 1,4,8]

R is the phy_rate setting (1 + index in the firmware's rate table, 0 = the dongle's setting); W the
frames in flight (0 = the dongle's setting). Prints one JSON line per measurement with --json.
"""
import argparse, json, os, struct, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from l2_perf import Hci, node_addr  # noqa: E402

RATES = ["1M DSSS", "2M DSSS", "6M", "9M", "12M", "18M", "24M", "36M", "48M", "54M"] + \
        [f"MCS{i}" for i in range(8)] + [f"MCS{i} SGI" for i in range(8)]


def cmd(h, op, params=b"", timeout=8):
    h.seq = (h.seq + 1) & 0xFF
    h.send(bytes([op, h.seq]) + params)
    end = time.time() + timeout
    while time.time() < end:
        for p in h.packets():
            if p[0] == 0x80 and p[1] == op and p[2] == h.seq:
                return struct.unpack("b", p[3:4])[0], p[4:]
    raise TimeoutError(f"no answer to op {op:#x}")


def measure(tx, rx, dst, size, ms, rate, window, to_host=False):
    cmd(rx, 0x1A, b"\x01")  # reset the receiver's counters
    st, r = cmd(tx, 0x19, dst + struct.pack("<HHBBB", size, ms, rate, window, 1 if to_host else 0))
    if st != 0:
        raise RuntimeError(f"PERF.TX status {st}, opal_send said {struct.unpack('<i', r[24:28])[0] if len(r) >= 28 else '?'}")
    sent, acked, failed, us, full, in_send = struct.unpack("<6I", r[:24])
    final_rate, nused = r[28], r[29]
    per_rate = {}
    for k in range(nused):
        idx, att, ok = struct.unpack("<BII", r[30 + 9 * k:39 + 9 * k])
        per_rate[RATES[idx]] = [att, ok]
    time.sleep(0.1)
    st, r = cmd(rx, 0x1A, b"\x01")
    units, nbytes, first, last = struct.unpack("<4I", r[:16])
    span = (last - first) & 0xFFFFFFFF
    return {
        "size": size, "ms": ms, "rate": rate, "rate_name": "auto" if rate == 255 else RATES[rate - 1] if rate else "setting",
        "final_rate": RATES[final_rate] if final_rate < len(RATES) else None, "attempts_per_rate": per_rate, "window": window,
        "sent": sent, "acked": acked, "failed": failed, "tx_us": us, "queue_full_waits": full, "send_us_per_frame": round(in_send / sent, 1) if sent else None,
        "rx_units": units, "rx_span_us": span,
        "acked_kbps": round(acked * size * 8 / us * 1000, 1) if us else 0,  # confirmed at the sender
        "rx_kbps": round((units - 1) * size * 8 / span * 1000, 1) if span and units > 1 else 0,  # counted at the receiver
        "rx_fps": round((units - 1) / span * 1e6, 1) if span and units > 1 else 0,
        "loss": round(1 - units / sent, 4) if sent else None,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tx_sock")
    ap.add_argument("rx_sock")
    ap.add_argument("--size", type=int, default=1440)
    ap.add_argument("--ms", type=int, default=3000)
    ap.add_argument("--rate", type=int, default=0, help="1..26 fixed, 255 automatic, 0 the dongle's setting")
    ap.add_argument("--window", type=int, default=0)
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--sweep-rates", action="store_true")
    ap.add_argument("--windows", default="1")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    tx, rx = Hci(a.tx_sock), Hci(a.rx_sock)
    dst = bytes(node_addr(rx))
    rates = range(1, len(RATES) + 1) if a.sweep_rates else [a.rate]
    windows = [int(w) for w in a.windows.split(",")] if a.sweep_rates else [a.window]
    for run in range(1, a.runs + 1):
        for w in windows:
            for r in rates:
                m = measure(tx, rx, dst, a.size, a.ms, r, w)
                m["run"] = run
                if a.json:
                    print(json.dumps(m), flush=True)
                else:
                    print(f"{m['rate_name']:>10} w{m['window']}: rx {m['rx_kbps']/1000:6.2f} Mb/s  {m['rx_fps']:6.0f} f/s  "
                          f"sent {m['sent']} failed {m['failed']} loss {m['loss']}  now {m['final_rate']}  "
                          + " ".join(f"{k}:{v[1]}/{v[0]}" for k, v in m["attempts_per_rate"].items()), flush=True)


if __name__ == "__main__":
    main()
