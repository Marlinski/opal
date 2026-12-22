# OPAL

**OP**portunistic **A**d-hoc **L**ink protocol.

A low-level wireless protocol for ad hoc mesh communication between mobile devices, in the 2.4 GHz band.
Plug a small dongle into your phone: it discovers nearby neighbours that carry the same chip, links up with
them instantly and opportunistically, and exchanges data, with no access point, tower or cloud.

## Demo

![Testbed: a laptop with two ESP32-C6 on USB, and a phone with an ESP32-S3 on its USB-C port, on one table](docs/demo/testbed.jpg)

*The testbed: the PC is the laptop, with the two ESP32-C6 on its USB ports (left and right); the phone,
front, has the ESP32-S3 (external antenna) on a short USB-C cable. All on one table, a few tens of
centimetres apart.*

In the video, left: a OnePlus 9 Pro running the Android test app, with the ESP32-S3. Right: `opal-tui` on the
PC driving the two ESP32-C6 (PC-Alice, PC-Bob). Nothing else: no access point, no pairing, no Internet.
Recorded on 2026-12-22 with the firmware of the commit that added this video (default preset: stock Wi-Fi
PHY, 6 Mb/s OFDM, channel 6, 20 dBm; RSSI between −24 and −51 dBm). Figures are read off the video. In order:

1. **Discovery:** PC-Bob switches its radio on; the phone and PC-Alice list it straight away, name included.
2. **Group chat:** one public group frame reaches every neighbour, without any connection being set up.
3. **Encrypted unicast:** the first message to a neighbour needs no handshake (the key comes from the public
   keys in the beacons); the 802.11 ACK came back in 1.8 ms (phone) and 2.0 ms (PC).
4. **Ping:** 13.6 to 20.1 ms round trip, phone app → S3 → air → C6 → PC → and back, USB included.
5. **Photo, PC → phone:** 31.4 KB in 27 frames, 0.46 s on the sender's clock.
6. **Photo, phone → PC:** 31.3 KB (the app shrinks a photo to 800 px JPEG) in 27 frames, 0.74 s.
7. **Leaving:** PC-Bob goes silent; both other nodes drop it about 10 s later (rule: 10·Imax + 1 s after the
   last frame heard, and its last beacon came up to 1 s before the switch).

![OPAL demo: a phone with an ESP32-S3 and a PC with two ESP32-C6](docs/demo/opal-demo.gif)

*The whole demo, 89 s, one take ([MP4](docs/demo/opal-demo.mp4)).* It is a script: `tools/demo/demo.sh`
drives the phone (adb) and the PC client (tmux) and records both, `tools/demo/compose.sh` lays them out side
by side.

## Goals

- **Instant, opportunistic links:** neighbours are found and connected as they come into range, and dropped
  as they leave.
- **Good Wi-Fi neighbour:** OPAL shares the band with Wi-Fi and follows its CSMA/CA rules, so it never
  jams it (and meets the listen-before-talk rule of ETSI EN 300 328).
- **Built for ad hoc:** its own L2 (discovery, channel access, reliability; routing and multi-hop stay above) and, later, its own
  L1, instead of Wi-Fi's infrastructure-first design.
- **Just a network interface for the phone:** the dongle shows up as a USB network adapter (CDC-NCM), so
  apps use plain IP.

## Layout

| Path | What it is |
|---|---|
| `docs/whitepaper.html` | The yellow paper: why Wi-Fi is a poor fit for ad hoc, and the OPAL design |
| `docs/implementation.md` | How v1 is built, the wire format, and measured results |
| `components/opal/` | Protocol core in portable C (`src/`), plus the ESP-IDF port (`port/esp/`) |
| `firmware/opal_node/` | Firmware with a serial console, for ESP32-S3 and ESP32-C6 |
| `tests/host/` | Host simulator (many nodes, channels, loss) and the protocol test suite |
| `android/` | Android test app: plug a node into the phone, see neighbours, chat, ping, send photos |
| `tools/opal-tui/` | Terminal client in Rust for nodes on a PC's USB (several at once) |
| `tools/demo/` | Scripted demo (phone + PC), and the script that stitches the video |
| `tools/tmux_rec.py` | Records a tmux pane to a video, without filming the desktop |
| `tools/bench.py` | Drives several boards' consoles at once from a PC |
| `tools/hw_bench.py`, `tools/bench_report.py` | Hardware benchmark, and the report generator |
| `bench/YYYY-MM-DD/` | Benchmark runs: raw data, metadata and an HTML report (see `bench/README.md`) |

## Status

v1 runs on ESP32-S3 and ESP32-C6, on the stock Wi-Fi PHY (frames are ESP-NOW vendor action frames, so the
Wi-Fi hardware does CSMA/CA and the 802.11 ACK). Implemented: neighbour discovery with Trickle, zero-handshake
encrypted links (X25519 + AES-CCM), unicast, public and keyed group frames, beacon attributes, pairwise
channel rendezvous, and the privacy extension (epoch keys, contact recognition). Not yet: clusters with an
ambassador, opportunistic retransmission, multi-recipient frames, USB CDC-NCM to the phone, custom L1.
See `docs/implementation.md`.

## Build, test, flash

Host tests (needs CMake and OpenSSL):

