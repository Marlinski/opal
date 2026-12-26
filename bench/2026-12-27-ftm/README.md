# FTM ranging between two ESP32-S3: what works without a ruler

Stage 1 of [docs/ranging.md](../../docs/ranging.md), the part that needs no ground truth. Can two OPAL
dongles run 802.11mc Fine Timing Measurement (FTM) next to ESP-NOW? How repeatable is a session? What
moves the offset that a calibration at a known distance would have to remove?

## Answer

- **FTM works between two S3 dongles while OPAL runs.** The responder opens a hidden SoftAP on the
  social channel. The initiator already knows its address, so there is no scan and no association.
  Every session succeeded, and 98–100% of the frames in a session carried a valid timestamp.
- **The AP must be set to 20 MHz.** The SoftAP defaults to 40 MHz on 2.4 GHz, and then every session
  ends with "no valid measurement" (raw/attempt1-40MHz).
- **The per-frame RTT is signed in practice.** The driver's delay compensation overshoots, so an
  uncalibrated pair reads below zero. The field is a `uint32_t` and has to be read as signed.
  0xFFFFFFFF marks an invalid frame.
- **Precision.** A single frame has a spread of about 40 cm one way. A session of 32 frames takes
  about 2 s. Between sessions the spread is 3–8 cm (1σ) on a quiet channel and 6–16 cm on channel 6.
  64 frames do no better than 32, so something other than frame count limits it from there.
- **The offset is stable within one boot and channel**: 120 sessions over 4 minutes stayed within
  ±5 cm in blocks of 10. A Wi-Fi restart does not move it (5 restarts: 90–103 cm).
- **A chip reset moves it, by up to 1.9 m** (A→B, ten boots: 73 to 258 cm). The boot-time RF
  calibration is not the cause: with it turned off (`CONFIG_ESP_PHY_RF_CAL_NONE`) the offset moves
  just as much.
- **Both directions move together.** After every boot, A→B minus B→A stays at 188 cm ± 7 (ten boots,
  both calibration modes). So each chip takes a delay at boot that is the same in both roles, plus a
  fixed difference between its initiator and responder roles. Ranging both ways does not cancel the
  boot delay.
- **The offset depends on the channel**: +52 cm on channel 1, +49 on 11, and −80 to +180 on 6 over
  the night.

**What this means for OPAL.** FTM gives about 5–10 cm precision for changes in distance within one
boot: tracking motion, or comparing two positions. An absolute distance needs an offset per chip,
per boot and per channel. A ruler calibration made once does not survive a reset. Two ways out to
test next:
1. Check, with a third board, that a chip's boot delay is common to all its links. If it is, one
   link of known length calibrates the chip for all its other links.
2. Look for the boot-time source in the S3 clock setup, and see whether it can be pinned or read back.

## Setup

| | |
|---|---|
| Hardware | 2 × ESP32-S3 dongles (USB serial 28:84:85:69:2A:BC = A, 28:84:85:69:2A:94 = B), on one desk, fixed positions, about 1 m apart (not measured), RSSI −71 to −81 dBm depending on channel |
| Firmware | opal_node at 802e1d1 plus this change (FTM HCI ops 0x1D/0x1E, `opal_esp_range.c`), ESP-IDF v6.1.1, `CONFIG_ESP_WIFI_FTM_ENABLE=y`, transmit power 20 dBm |
| Host | Arch Linux laptop, opald on both dongles, `tools/ftm_test.py` over the opald sockets |
| Channel | 6 (the social channel), except the channel runs |
| Session | `frm_count` 16, 32 or 64, `burst_period` 2 (200 ms); one session is one RANGE.FTM call |
| Distance | uncalibrated one-way distance = mean of the valid per-frame RTTs × c / 2 |
| When | night of 26–27 Dec 2026, nobody in the room |

## Runs (raw/)

| File | What | Sessions | Median (cm) | 1σ between sessions (cm) |
|---|---|---|---|---|
| repeat.jsonl | A→B, 16 / 32 / 64 frames, 20 sessions each | 60 | −80 | 10.3 / 6.2 / 7.5 |
| reverse.jsonl | B→A, 32 frames | 20 | −190 | 16.1 |
| channel_1.jsonl | A→B on channel 1, after a reboot | 20 | 52 | 3.0 |
| channel_11.jsonl | A→B on channel 11, after a reboot | 20 | 49 | 4.6 |
| channel_6.jsonl | A→B back on channel 6, after a reboot: rose from −100 to +60 during the run | 20 | −91 | 60.3 |
| drift_ch6.jsonl | A→B, 4 minutes, a few minutes later | 120 | 182 | 7.9 |
| boot{1..5}_{fwd,rev}.jsonl | both ways after each of 5 reboots | 10 each | fwd 135–258, rev −50–63 | 4–14 |
| calnone/ | the same with boot-time RF calibration off | 10 each | fwd 73–217, rev −111–22 | 6–14 |
| wifi_restart/ | A→B after 0..5 Wi-Fi restarts of A (RADIO.DEBUG 1), no reboot | 10 each | 90–103 | 6–13 |
| attempt1-40MHz/ | first try, SoftAP at its default 40 MHz: no valid measurement | 10 | — | — |

Every record keeps the driver's report and every frame's RTT (ps, signed) and RSSI.

## Reproduce

```sh
# both dongles on firmware with the FTM ops, opald running
python3 tools/ftm_test.py /run/opal/opal-2abc.sock /run/opal/opal-2a94.sock out.jsonl --sessions 20 --frames 16,32,64
```

## Limitations

- The distance was not measured, so nothing here measures accuracy. That needs the ruler experiment
  in docs/ranging.md, which also has to calibrate per boot and per channel.
- One pair of boards, one desk, one night. The channel 6 jump from −80 to +182 cm happened across
  reboots and channel changes, so it is not a clean drift measurement.
- The third board, which could test whether the boot delay is per chip, was on the phone.
