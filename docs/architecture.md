# OPAL architecture: layers and services

Status: draft, 23 December 2026, updated 26 December. This document is the reference for how OPAL's pieces sit on top of
each other. The yellow paper and the code follow it; where the v1 code differs, the difference is
listed at the end.

## 1. Rules

1. **Strict layering.** A layer offers services through primitives (requests down; confirmations and
   indications up). It never reads the content of the data units it carries.
2. **Multiplexing is explicit.** Every data unit handed to the link layer carries a protocol identifier.
   Nothing is ever recognised by looking at its first bytes.
3. **Cross-layer information goes through a service.** For example, the IP adaptation derives addresses
   from the neighbours' public keys, which it reads from the discovery service, the way SLAAC reads a MAC
   address from an interface.
4. **Mechanism in the link layer, policy in the driver.** Primitives such as "switch channel" exist; when to
   use them is decided automatically by the driver, and exposed only for testing.

## 2. The stack

```
 ┌──────────────────────────────────────────────┬────────────────────────────────┐
 │ applications: nc, ssh, the OPAL test app     │ applications directly on L2    │
 │ TCP / UDP                                    │ (own protocol identifier),     │
 │ IPv4 / IPv6                                  │ e.g. L2 ping, bench tools      │
 │ IP-over-OPAL adaptation                      │                                │
 ╞════════════ OPAL data services ══════════════╧═══╤══ OPAL discovery services ══╡
 │ OPAL link layer                                  │                             │
 │   protocol multiplexing, link security,          │  neighbour discovery,       │
 │   unicast / group framing                        │  service advertisement      │
 │   ─ internal: channel coordination, privacy ─    │                             │
 ╞════════════ MAC service ═════════════════════════╧═════════════════════════════╡
 │ MAC: CSMA/CA, immediate ACK and retries, link addresses                        │
 │      v1: 802.11 DCF through ESP-NOW vendor action frames;  later: OPAL's own   │
 ├────────────────────────────────────────────────────────────────────────────────┤
 │ PHY  v1: 802.11 OFDM, 6 Mb/s, 2.4 GHz;  later: OPAL's own                      │
 └────────────────────────────────────────────────────────────────────────────────┘
```

## 3. Link-layer services

| # | Service | Primitives (request ↓ / indication, confirmation ↑) | Properties |
|---|---|---|---|
| S1 | **Neighbour discovery** | ↑ `NBR.ind(event, link_addr, pub, rssi, ratio, meshes)` (new, updated, away, back, lost) · ↓ `NBR.list` · ↓ `NBR.query(addr)` ↑ `LINKS.ind(src, scope, links)` | Trickle-paced beacons with a seen filter; `pub` is the X25519 key that also keys the links. `ratio` = share of the neighbour's beacons received (beacon counter). A neighbour's own table: on request over the encrypted link (policy `nbr_report`), or periodically in the beacons of a common mesh (`link_report_s`, off by default) |
| S2 | **Service advertisement** | ↓ `SVC.register(service_id, data)` · `SVC.withdraw(service_id)` · `SVC.subscribe(service_id)` ↑ `SVC.ind(link_addr, service_id, data)` | A few bytes per service carried in the beacons; a change re-advertises at once (Trickle reset). Lets an application, IP or not, be found before any data is exchanged |
| S3 | **Public group data** | ↓ `GROUP.req(public, proto, sdu)` ↑ `GROUP.ind(src, public, proto, sdu, rssi)` | One frame to every neighbour in range; no ACK, no confidentiality |
| S4 | **Mesh group data** | ↓ `MESH.join(key)` → slot, id · `MESH.leave(slot)` · `GROUP.req(slot, proto, sdu)` ↑ `GROUP.ind(src, slot, proto, sdu, rssi)` | Encrypted and authenticated under the mesh key; up to four meshes; members recognise each other by a proof in the beacons (no member list needed); mesh-specific beacon content only while another member is in range; key distribution is up to the upper layer |
| S5 | **Unicast data** | ↓ `UNITDATA.req(dst, proto, sdu)` ↑ `UNITDATA.conf(handle, delivered)` · `UNITDATA.ind(src, proto, sdu, rssi)` | Encrypted per link with no handshake (keys derived from the beacons), MAC-level ACK and retries |

`proto` is the identifier of the protocol carried in the SDU. SDUs are at most 1440 bytes.

### Internal functions (not services)

- **Channel coordination.** Moving a set of neighbours off the social channel for a while (rendezvous),
  announcing absence in the beacons, coming back. The primitives exist (`CHAN.rendezvous(peer, channel,
  lease)`, `CHAN.end`, `CHAN.ind`), but the driver decides when to use them, the way an 802.11 driver
  decides when to scan. They are exposed through the management interface for testing only.
- **Privacy.** Rotating the link address and the key every epoch, with recognition of contacts. A switch
  (`PRIV.set(on, epoch)`), off by default. When it is on, a neighbour's `link_addr` and `pub` change each
  epoch; upper layers see the old identity lost and a new one appear.

## 4. Identifiers

- **Protocol identifier (`proto`, 16 bits)** in every data frame. Values are EtherTypes, so a bridge to
  Ethernet needs no table: `0x0800` IPv4, `0x86DD` IPv6, `0x88B5` IEEE 802 local experimental (the L2
  test tools). An application that sits directly on OPAL, in place of IP, uses its own value.
- **Service identifier (`service_id`)**: the first bytes of SHA-256 of a service name such as
  `"opal.chat"`, as in Wi-Fi Aware (NAN) and DNS-SD. It is a separate namespace from `proto`: a service can
  run over IP (advertise at L2, then connect over TCP) or directly on L2.

## 5. Above the link layer

- **IP over OPAL** (adaptation, like RFC 2464 for Ethernet): MTU 1440; addresses derived from the node's
  public key (IPv6 `fd4f:5041:4c00::/64` + 64 bits of SHA-256(pub); IPv4 `10.x.y.z` from 24 bits of it);
  IP → link address resolution computed from the neighbour table (S1), so no ARP or Neighbor Discovery on
  the air; multicast and broadcast → S3; unicast → S5.
- **Applications** use TCP/IP; the OPAL test app (chat, files) moves to TCP/UDP. An application may instead
  sit directly on the link layer, with its own `proto`.

## 6. Host and controller

The link layer and everything below it run on the dongle (the *controller*). The host (PC, phone) runs the
IP adaptation and the applications. Between the two, an **OPAL HCI** over USB carries exactly the
primitives of section 3, in binary, framed with COBS. Two kinds of command sit outside the link-layer
services, as vendor commands: controller information, and firmware update (OTA) and reboot. A text
console remains for humans; host software does not use it.

## 7. Status of the v1 code

Done (API 2): the `proto` field in every data frame; service advertisements in place of attributes; a binary
HCI only (the text console remains for humans); service replay for late subscribers; runtime settings and
firmware update over the HCI. Open: rendezvous are still triggered by hand, as the driver's channel policy
does not exist yet. The implementation is described in [technical.html](technical.html).
