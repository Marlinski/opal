# Ranging between OPAL nodes: what is possible on an ESP32-S3

Status: proposal, 2026-12-26. Nothing below is implemented yet; the numbers are from the literature unless
stated otherwise.

## Why signal strength cannot do it

Today a node's view of a neighbour is RSSI (and, since the link-table work, the share of its beacons
received). Distance from RSSI goes through a path-loss model, \(P(d) = P_0 - 10\,n \log_{10}(d/d_0) + X\), where
the shadowing term \(X\) has a standard deviation of 4–8 dB indoors. With \(n\) between 2 and 3, a 6 dB
error is a factor 1.6–2 on distance. A Kalman filter or an EWMA removes the fast noise, but most of \(X\)
is not noise: it is multipath fading, set by the geometry, the frequency and the body holding the phone,
and it stays as long as nothing moves. RSSI therefore gives proximity classes (touching, same room, far),
not a distance you can check against a ruler.

Ranging needs time or phase.

## The three ways to measure distance with a radio

| Method | What is measured | Resolution limit | Typical accuracy | On an ESP32-S3 |
|---|---|---|---|---|
| Round-trip time (802.11mc FTM) | Departure and arrival timestamps of a frame and its ACK | Bandwidth: 20 MHz separates paths 15 m apart; timestamp interpolation gives sub-ns precision, but the first path is biased by multipath | 1–2 m single channel [1, 2]; median 30 cm with four channels, taking the smallest RTT [3] | **Supported by ESP-IDF** (initiator and responder) [4] |
| Multi-carrier phase (InPhase, Bluetooth Channel Sounding) | Phase of an unmodulated tone, at many frequencies, in both directions | Phase gives precision far below a wavelength (12.3 cm); the frequency span (80 MHz) separates paths about 2 m apart | MAE 15 cm with 802.15.4 transceivers [5]; Bluetooth targets about 10 cm [6] | Possible only through the raw I/Q path (esp-sdr) [7]; transmit is experimental; LO behaviour unknown |
| Channel state information (Chronos) | Per-subcarrier channel from Wi-Fi training fields, stitched across bands | Total bandwidth stitched | Tens of cm on Intel 5300 cards [8] | CSI available in ESP-IDF, but a 2025 study found ESP32 CSI ranging unusable: CFO and symbol-timing offset not correctable [9] |

Why phase is so much more precise. A two-way phase measurement at frequency \(f\) gives
\(\varphi(f) = 4\pi f d / c \pmod{2\pi}\), once the two oscillators' offsets cancel (each side measures the
other's tone against its own LO; adding both measurements removes the LO phases if neither PLL relocks
between receiving and transmitting). The distance is the slope over frequency,
\(d = \frac{c}{4\pi}\,\frac{d\varphi}{df}\). With 1 MHz steps the result is unambiguous up to 150 m, and with
80 MHz of span the slope is estimated from 80 points: centimetre precision in line of sight. Multipath bends
the phase curve; super-resolution estimators (MUSIC, IFFT with peak search) separate the direct path when the
reflections are more than about 2 m longer, and the remaining error is what InPhase reports.

## Proposal: three stages, each useful on its own

### Stage 0: calibrate what we have (no firmware change, one afternoon)

At each ruler position, log RSSI and the beacon reception ratio of both directions for 30 s (`opal watch` or
the link reports). Fit \(P_0\) and \(n\) per node pair, and report the distance error of the fitted model.
This gives the baseline the other stages must beat, and a per-device RSSI offset that is useful for the
link tables anyway.

### Stage 1: FTM between OPAL nodes (days; expected 0.3–1 m)

ESP-IDF implements 802.11mc FTM on the S3: an initiator sends an FTM request to a responder, which answers
with timestamped frames, and the driver returns the RTT [4]. The work for OPAL:

1. **Responder.** FTM responders are SoftAPs in ESP-IDF. A node that agrees to be ranged opens a hidden
   SoftAP on the social channel for the session (ESP-NOW keeps working in AP+STA mode), then closes it.
   The request travels as an OPAL control message, so no Wi-Fi association or scanning is needed: the
   initiator already knows the responder's channel and MAC.
2. **Channel hopping.** HopFTM [3] repeats the session on several channels and keeps the smallest RTT:
   multipath only lengthens paths, so the minimum is the least biased. On ESP32-S3 hardware this cut the
   median error from 120 cm to 30 cm. OPAL's rendezvous mechanism already moves two nodes to another
   channel for a lease; ranging is a short rendezvous with FTM inside.
3. **Calibration.** Each chip adds a fixed delay; it is measured once at a known distance and subtracted
   (FTM literature calls it the RTT offset, and it can differ per channel [10]).
4. **Service.** `OPAL-RANGE.request(addr) → distance, spread, channels`, an HCI op and `opal range NODE`.
   The result can also feed the link tables, next to RSSI.

**First results, without a ruler** (bench/2026-12-27-ftm). The responder and the HCI ops are in place
(RANGE.RESPOND, RANGE.FTM; `tools/ftm_test.py`), and FTM runs next to ESP-NOW. The SoftAP has to be forced
to 20 MHz. A 32-frame session (about 2 s) repeats to 3–8 cm (1σ). The offset to calibrate stays put within
one boot and survives Wi-Fi restarts. It differs per channel, though, and every chip reset moves it by up to
about 2 m, the same in both directions; RF calibration has nothing to do with it. So until that boot delay is
pinned down, FTM measures changes in distance precisely, and absolute distance only after a calibration in
the same boot.

### Stage 2: two-way multi-carrier phase ranging (research; the path to about 10 cm)

