# OPAL v1: implementation notes

> Historical: this describes the first version (22 December 2026), before the protocol identifier,
> service advertisement and the binary HCI. The current implementation is described in the
> [technical paper](technical.html), the host interface in [hci.md](hci.md).

This describes the first implementation: what it runs on, how it maps onto the design of the yellow
paper, the wire format, where it departs from the paper, and what was measured.

## Architecture

```
firmware/opal_node      console app (S3 and C6, same source)
        |  opal.h API, under opal_esp_lock()
components/opal/src     protocol core, portable C, single-threaded, no OS calls
        |  opal_port.h: now_ms, random, tx, set_channel, set_address, load/store
components/opal/port/esp   ESP-NOW + NVS + one FreeRTOS task      tests/host/sim.c   simulator
```

The core never blocks and never calls the OS. The platform feeds it received frames (`opal_input`),
transmit completions (`opal_tx_done`) and time (`opal_poll`, which returns when to call it next). The
same core runs on the chips and in the host simulator, which is how most of the protocol was tested.

**Radio (v1).** Frames are ESP-NOW vendor-specific action frames. The Wi-Fi hardware does carrier sense,
backoff, the NAV and the 802.11 ACK, so OPAL is a regular citizen of the channel. The radio's MAC address
is the OPAL address, so the hardware acknowledges frames addressed to it. Frames go out at 6 Mb/s OFDM.
Power save is off: the radio always listens.

**Crypto.** X25519, HKDF-SHA-256, HMAC-SHA-256, AES-128-CCM with an 8-byte tag. On the chips: PSA Crypto
(mbedTLS 4, AES and SHA in hardware). On the host: OpenSSL. `selftest` runs the same RFC test vectors on
both, so the two backends are known to agree.

## Wire format

Every frame starts with a 5-byte header: `'O' 'P' | version<<4 | type | flags | priority`.

| Type | Body |
|---|---|
| Beacon (1) | public key (32), seq (4), attribute version (2), home channel (1), TLVs |
| Data (2) | link id (4), seq (4), AES-CCM(inner type (1) + payload), tag (8) |
| Group (3) | group id (4, 0 = public), seq (4), payload, or AES-CCM ciphertext + tag under the group key |

Beacon TLVs: attribute `[type][value]`, away `[channel][ms]`, recognition tag (8), epoch (4), seen
filter (16). Data inner types: user data, rendezvous request / ack / nak / end, contact share.

Keys and identifiers:

- `addr = trunc48(SHA-256("opal-addr" ‖ P))`, locally administered bit set. A beacon whose source MAC is
  not `addr(P)` is dropped.
- `K_AB ‖ lid = HKDF(salt = P_min ‖ P_max, ikm = X25519(s, P_peer), info = "opal-link-v1")[0..20]`.
- Data nonce: `seq ‖ direction ‖ 0⁸`, where direction is 0 for the sender with the smaller public key. The
  AAD is the header, link id and seq.
- Group nonce: `sender address ‖ seq ‖ 'G' 0 0`.
- Sequence numbers are per sender and persisted: a block of 4096 is reserved in NVS ahead of use, so a
  reboot never reuses a nonce.

## Where v1 departs from the paper, and why

These came out of testing. They should go back into the paper.

1. **Seen filter in every beacon.** Trickle counts a beacon as consistent when its sender sees nothing
   new. But if node X missed node Y, Y keeps hearing consistent beacons and stays silent, so X cannot find
   Y for seconds. The same happens after a reboot: neighbours think they already know the node. Each
   beacon now carries a 16-byte Bloom filter of the neighbours its sender has heard. A node that does not
   find itself in a beacon's filter answers at once. With 6 nodes and 30% frame loss, the time to a full
   mesh fell from 8.4 s to 225 ms.
2. **Liveness floor.** Suppression must never silence a node for long enough that its neighbours declare
   it lost. A node always transmits at least every 2 Imax. The neighbour timeout is 10 Imax + 1 s, and
   three unacknowledged unicasts in a row also mark a neighbour lost (seen within 15 ms in the tests).
3. **Imax 1 s, not seconds.** When two *settled* nodes walk into range, neither is a newcomer in its own
   view, so discovery waits for the next beacon of either: up to 1.5 Imax. With Imax = 1 s, the mean
   encounter latency is 421 ms. Beacons cost about 0.16 ms of airtime each at 6 Mb/s. The paper's
   "discovery in one frame" holds for a newcomer, not for an encounter.
4. **Links are derived lazily.** X25519 takes 87 ms on the S3 at 240 MHz and 122 ms on the C6 with
   mbedTLS. A link is derived on its first unicast, never in the discovery path, and an epoch rotation only
   invalidates links. A faster X25519 implementation is the obvious next optimisation.
5. **Privacy: the address is `addr(P(e))`.** The paper derives a separate MAC address from S_e. Deriving
   it from the epoch key keeps the address bound to the key. The recognition tag includes P(e), so a
   contact checks a new key against each recognition key it holds. That costs one HMAC per contact, once
   per neighbour per epoch, not the constant-time table lookup the paper describes. A new epoch identity
   also starts its sequence numbers at a random point, so the counter does not link two epochs.
6. **Rendezvous handshake.** A request is acknowledged by an encrypted ACK. The accepting node switches
   only once its ACK is acknowledged at the 802.11 level, and the proposer switches after its away beacon
   goes out. If the peer is not heard on the new channel within 1.5 s, the node returns. Simultaneous
   proposals are settled by the priority byte.

## Measured

The reference measurements, with their method and raw data, are the benchmark runs in `bench/` (latest:
`bench/2026-12-22/report.html`). The numbers below are from development and are kept for context.

On the host simulator (`tests/host`, 264 checks, under AddressSanitizer and UBSan):

| Case | Result |
|---|---|
| Two nodes powered on together | mutual discovery in 6 ms |
| Newcomer joining a settled group of 3 | full mesh in 19 ms |
| Two settled nodes meeting (200 encounters, Imax 1 s) | mean 421 ms, worst 1074 ms |
| Attribute change, from a settled state | propagated in 2 ms |
| 20 nodes, 60 s steady state | 50% of beacons suppressed, no spurious loss |
| 6 nodes, 30% frame loss | full mesh in 225 ms, no spurious loss over 60 s |
| Neighbour gone, during traffic | declared lost after 15 ms |

On hardware (ESP32-S3 at 240 MHz and ESP32-C6 on the same desk, RSSI about −40 dBm, channel 6):

| Case | Result |
|---|---|
| Crypto known-answer tests | pass on both chips |
| C6 reboot → S3 discovered (chip clock, 15 runs) | median 19 ms, max 32 ms |
| Unicast both ways, with ACK | ok; 50 of 50 frames in a burst |
| Public and keyed group frames; wrong key ignored | ok |
| Attribute published on the S3 → seen on the C6 | ok |
| Rendezvous on channel 11, data there, return after the lease | ok |
| Privacy: epoch rotation, contact recognised, unicast to the new address | ok |
| X25519 | 87 ms (S3, 240 MHz), 122 ms (C6, 160 MHz) |

## Not yet implemented

Clusters with an ambassador and member visits; opportunistic retransmission (needs promiscuous
reception); multi-recipient frames; holding frames for away neighbours (v1 returns `OPAL_ERR_AWAY`);
shared channel sensing; USB CDC-NCM to the phone; the custom L1.
