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
- **Just a network interface:** plugged into a PC or a phone, the dongle becomes an IP interface whose
  addresses derive from the node's key, so `ping`, `ssh`, `nc` and any app work across the mesh unchanged.

## Layout

| Path | What it is |
|---|---|
| `docs/whitepaper.html` | The yellow paper: why Wi-Fi is a poor fit for ad hoc, the OPAL design and the reasoning behind it |
| `docs/technical.html` | The technical paper: the implemented stack, layer by layer (services, frames, HCI, opald, IP, settings, OTA) |
| `docs/architecture.md` | Layering rules, link-layer services and identifiers, in short |
| `docs/hci.md` | The host–controller interface: every packet, command and setting, byte by byte |
| `docs/implementation.md` | How v1 was first built, and its first measurements |
| `components/opal/` | Protocol core in portable C (`src/`), plus the ESP-IDF port (`port/esp/`) |
| `firmware/opal_node/` | Controller firmware for ESP32-S3 and ESP32-C6: binary HCI, settings, OTA, a text console |
| `tests/host/` | Host simulator (many nodes, channels, loss) and the protocol test suite |
| `tools/opald/` | Linux daemon, one per dongle: the `opal-XXXX` IP interface and the HCI control socket |
| `dist/` | udev rule, systemd unit and installer for opald |
| `tools/opal-hci/` | Rust HCI library (used by opald and opal) |
| `tools/opal/` | `opal`: the mesh from the command line (`opal get nodes`, ...), and a terminal messenger with no argument |
| `tools/opal_hci.py` | HCI from Python: info, neighbours, link test, settings, firmware update |
| `android/` | Android app: VPN-based IP interface, neighbours, chat, photos, radio settings, firmware update |
| `tools/demo/`, `tools/tmux_rec.py` | Scripted demo (phone + PC), video stitching, tmux recording |
| `tools/*_report.py`, `tools/hw_bench.py`, `tools/ip_netns_test.sh` | Benchmarks and their report generators |
| `bench/YYYY-MM-DD[-label]/` | Benchmark runs: raw data, setup and an HTML report (see `bench/README.md`) |

## Status

v1 runs on ESP32-S3 and ESP32-C6, on the stock Wi-Fi PHY (frames are ESP-NOW vendor action frames, so the
Wi-Fi hardware does CSMA/CA and the 802.11 ACK). Implemented: neighbour discovery with Trickle, zero-handshake
encrypted links (X25519 + AES-CCM), unicast, public and keyed group frames, each carrying a 16-bit protocol
identifier (EtherType), service advertisement in beacons, pairwise channel rendezvous, the privacy extension
(epoch keys, contact recognition); a binary host–controller interface with flow control, runtime settings
and firmware update with rollback; IPv6 and IPv4 over OPAL on Linux (opald) and Android (VPN service).
Not yet: the driver's automatic channel policy, clusters with an ambassador, opportunistic retransmission,
multi-recipient frames, rate adaptation, custom L1. See `docs/technical.html`.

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

The first flash must be over USB (`flash`, not `app-flash`), since it writes the partition table with the two
update slots; later updates can come from the host (`opal update`, the app, or `opal_hci.py ota`).
A board stuck in the bootloader: hold BOOT while plugging it in, flash with `--before no-reset`, and restart
it with `--after watchdog-reset`.

Radio and discovery parameters are runtime settings, kept in the board's flash and changed without
reflashing (the Kconfig values above are only their defaults):

```sh
python3 tools/opal_hci.py config /dev/ttyACM0                    # list: value, range, default
python3 tools/opal_hci.py config /dev/ttyACM0 tx_power_dbm 10    # set (applied at once)
python3 tools/opal_hci.py config /dev/ttyACM0 tx_power_dbm reset # back to the default
```

Settings: `tx_power_dbm`, `phy_rate`, `social_channel` (after reboot), `trickle_imin_ms`, `trickle_imax_ms`,
`trickle_k`, `trickle_delta`, `privacy_epoch_s`, `nbr_report` (who may read this node's neighbour table:
0 nobody, 1 mesh members and contacts, 2 anyone), `link_report_s` (periodic link reports to the meshes, 0 = off). The same with `opal set` (or `/set` in its TUI) and from the app (Radio settings).

A text console for humans shares the USB port (host software ignores it). At the `opal>` prompt: `nbrs`,
`send <slot|addr> <text>`, `bcast <text>`, `svc add <name> [data]`, `rdv <slot> [channel] [lease_s]`,
`time <unix>` then `privacy on [epoch_s]`, `share <slot>`, `stats`, `selftest`; `help` lists everything.

