#!/usr/bin/env python3
"""Ranging feasibility with 802.11mc FTM between two dongles of this computer (docs/ranging.md, stage 1).
python3 tools/ftm_test.py SOCK_INITIATOR SOCK_RESPONDER OUT.jsonl [--sessions N] [--frames 16,32,64]

The responder opens its hidden FTM SoftAP (RANGE.RESPOND); the initiator runs N sessions per frame count
(RANGE.FTM) and logs each session: status, mean and estimated RTT, the driver's distance, and every frame's
RTT and RSSI. Without a ruler this measures what does not need one: whether FTM works next to ESP-NOW,
how repeatable a session is, and how the spread shrinks with more frames. The responder is closed again
at the end."""
import argparse, json, os, statistics, struct, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from l2_perf import Hci  # noqa: E402
from radio_perf import cmd  # noqa: E402

C_CM_PER_PS = 0.0299792458
INVALID = 0xFFFFFFFF
STATUS = ["success", "unsupported", "rejected", "no response", "fail", "no valid measurement", "user ended"]


def ftm(h, mac, channel, frames):
    st, r = cmd(h, 0x1E, bytes(mac) + bytes([channel, frames]), timeout=8)
    if st != 0:
        return {"hci_status": st}
    status, raw, est, dist, n = struct.unpack("<BIIIB", r[:14])
    ent = [struct.unpack("<bI", r[14 + 5 * i:19 + 5 * i]) for i in range(n)]
    # the driver's per-frame RTT is signed in practice: its delay compensation overshoots, and an uncalibrated
    # pair of chips measures below zero. 0xFFFFFFFF marks a frame without a valid measurement.
    frames = [{"rssi": a, "rtt_ps": (b - (1 << 32) if b >= 1 << 31 else b) if b != INVALID else None} for a, b in ent]
    valid = [f["rtt_ps"] for f in frames if f["rtt_ps"] is not None]
    out = {"status": STATUS[status] if status < len(STATUS) else status, "rtt_raw_ns": raw, "rtt_est_ns": est,
           "dist_est_cm": dist, "frames": frames, "valid": len(valid)}
    if valid:
        m = statistics.fmean(valid)
        out["rtt_mean_ps"] = round(m, 1)
        out["oneway_cm_uncal"] = round(m * C_CM_PER_PS / 2, 1)  # needs the per-pair offset from the ruler
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("initiator")
    ap.add_argument("responder")
    ap.add_argument("out")
    ap.add_argument("--sessions", type=int, default=20)
    ap.add_argument("--frames", default="16,32,64")
    ap.add_argument("--channel", type=int, default=0, help="0: the social channel")
    a = ap.parse_args()
    i, r = Hci(a.initiator), Hci(a.responder)
    st, mac = cmd(r, 0x1D, b"\x01")
    if st != 0:
        sys.exit(f"RANGE.RESPOND failed: {st}")
    mac = mac[:6]
    print("responder AP", ":".join(f"{b:02x}" for b in mac), flush=True)
    time.sleep(1)
    try:
        for frames in [int(x) for x in a.frames.split(",")]:
            dists = []
            for k in range(a.sessions):
                rec = {"t": time.strftime("%H:%M:%S"), "frames_asked": frames, "session": k, **ftm(i, mac, a.channel, frames)}
                with open(a.out, "a") as f:
                    f.write(json.dumps(rec) + "\n")
                if "oneway_cm_uncal" in rec:
                    dists.append(rec["oneway_cm_uncal"])
                print(json.dumps({k_: v for k_, v in rec.items() if k_ != "frames"}), flush=True)
            if dists:
                print(f"frames {frames}: {len(dists)}/{a.sessions} sessions, uncalibrated one-way distance: median "
                      f"{statistics.median(dists):.0f} cm, spread (stdev across sessions) {statistics.pstdev(dists):.1f} cm, "
                      f"range {min(dists):.0f} to {max(dists):.0f} cm", flush=True)
    finally:
        cmd(r, 0x1D, b"\x00")


if __name__ == "__main__":
    main()
