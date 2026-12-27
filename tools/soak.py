#!/usr/bin/env python3
"""Stability soak between two dongles of this computer (opald running for each).
python3 tools/soak.py SOCK_A SOCK_B OUT.jsonl MINUTES
Cycles, until the time is up: host-to-host traffic through both dongles (l2_perf, both directions),
on-chip bursts with automatic rate (PERF.TX), an FTM session pair, a transmit power change and back.
After each cycle it logs, per dongle: free internal heap, watchdog firings, Wi-Fi restarts, USB rescues,
rate controller resets, and whether every step answered. A leak shows as falling heap, a hang as a step
that fails."""
import json, os, struct, subprocess, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from l2_perf import Hci  # noqa: E402
from radio_perf import cmd  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
PY = [sys.executable, "-I"]


def debug(sock):
    st, r = cmd(Hci(sock), 0x1C)
    v = struct.unpack("<11I", r[:44])
    return {"heap": v[6], "watchdog": (v[3] >> 8) & 0xF, "wifi_restarts": (v[3] >> 12) & 0xF,
            "usb_rescues": v[8], "rc_resets": v[10]}


def step(name, argv, timeout):
    t = time.time()
    try:
        p = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
        ok = p.returncode == 0
        tail = (p.stdout.strip().splitlines() or [""])[-1][:160]
        if not ok:
            tail = (p.stderr.strip().splitlines() or [""])[-1][:160]
    except subprocess.TimeoutExpired:
        ok, tail = False, "timeout"
    return {"step": name, "ok": ok, "secs": round(time.time() - t, 1), "out": tail}


def main(a, b, out, minutes):
    end = time.time() + float(minutes) * 60
    cycle = 0
    while time.time() < end:
        cycle += 1
        steps = [
            step("host A->B", PY + [f"{HERE}/l2_perf.py", a, b, "--warmup", "2", "--secs", "20", "--window", "8",
                                   "--confirm-every", "32"], 90),
            step("host B->A", PY + [f"{HERE}/l2_perf.py", b, a, "--warmup", "2", "--secs", "20", "--window", "8",
                                   "--confirm-every", "32"], 90),
            step("chip auto A->B", PY + [f"{HERE}/radio_perf.py", a, b, "--ms", "4000", "--rate", "255", "--window", "1"], 60),
            step("chip auto B->A", PY + [f"{HERE}/radio_perf.py", b, a, "--ms", "4000", "--rate", "255", "--window", "1"], 60),
            step("ftm", PY + [f"{HERE}/ftm_test.py", a, b, "/dev/null", "--sessions", "2", "--frames", "16"], 60),
            step("tx power 8", ["opal", "-d", os.path.basename(a)[:-5], "set", "tx_power_dbm", "8"], 20),
            step("chip auto weak", PY + [f"{HERE}/radio_perf.py", a, b, "--ms", "3000", "--rate", "255", "--window", "1"], 60),
            step("tx power back", ["opal", "-d", os.path.basename(a)[:-5], "set", "tx_power_dbm", "default"], 20),
        ]
        rec = {"t": time.strftime("%Y-%m-%dT%H:%M:%S"), "cycle": cycle, "steps": steps}
        for name, s in (("A", a), ("B", b)):
            try:
                rec[name] = debug(s)
            except Exception as e:  # noqa: BLE001
                rec[name] = {"error": str(e)}
        with open(out, "a") as f:
            f.write(json.dumps(rec) + "\n")
        bad = [s["step"] for s in steps if not s["ok"]]
        print(rec["t"], "cycle", cycle, "heap A", rec["A"].get("heap"), "B", rec["B"].get("heap"),
              "failed:", bad or "none", flush=True)


if __name__ == "__main__":
    main(*sys.argv[1:])
