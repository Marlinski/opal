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
- **Built for ad hoc:** its own L2 (discovery, channel access, reliability, multi-hop) and, later, its own
  L1, instead of Wi-Fi's infrastructure-first design.
- **Just a network interface for the phone:** the dongle shows up as a USB network adapter (CDC-NCM), so
  apps use plain IP.

## Plan

1. **L2 on stock Wi-Fi.** Raw 802.11 frames (`esp_wifi_80211_tx`) and promiscuous receive: beacons for
   discovery, a neighbour table, then channel access, reliability and routing. The Wi-Fi hardware does the
   CSMA/CA.
2. **USB to the phone.** TinyUSB CDC-NCM: the phone sees a network interface.
3. **Custom L1 (research).** A waveform built for ad hoc (for example narrowband for range), prototyped on a
   PC SDR first, then played from the ESP32-S3's radio as raw I/Q (as in esp-sdr / NoModem). Each burst is
   preceded by a Wi-Fi CTS-to-self, so Wi-Fi stations stay quiet for its duration.

## Hardware

- **ESP32-S3** (target): native USB OTG for the phone link, raw 802.11 and a known raw I/Q path. A
  WROOM-1U-N8R8 board (antenna connector, PSRAM) is the recommended one.
- **ESP32-C6:** fine as a test peer for step 1 (no USB OTG, so not as the phone dongle).

## Status

Nothing yet: design and first prototype (beacons and a neighbour list) to come.
