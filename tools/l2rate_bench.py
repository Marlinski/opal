#!/usr/bin/env python3
"""L2 throughput benchmark between two dongles of this computer (opald services running). From the
repository root:  python3 tools/l2rate_bench.py SOCK_A SOCK_B OUT_DIR

Series (one JSON line per measurement in OUT_DIR/runs.jsonl):
  fixed   on-chip generator (PERF.TX) at each fixed PHY rate, 1 and 2 frames in flight
  auto    on-chip generator with automatic rate, 1 to 4 frames in flight; B to A with 1
  window  on-chip generator at MCS3, 1 to 6 frames in flight
  crypto  AES-CCM time per frame size, ESP-IDF AES DMA against the generic PSA code (CRYPTO.BENCH)
  usb     host to dongle alone (requests to an unknown address), dongle to host alone (PERF.TX whose
          frames the receiving dongle hands to its host), and host to host through both
"""
import json, os, struct, subprocess, sys, threading, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from l2_perf import Hci, node_addr  # noqa: E402
from radio_perf import RATES, cmd, measure  # noqa: E402

RUNS = 3
MS = 2000
FIXED = [3, 5, 7, 8, 12, 13, 14, 15, 16, 17, 18]  # 6, 12, 24, 36 Mb/s, MCS1..MCS7
HERE = os.path.dirname(os.path.abspath(__file__))


def log(out, rec):
    rec["t"] = time.strftime("%Y-%m-%dT%H:%M:%S")
    with open(os.path.join(out, "runs.jsonl"), "a") as f:
        f.write(json.dumps(rec) + "\n")
    print(json.dumps(rec)[:160], flush=True)


def radio_events(h):
    """The sender's watchdog firings and Wi-Fi restarts so far, and its failed sends since the last read (RADIO.DEBUG)."""
    st, d = cmd(h, 0x1C)
    v = struct.unpack("<8I", d[:32])
    return {"watchdog": (v[3] >> 8) & 0xF, "wifi_restarts": (v[3] >> 12) & 0xF, "send_errors": v[2] >> 16}


def perf(tx, rx, dst, rate, window, to_host=False):
    for attempt in (1, 2, 3):
        try:
            e0 = radio_events(tx)
            m = measure(tx, rx, dst, 1440, MS, rate, window, to_host)
            e1 = radio_events(tx)  # watchdog and restarts are running counts (4 bits); send_errors since the last read
            m["events"] = {"watchdog": (e1["watchdog"] - e0["watchdog"]) % 16,
                           "wifi_restarts": (e1["wifi_restarts"] - e0["wifi_restarts"]) % 16,
                           "send_errors": e1["send_errors"]}
            m["attempts_needed"] = attempt
            return m
        except RuntimeError as e:  # a lockup and its recovery (controller reset): let discovery bring the link back
            print(f"  retry after: {e}", flush=True)
            time.sleep(8)
    raise RuntimeError("PERF.TX failed three times")


def to_host(tx, rx, rx_sock, dst, rate):
    """Frames generated on the sending chip, handed by the receiving dongle to its host. A connection of
    its own receives them, closed afterwards: opald sends the indications to the connection that asked."""
    sink = Hci(rx_sock)
    sink.cmd(0x02)
    got = []
    stop = threading.Event()

    def listen():
        while not stop.is_set():
            for p in sink.packets(0.1):
                if p[0] == 0x82:
                    got.append((time.time(), len(p) - 10))

    th = threading.Thread(target=listen, daemon=True)
    th.start()
    m = perf(tx, rx, dst, rate, 1, to_host=True)
    time.sleep(1)
    stop.set()
    th.join()
    sink.s.close()
    t = [g[0] for g in got]
    span = t[-1] - t[0] if len(t) > 1 else 0
    m["host_units"] = len(got)
    m["host_kbps"] = round((len(got) - 1) * 1440 * 8 / span / 1000, 1) if span else 0
    return m


def l2_host(sock_a, sock_b, dst, proto):
    cmd_ = [sys.executable, "-I", os.path.join(HERE, "l2_perf.py"), sock_a] + ([sock_b] if sock_b else []) + \
           ["--dst", dst, "--proto", proto, "--size", "1440", "--warmup", "2", "--secs", "5", "--confirm-every", "32",
            "--window", "8", "--json"]
    return json.loads(subprocess.run(cmd_, capture_output=True, text=True, check=True, timeout=90).stdout.strip().splitlines()[-1])


def main(sock_a, sock_b, out):
    os.makedirs(out, exist_ok=True)
    a, b = Hci(sock_a), Hci(sock_b)
    addr_a, addr_b = bytes(node_addr(a)), bytes(node_addr(b))
    hx = lambda x: ":".join(f"{v:02x}" for v in x)
    for run in range(1, RUNS + 1):
        for w in (1, 2):
            for r in FIXED:
                m = perf(a, b, addr_b, r, w)
                log(out, {"series": "fixed", "dir": "A->B", "run": run, **m})
        for w in (1, 2, 3, 4):
            m = perf(a, b, addr_b, 255, w)
            log(out, {"series": "auto", "dir": "A->B", "run": run, **m})
        m = perf(b, a, addr_a, 255, 1)
        log(out, {"series": "auto", "dir": "B->A", "run": run, **m})
        for w in (1, 2, 3, 4, 5, 6):
            m = perf(a, b, addr_b, 14, w)
            log(out, {"series": "window", "dir": "A->B", "run": run, **m})
        # USB
        m = l2_host(sock_a, None, "02:00:00:00:00:01", "0x88B6")
        t = m["warmup"] + m["secs"]
        log(out, {"series": "usb", "path": "host->dongle", "run": run,
                  "kbps": round(m["units_queued"] * 1440 * 8 / t / 1000, 1), "raw": m})
        m = to_host(a, b, sock_b, addr_b, 255)
        log(out, {"series": "usb", "path": "dongle->host", "run": run, "kbps": m["host_kbps"],
                  "radio_kbps": m["acked_kbps"], "raw": m})
        m = l2_host(sock_a, sock_b, hx(addr_b), "0x88B5")
        log(out, {"series": "usb", "path": "host->host", "run": run, "kbps": m["rx_kbps"], "raw": m})
    for n in (16, 64, 128, 256, 512, 1024, 1440):
        st, r = cmd(a, 0x1B, struct.pack("<HH", n, 200))
        enc, dec, psa, mism, selftest = struct.unpack("<5I", r[:20])
        log(out, {"series": "crypto", "size": n, "fast_enc_us": enc, "fast_dec_us": dec, "psa_enc_us": psa,
                  "mismatches": mism, "selftest_failures": selftest})


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    main(*sys.argv[1:])