## Try it: IP over OPAL

**Linux.** Install opald once (needs root: builds it, installs the udev rule and the systemd unit):

```sh
sudo dist/install.sh
```

From then on each dongle plugged in gets its own `opald@ttyACMx` service and its own interface, named after
the board's USB serial (`opal-2abc`), with addresses derived from the node's key: `fd4f:5041:4c00::/64`,
`fe80::/64` and `10.0.0.0/8`. Neighbours appear as host routes, and in `/run/opal/opal-2abc.hosts` with the
names they advertise:

```sh
ip -br addr show opal-2abc
ping -6 fd4f:5041:4c00::…        # or any neighbour's address from the hosts file
nc -6 -l 9000                     # on one side; nc -6 <addr> 9000 on the other
```

Without installing: `sudo tools/opald/target/release/opald /dev/ttyACM0` (`--no-ipv4`, `--ifname`,
`--run-dir`). `tools/ip_netns_test.sh` runs two dongles in two network namespaces on one PC.

**`opal`, on the PC** (`tools/opal/`, Rust): `cargo build --release`, then put
`tools/opal/target/release/opal` on your PATH. It talks to the dongles through opald's control sockets.

```sh
opal get devices            # the dongles on this computer: chip, firmware, addresses, channel, privacy
opal get nodes              # every node heard, across all dongles: name, addresses, signal, services
opal get services           # what each node advertises
opal describe phone         # one node in full (by name, OPAL address, prefix of it, or IP address)
opal describe device 2abc   # one dongle in full: settings and counters too
ssh me@$(opal ip phone)     # a node's address (-4 for IPv4, --ll for link-local)
opal ping phone -c 3        # ping through the dongle that hears it best
opal watch                  # live: nodes appearing, leaving, changing services
opal set tx_power_dbm 10 -d 2abc

opal mesh new               # create a mesh (random key) on every dongle here; prints the key to share
opal mesh join KEY          # join it from another machine (or any passphrase); kept across reboots
opal get meshes             # meshes joined, and members in range
opal get links              # node × node RSSI matrix (--ratio: % of beacons received)
opal get links phone        # one row: the phone's own links, asked over the air
opal set link_report_s 10   # members then send their tables in their beacons every 10 s, encrypted to the mesh;
opal get links --passive 30 # ... and the matrix fills by listening only
```

A node answers `get links` only to members of a common mesh and its contacts, unless its `nbr_report` says
otherwise. The beacon format, meshes and link reports are specified in the yellow paper (§5.2, §5.6).

Also `opal get settings`, `opal get stats`, `opal name X`, `opal status X`, `opal advertise SERVICE [DATA]`,
`opal withdraw SERVICE`, `opal radio on|off`, `opal privacy on|off`, `opal update FIRMWARE.bin`, `opal reboot`;
`-o json` (or `wide`) on any `get`; `-d DEV` to pick a dongle; `opal --help` for the list.

With no argument, `opal` opens a small messenger over IP (UDP 4242 messages, TCP 4243 files) that takes the
neighbour list and names from the link layer (`opal --name Alice` to choose the name it advertises). Tab
switches dongle, Up/Down picks the conversation, Enter sends. Commands: `/ping [n]`, `/file PATH`, `/name X`,
`/status X`, `/radio on|off`, `/privacy on|off [epoch_s]`, `/set [NAME [VALUE|default]]`,
`/update FIRMWARE.bin`. Received files go to `~/Downloads/opal/`.

**Android** (`android/`, Android 8 and later, USB host): build with `./gradlew assembleDebug` (JDK 21; the
firmware images in `firmware/opal_node/build/` are bundled for updates) and install
`app/build/outputs/apk/debug/app-debug.apk`. Plugging a node into the phone opens the app; after a one-time
VPN consent the phone has the same OPAL addresses as a PC, for the OPAL prefixes only (other traffic is
untouched). Tabs: neighbours, chat (group, or to one neighbour, with photos), log, and node (name and status,
privacy, radio settings, counters, firmware update).

The app and the `opal` TUI speak the same protocol and interoperate; it is described in the technical paper.

## Hardware

- **ESP32-S3** (target): native USB OTG for the phone link, raw 802.11 and a known raw I/Q path. A
  WROOM-1U-N8R8 board (antenna connector, PSRAM) is the recommended one.
- **ESP32-C6:** a full OPAL node. Its USB-Serial-JTAG port also works on a phone (the app talks to it like to
  the S3); what it lacks is USB OTG, which a later native USB network function would need.
- **Flash:** 4 MB is enough for the two update slots (`partitions.csv`).
