# OPAL

**OP**portunistic **A**d-hoc **L**ink protocol.

A low-level wireless protocol for ad hoc mesh communication between mobile devices, in the 2.4 GHz band.
Plug a small dongle into your phone: it discovers nearby neighbours that carry the same chip, links up with
them instantly and opportunistically, and exchanges data, with no access point, tower or cloud.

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

## Hardware

- **ESP32-S3** (target): native USB OTG for the phone link, raw 802.11 and a known raw I/Q path. A
  WROOM-1U-N8R8 board (antenna connector, PSRAM) is the recommended one.
- **ESP32-C6:** a full OPAL node for testing (no USB OTG, so not as the phone dongle).
