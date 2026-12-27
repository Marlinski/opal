# OPAL HCI: host–controller interface

Version 2 (`api` = 2 in `INFO`). The controller is the OPAL dongle (link layer, MAC, PHY); the host is
the PC or phone it is plugged into. The HCI carries the link-layer service primitives of
[architecture.md](architecture.md) §3, plus a few controller commands (information, firmware update).
It is binary only. A text console for humans shares the same USB serial port; host software ignores it.

## Transport

USB CDC-ACM (on the ESP32-S3 and C6: the chip's USB-Serial-JTAG port, VID 0x303a, PID 0x1001).

Each packet travels as `0x00 COBS(packet) 0x00`. Text (logs, the console) never contains 0x00, so a
reader tells packets from text byte by byte. An empty packet (`0x00 0x00`) is ignored and can be sent to
resynchronise. A packet is at most 1600 bytes before COBS.

Byte order: integers are little-endian, except the fields that are copied to or from the air as they are
(`proto`, service identifiers), which are big-endian. Addresses are 6 bytes, as on the air. Strings are a
length byte followed by UTF-8 bytes. `i8` is a signed byte.

## Packets from the host

| Code | Name | Body |
|---|---|---|
| 0x01–0x3F | command | `op` is the code; body `seq u8` then parameters. Answered by one `RSP` |
| 0x40 | UNITDATA.req | `tag u16, dst[6], proto u16be, sdu` — `tag` 0: no confirmation wanted |
| 0x41 | GROUP.req | `scope u8 (0 public, k: mesh slot k), proto u16be, sdu` |

## Packets from the controller

| Code | Name | Body |
|---|---|---|
| 0x80 | RSP | `op u8, seq u8, status i8, result...` — status 0 = success, negative = error (below) |
| 0x81 | UNITDATA.conf | `tag u16, delivered u8` |
| 0x82 | UNITDATA.ind | `src[6], rssi i8, proto u16be, sdu` |
| 0x83 | GROUP.ind | `src[6], rssi i8, scope u8 (0 public, k: mesh slot k), proto u16be, sdu` |
| 0x84 | NBR.ind | `event u8, slot u8, addr[6], pub[32], rssi i8, age_ms u32, svc_ver u16, away_ch u8, away_ms u32, contact i8, contact_name str, ratio u8, meshes u8` — `ratio`: % of its beacons received (0: unknown); `meshes`: bit k-1 = proved member of mesh slot k |
| 0x85 | SVC.ind | `addr[6], count u8`, then `count` times `id u32be, len u8, data[len]` |
| 0x86 | CHAN.ind | `state u8 (0 social, 1 rendezvous), channel u8, lease_ms u32, peer[6]` (zeros if none) |
| 0x87 | CONTACT.ind | `index u8, name str, from[6]` |
| 0x88 | FLOW.ind | `credits u8`: data requests the controller has taken from its USB buffer |
| 0x89 | LINKS.ind | `src[6], scope u8, count u8`, then `count` times `addr[6], rssi i8, ratio u8, age_ms u32`. Scope 0: answer to `NBR.QUERY` (count 0xFF: refused, no entries); scope k: periodic report received in mesh slot k |
| 0x8A | BOOT.ind | `reason u8` (ESP-IDF `esp_reset_reason_t`): the controller started; a host still connected attaches and registers again |

`NBR.ind` events: 0 new, 1 updated, 2 away, 3 back, 4 lost, 0xFF present (answer to `NBR.LIST`).
`SVC.ind` carries the complete set of the neighbour's services the host subscribed to, each time it
changes, and when the neighbour is first heard.

## Commands

| op | Name | Parameters | Result |
|---|---|---|---|
| 0x01 | INFO | — | `api u8, chip str, rev u16, firmware str, name str, addr[6], pub[32], channel u8, privacy u8, epoch u32, features u8, ota u8, pending_verify u8, partition str, credits u8` |
| 0x02 | ATTACH | — | — ; from now on events go to the HCI and the console stops printing them |
| 0x03 | NBR.LIST | — | `count u8`, after one `NBR.ind` (event 0xFF) per neighbour |
| 0x04 | SVC.REGISTER | `id u32be, data` | — |
| 0x05 | SVC.WITHDRAW | `id u32be` | — |
| 0x06 | SVC.SUBSCRIBE | `id u32be` (0xFFFFFFFF: all) | — |
| 0x07 | SVC.UNSUBSCRIBE | `id u32be` (0xFFFFFFFF: all) | — |
| 0x08 | GROUP.KEY | `key[16]`, or nothing to clear | — ; same as joining mesh slot 1 (kept for older hosts) |
| 0x09 | CHAN.RENDEZVOUS | `peer[6], channel u8, lease_ms u32` | — (testing; normally the driver's policy) |
| 0x0A | CHAN.END | — | — |
| 0x0B | PRIV.SET | `on u8, epoch_s u32` (0: keep) | — |
| 0x0C | TIME.SET | `unix_s u64` | — |
| 0x0D | CONTACT.SHARE | `addr[6]` | — |
| 0x0E | NAME.SET | `name str` | — (stored; applies after a reboot) |
| 0x0F | STATS | — | 15 × u32: tx beacon, data, group, fail, bytes; rx beacon, data, group, bad, auth fail, replay, unknown, foreign; suppressed, rotations |
| 0x10 | RADIO | `on u8` | — (testing: silent and deaf, as if out of range) |
| 0x11 | DISCOVERY | `imin_ms u32, imax_ms u32, k u8, delta u8` | — (testing) |
| 0x12 | CONFIG.GET | `id u8` (none: all) | `count u8`, then per setting: `id u8, value i32, min i32, max i32, default i32, flags u8, name str` |
| 0x13 | CONFIG.SET | `id u8, value i32` | the setting as applied (same layout, without `count`) |
| 0x14 | CONFIG.RESET | `id u8` (none: all) | — (back to the build default) |
| 0x15 | NBR.QUERY | `addr[6]` | — ; the neighbour's table arrives as `LINKS.ind` (scope 0), or nothing if it is out of range |
| 0x16 | MESH.JOIN | `key[16]` | `slot u8, id[4]`; kept in NVS, joined again at boot |
| 0x17 | MESH.LEAVE | `slot u8` | — |
| 0x18 | MESH.LIST | — | `count u8`, then `count` times `slot u8, id[4], members u8` (members in range) |
| 0x19 | PERF.TX | `dst[6], size u16, ms u16, rate u8, window u8` [, `to_host u8`] | `sent u32, acked u32, failed u32, us u32, queue_full u32, send_us u32, last_status i32, final_rate u8, n u8`, then `n` times `rate u8, attempts u32, first_ok u32` |
| 0x1A | PERF.RX | `reset u8` | `units u32, bytes u32, first_us u32, last_us u32` |
| 0x1B | CRYPTO.BENCH | `len u16, n u16` | `enc_us u32, dec_us u32, psa_enc_us u32, mismatches u32, selftest_failures u32` |
| 0x1C | RADIO.DEBUG | [`wedge u8`] | 8 × `u32` driver counters (see below) |
| 0x1D | RANGE.RESPOND | `on u8` | `ap_mac[6]` |
| 0x1E | RANGE.FTM | `ap_mac[6], channel u8, frames u8` | `status u8, rtt_raw_ns u32, rtt_est_ns u32, dist_cm u32, n u8, n × (rssi i8, rtt_ps u32)` |
| 0x1F | RADIO.RC | `dst[6]` | `cur u8, n u8, n × (rate u8, p u16, dt_us u32, age_ms u32)` |
| 0x30 | OTA.BEGIN | `size u32` | `max u32, partition str` (erases first: a few seconds) |
| 0x31 | OTA.DATA | `offset u32, data` (≤ 1024 bytes) | `next u32` (on error, the offset to resend from) |
| 0x32 | OTA.END | `sha256[32]` of the whole image | — ; the image becomes the boot image |
| 0x33 | OTA.ABORT | — | — |
| 0x34 | REBOOT | — | — (answered, then the controller restarts) |

### Settings

Runtime settings, tunable without reflashing and kept in the controller's flash (NVS) across reboots.
The build options give the defaults; CONFIG.RESET returns to them. Flag 0x01: takes effect after a
reboot. The features (privacy extension, rendezvous, seen filter) stay build options: they decide what
code is compiled in.

| id | name | range | default | applies |
|---|---|---|---|---|
| 1 | `tx_power_dbm` | 2–20 | 20 | at once |
| 2 | `phy_rate` | unicast rate: 0 automatic per neighbour; else 1 + an index in the rate table: 1–2 = 1, 2 Mb/s DSSS; 3–10 = 6, 9, 12, 18, 24, 36, 48, 54 Mb/s OFDM; 11–18 = MCS0–7; 19–26 = MCS0–7 with the short guard interval. Beacons and group frames stay at the base rate (build option, 6 Mb/s) | 0 | at once |
| 3 | `social_channel` | 1–13 (every node must agree) | 6 | after a reboot |
| 4 | `trickle_imin_ms` | 10–10000 | 100 | at once |
| 5 | `trickle_imax_ms` | 10–60000 | 1000 | at once |
| 6 | `trickle_k` | 0–16 (0: never suppress) | 2 | at once |
| 7 | `trickle_delta` | 0–16 | 1 | at once |
| 8 | `privacy_epoch_s` | 10–86400 (every node must agree) | 900 | at once |
| 9 | `nbr_report` | 0 nobody, 1 mesh members and contacts, 2 anyone: who may read our table with `NBR.QUERY` | 1 | at once |
| 10 | `link_report_s` | 0–3600: period of the link reports sent in the beacons to each mesh with another member in range; 0 off | 0 | at once |
| 11 | `tx_window` | 1–8: unicast frames handed to the radio before the first is confirmed. 2 is ~60% faster but locks the ESP-NOW driver up about once per 12 000–33 000 frames, whatever the rate and retries (recovered by a controller reset): for tests | 1 | at once |

**Automatic rate.** Per neighbour, the controller keeps the first-attempt success ratio of each rate
(averaged every 25 ms, weight 1/4) and, for frames sent alone, the time from send to confirmation
(weight 1/8), which includes the driver's own retries. It uses the rate with the best goodput, counting
about 0.5 ms of fixed cost per frame, and leaves the current rate only for one 10% better. It sends a
block of 5 probes one step up every 50 frames (every 10 while the step above was never measured), or
now and then one step down. A step whose probe failed rests 100 ms, doubling at each failure up to 3.2 s;
a rise of 6 dB in the averaged signal ends the rests. Two failures in a row at the current rate step down
at once. A fall of 10 dB in the averaged signal starts again from a guess made from the signal. A failed
frame is tried again two steps down, then at the base rate, before the core hears of a failure. The ladder: 6 Mb/s, MCS1–7, MCS7
with the short guard interval.

**Test operations (0x19–0x1F)** need no host in the data path: PERF.TX generates `size`-byte unicast
frames on the controller for `ms` milliseconds (100–4000) at `rate` (255 automatic, 0 the setting, else
as `phy_rate`) with `window` in flight, then restores the settings. The receiving controller counts them
(protocol 0x88B6, read with PERF.RX) or, with `to_host` 1, hands them to its host as 0x88B5 UNITDATA.ind.
CRYPTO.BENCH times AES-CCM on `len` bytes `n` times, and checks the hardware path against the generic
one. RADIO.DEBUG returns and resets: sends, send callbacks, rate changes (low 16 bits) and failed sends
(high 16), then frames in flight | watchdog firings << 8 | Wi-Fi restarts << 12 | last send error << 16,
then µs per rate change | task loop turns << 8 | task stage << 28, then the mean µs spent in the send
call, from a callback to the next send, and from a send to its callback. With `wedge` 1 every send fails
until the stuck-driver recovery restarts Wi-Fi: a test of that recovery. 2 and 3 turn retries at a more
robust rate off and on again (a test: a fixed rate then never changes); 4 and 5 hold a peer's rate
change until nothing is in flight, and stop doing so. Three more `u32` follow the eight: the times bytes
were rescued from a stalled USB receive FIFO, the frames held back for a rate change, and the rate
controller restarts after a fall in signal.

RANGE.RESPOND opens (1) or closes (0) a hidden SoftAP on the current channel that answers 802.11mc FTM
requests, and gives its address; RANGE.FTM runs one FTM session against such an address (`channel` 0:
ours; `frames` 0, 16, 24, 32 or 64) and returns the driver's report with every frame's RTT and RSSI.
Both are for the ranging feasibility tests (docs/ranging.md). RADIO.RC shows the automatic rate
controller of one neighbour: its current step and, per step, the first-attempt success ratio (0–1024),
the measured send-to-confirmation time of a lone frame, and how old that measurement is.

**Stuck driver.** If no send callback comes for 1 s with frames in flight, they are confirmed as failed
(watchdog). Twice in a row, or 1 s of sends refused for lack of memory, and the controller restarts
Wi-Fi and ESP-NOW; neighbours are re-added as frames go to them. Stuck again within 10 s of that, and
the controller resets (the host sees a controller restart). With one frame in flight this has not been
seen; with two it happens about once per 12 000 frames, and only the reset clears it.

A host should read the list with CONFIG.GET rather than hard-code it: names, ranges and defaults come
with it.

### Flow control

The controller's USB-Serial-JTAG driver drops bytes when its receive buffer is full: there is no backpressure
on USB. Data requests (UNITDATA.req, GROUP.req) therefore use credits, as in Bluetooth HCI. INFO gives the
number (8 on the current firmware: 8 full packets fit the 16 KB buffer); the host keeps at most that many data
requests unreturned, and FLOW.ind returns them once the controller has read them, whether the radio took
them or not. A host that has not read INFO sends one at a time. Commands need no credit: the host waits for
each response. Frames are delimited by zeros and a zero always starts a packet, so a host can resynchronise
at any time by sending `0x00 0x00`.

## Status codes

0 success; −1 bad argument; −2 no such neighbour; −3 neighbour away; −4 busy; −5 no memory or budget
exceeded; −6 radio; −7 wrong state; −8 crypto; −9 time not set; −10 feature not built; −20 unknown
command; −21 malformed packet; −22 unknown setting; −23 value out of range; −24 setting could not be
applied (the previous value is kept); −30 no OTA partition (the node needs one USB flash); −31 image rejected
(wrong chip or corrupted); −32 SHA-256 mismatch; −33 unexpected offset; −34 flash error.

## Firmware update

`OTA.BEGIN`, then `OTA.DATA` in order, each waiting for its `RSP` (the reply carries the next offset to
send, so a lost or rejected chunk is resent), then `OTA.END`, then `REBOOT`. The new image stays
"pending verify" until it receives its first HCI command, or has run for two minutes; if it reboots
before that, the bootloader returns to the previous image. Updating needs the two-slot partition table,
which only a USB flash can install.
