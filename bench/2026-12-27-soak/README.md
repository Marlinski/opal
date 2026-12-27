# One-hour soak, two ESP32-S3 dongles

Does the stack stay up and leak-free under mixed load? Firmware 308bfbf on both dongles, opald with
the reply-slot fix, night of 27 Dec 2026 (01:10–02:10). Placement and link as in the L2 rate
benchmark of the same night (−81 dBm at 20 dBm).

## Result

61 cycles, 488 steps, **no step failed**. Neither dongle had a watchdog firing, a Wi-Fi restart, a
USB receive rescue or a rate-controller restart. Free internal heap stayed flat: A 205 204–205 344
bytes, B 205 512–205 776, with no trend.

| Step, every cycle | Goodput over 61 cycles |
|---|---|
| on-chip, automatic rate, A → B, 4 s | median 6.14 Mb/s (5.58–6.33) |
| on-chip, automatic rate, B → A, 4 s | median 6.06 Mb/s (5.70–6.35) |
| on-chip, automatic rate, A at 8 dBm, 3 s | median 2.90 Mb/s (2.59–3.09) |

## A cycle (`tools/soak.py`)

1. Host to host through both dongles, A → B then B → A, 2 s of warm-up and 20 s of measurement each
   (`l2_perf.py`, window 8, one confirmation in 32).
2. On-chip generator with automatic rate, A → B then B → A (`radio_perf.py`, 4 s, one frame in flight).
3. Two FTM sessions of 16 frames (the responder SoftAP opened and closed again).
4. A's transmit power to 8 dBm, 3 s of on-chip traffic with automatic rate, transmit power back to the
   default.
5. RADIO.DEBUG on both dongles: heap, watchdog, Wi-Fi restarts, USB rescues, rate-controller restarts.

Raw data: `raw/soak.jsonl` (one record per cycle, the last output line of every step) and
`raw/console.log`.

## Limitations

- One hour, one pair, one placement. The host-to-host step's output line was cut to 160 characters,
  so its goodput is not in the log; only its success is.
- Automatic rate after the power drop starts from rates learned at 20 dBm: the 2.9 Mb/s includes the
  time to step down.