```sh
cmake -S tests/host -B tests/host/build && cmake --build tests/host/build && tests/host/build/opal_tests
```

Firmware (ESP-IDF 6.1). Builds are selected with CMake presets (`firmware/opal_node/CMakePresets.json`):

```sh
cd firmware/opal_node
idf.py --preset s3 -p /dev/ttyACM0 flash monitor
idf.py --preset c6 -p /dev/ttyACM1 flash monitor
```

| Preset | Build |
|---|---|
| `s3`, `c6` | Default: every feature, 6 Mb/s OFDM, 20 dBm |
| `s3-minimal`, `c6-minimal` | Core only: no privacy extension, no channel rendezvous |
| `s3-1mbps`, `c6-1mbps` | Frames at 1 Mb/s DSSS (longest range, six times the airtime) |
| `s3-desk`, `c6-desk` | 2 dBm transmit power, for multi-node tests on one desk |

Each preset builds into `build/<preset>/`. A preset is `sdkconfig.defaults` plus one file from `profiles/`.
Every option is also in `idf.py --preset <p> menuconfig`, under *OPAL*:

| Option | Default | What it does |
|---|---|---|
| `OPAL_PRIVACY` | on | Privacy extension (rotating identities, contact recognition) |
| `OPAL_RENDEZVOUS` | on | Channel rendezvous service |
| `OPAL_SEEN_FILTER` | on | Seen filter in beacons (off only to measure its effect) |
| `OPAL_SOCIAL_CHANNEL` | 6 | Social channel |
| `OPAL_IMIN_MS`, `OPAL_IMAX_MS` | 100, 1000 | Trickle interval bounds |
| `OPAL_TRICKLE_K`, `OPAL_TRICKLE_DELTA` | 2, 1 | Trickle redundancy constant, neighbour-set change threshold |
| `OPAL_EPOCH_S` | 900 | Privacy epoch length, identical on every node |
| `OPAL_PHY_RATE_*` | 6 Mb/s | PHY rate of OPAL frames: 1, 2, 6, 12 or 24 Mb/s |
| `OPAL_TX_POWER_DBM` | 20 | Maximum transmit power |
| `OPAL_NODE_BENCH` | on | Benchmark console commands (`flood`, `quiet`, `rxcount`) |

The host build takes the feature switches as CMake options:
`cmake -S tests/host -B tests/host/build -DOPAL_PRIVACY=OFF -DOPAL_RENDEZVOUS=OFF -DOPAL_SEEN_FILTER=OFF`.
Tests that need a missing feature are skipped.

At the `opal>` prompt: `nbrs`, `send <slot|addr> <text>`, `bcast <text>`, `attr <type> <value>`,
`rdv <slot> [channel] [lease_s]`, `time <unix>` then `privacy on [epoch_s]`, `share <slot>`, `stats`,
`selftest`; `help` lists everything.

## Try it: phone app and PC client

Both talk to a node through the JSON interface of `firmware/opal_node` (`j <id> <op> [args]` on its USB
console, see `main/host_api.c`).

**Android** (`android/`, Android 8 and later, USB host): build with `./gradlew assembleDebug` (JDK 21) and
install `app/build/outputs/apk/debug/app-debug.apk`. Plugging a node into the phone's USB-C port opens the app.
Tabs: neighbours (signal, name, status, ping), chat (group, or encrypted to one neighbour, with photos), log,
and node (name and status published in beacons, privacy extension, counters). "Share" a picture from another
app to send it to the neighbour whose chat is open.

**PC** (`tools/opal-tui/`, Rust): `cargo build --release`, then

```sh
tools/opal-tui/target/release/opal-tui                                         # every S3/C6 on USB
tools/opal-tui/target/release/opal-tui /dev/ttyACM0=PC-Alice /dev/ttyACM1=PC-Bob   # or chosen ports and names
```

With no argument it opens every Espressif USB-Serial-JTAG port (USB `303a:1001`) and names each node
`PC-XXXX` after the end of its USB serial number (the chip's MAC address), so a board keeps its name.

Tab switches node, Up/Down picks the conversation, Enter sends. Commands: `/ping [n]`, `/file PATH`,
`/radio off|on` (the node goes silent and deaf, as if out of range), `/share`, `/rdv [channel] [s]`,
`/privacy on|off [epoch_s]`, `/name X`, `/status X`. Received files go to `~/Downloads/opal/`.

Conventions of these two clients, on top of OPAL (they are not part of the protocol): beacon attribute 1 is
the display name and 2 the status; a unicast payload starting with `0x01` is a ping, `0x02` a pong, `0x03` a
file header (id, size, frame count, MIME type, name) and `0x04` a 1200-byte file chunk; anything else is UTF-8
text. A file goes chunk after chunk, each one waiting for its 802.11 ACK (stop-and-wait, 3 retries).

## Hardware

- **ESP32-S3** (target): native USB OTG for the phone link, raw 802.11 and a known raw I/Q path. A
  WROOM-1U-N8R8 board (antenna connector, PSRAM) is the recommended one.
- **ESP32-C6:** a full OPAL node. Its USB-Serial-JTAG port also works on a phone (the app talks to it like to
  the S3); what it lacks is USB OTG, needed later for the CDC-NCM network link to the phone.