The InPhase and Bluetooth Channel Sounding scheme, on the ESP32-S3's raw I/Q path (esp-sdr [7]): A transmits
a tone at \(f_k\) for a few hundred microseconds while B captures I/Q, then B transmits and A captures, then
both step to \(f_{k+1}\), 80 times across the band. Each side computes the tone's phase against its own LO;
the host adds the two, unwraps over frequency and fits the slope.

The scheme stands or falls on one hardware property, which is the first thing to test:

**Feasibility test.** Two S3s a fixed distance apart, one frequency. Repeat the A→B, B→A exchange 50 times.
If the sum \(\varphi_A + \varphi_B\) is stable (spread under about 10°), the PLL keeps its phase between
receive and transmit, and the scheme works; whether the PLL relocks between frequency steps does not matter,
because each step is self-contained. If the sum is random, the ESP32-S3 cannot do coherent two-way phase,
and stage 1 is the ceiling. Secondary risks: the raw transmit path is experimental, and timing the
turnaround precisely needs the radio under our control rather than the Wi-Fi driver.

**What the tools offer (checked 27 Dec 2026).** esp-sdr supports the S3: burst I/Q captures of up to
16 380 samples at 80, 40 or 16 MS/s, and a continuous stream decimated to 15.6–250 kS/s over USB. It is a
standalone firmware with its own serial protocol, licensed GPL-3.0, and it only receives. It says nothing
about phase coherence, lock detection ("there is no reliable lock indicator") or coexistence with Wi-Fi.
The transmit side can come from ESP-IDF's RF test functions (`CONFIG_ESP_PHY_ENABLE_CERT_TEST`):
`esp_phy_wifi_tx_tone(start, chan, backoff)` sends a continuous tone on a Wi-Fi channel. So the
feasibility test is in reach without writing a radio driver: one board sends a tone, the other captures
with esp-sdr. That half of the exchange shows whether a capture's phase is stable from burst to burst.
The full two-way test needs one chip to capture and then transmit without relocking its LO, so the
capture and the tone have to live in one firmware. Two costs before starting: the GPL licence of esp-sdr
if its code enters OPAL, and losing Wi-Fi on both boards while it runs.

Positive signs: ESPARGOS made ESP32 CSI phase-coherent across chips by sharing a reference clock and a phase
reference signal [11], so the RF chain itself holds phase; what is unknown is the turnaround between receive
and transmit inside one chip.

## The ruler experiment

- **Setup.** Two nodes on a table or the floor, antennas facing, line of sight. Positions every 10 cm from
  10 cm to 3 m, then every 50 cm to 8 m in a corridor; then the same with a person standing in between
  (non line of sight). Ground truth: the ruler, antenna to antenna.
- **Per position.** 30 s of RSSI and reception ratio both ways (stage 0); 20 FTM sessions on each of four
  channels (stage 1); and, if stage 2 passes its feasibility test, 20 phase sweeps.
- **Report.** Per method: bias, mean absolute error, 90th percentile, as a function of distance; error
  versus channel for FTM; raw samples kept. Same rules as the other bench reports (hardware, firmware,
  method, runs, raw data).

What I need from you: moving one node along the ruler at the positions above while I record, about one
minute per position, so roughly an hour for the line-of-sight series.

## References

1. V. Barral Vales et al., *Fine Time Measurement for the Internet of Things: A Practical Approach
   Using ESP32*, 2024. https://arxiv.org/abs/2401.16517
2. *Indoor Positioning with Wi-Fi Location: A Survey of IEEE 802.11mc/az/bk Fine Timing Measurement
   Research*, 2025. https://arxiv.org/pdf/2509.03901
3. Rösler et al., HopFTM (FTM ranging with channel hopping on ESP32-S3), TU Berlin, 2025.
   https://www.tkn.tu-berlin.de/bib/roesler2025improving/roesler2025improving.pdf
4. ESP-IDF FTM example (supported targets include ESP32-S3).
   https://github.com/espressif/esp-idf/blob/master/examples/wifi/ftm/README.md
5. Y. Schröder, L. Wolf et al., *InPhase: Phase-based Ranging and Localization*, ACM TOSN, 2022.
   https://doi.org/10.1145/3494542
6. Bluetooth SIG, *Bluetooth Channel Sounding: a step towards 10 cm ranging accuracy*.
   https://www.bluetooth.com/blog/bluetooth-channel-sounding-a-step-towards-10-cm-ranging-accuracy-for-secure-access-digital-key-and-proximity-services/
   and TI SWRA791, *Channel Sounding*. https://ti.com/lit/swra791
7. ESP-SDR (ESPARGOS). https://raw.githubusercontent.com/ESPARGOS/esp-sdr/main/README.md
8. D. Vasisht, S. Kumar, D. Katabi, *Decimeter-Level Localization with a Single WiFi Access Point*, NSDI 2016.
   https://www.usenix.org/conference/nsdi16/technical-sessions/presentation/vasisht
9. Hünecke, bachelor thesis on CSI-based ranging with Intel AC9260 and ESP32, TU Berlin, 2025.
   https://www.tkn.tu-berlin.de/bib/huenecke2025study/
10. B. K. P. Horn, notes on Wi-Fi FTM round-trip time (MIT CSAIL).
    https://people.csail.mit.edu/bkph/articles/FTMRTT.pdf
11. F. Euchner, S. ten Brink, *ESPARGOS: An Ultra Low-Cost, Realtime-Capable Multi-Antenna WiFi Channel
    Sounder*, 2025. https://arxiv.org/pdf/2502.09405
