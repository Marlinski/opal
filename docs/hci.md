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
| 2 | `phy_rate` | 0 = 1 Mb/s, 1 = 2 Mb/s DSSS; 2 = 6, 3 = 12, 4 = 24 Mb/s OFDM | 2 | at once |
| 3 | `social_channel` | 1–13 (every node must agree) | 6 | after a reboot |
| 4 | `trickle_imin_ms` | 10–10000 | 100 | at once |
| 5 | `trickle_imax_ms` | 10–60000 | 1000 | at once |
| 6 | `trickle_k` | 0–16 (0: never suppress) | 2 | at once |
| 7 | `trickle_delta` | 0–16 | 1 | at once |
| 8 | `privacy_epoch_s` | 10–86400 (every node must agree) | 900 | at once |
| 9 | `nbr_report` | 0 nobody, 1 mesh members and contacts, 2 anyone: who may read our table with `NBR.QUERY` | 1 | at once |
| 10 | `link_report_s` | 0–3600: period of the link reports sent in the beacons to each mesh with another member in range; 0 off | 0 | at once |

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
