/*
 * OPAL — Opportunistic Ad-hoc Link layer.
 *
 * Public API of the protocol core. The five services of the yellow paper map
 * onto it as follows:
 *   NDS  neighbour discovery   opal_neighbours(), callbacks.neighbour
 *   UDS  unicast data          opal_send(), callbacks.unicast_rx / unicast_confirm
 *   GDS  group data            opal_group_send(), opal_group_set_key(), callbacks.group_rx
 *   SAS  service advertisement opal_svc_register(), opal_svc_withdraw(), callbacks.services
 *   CRS  channel rendezvous    opal_rendezvous(), opal_rendezvous_end(), callbacks.channel
 * plus the optional privacy extension: opal_set_time(), opal_privacy(),
 * opal_contact_share(). See docs/architecture.md.
 *
 * Every data unit carries a 16-bit protocol identifier (an EtherType); the core
 * never looks inside the data.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "opal_port.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OPAL_VERSION        2 /* 2: protocol identifier in data frames, services in beacons */
#define OPAL_KEY_LEN        32
#define OPAL_MAX_FRAME      1470 /* ESP-NOW v2 payload limit */
#define OPAL_MAX_PAYLOAD    1440 /* user bytes in one unicast or group frame */
#define OPAL_MAX_NEIGHBOURS 32
#define OPAL_MAX_SERVICES   8   /* services advertised by one node */
#define OPAL_SVC_MAX_LEN    32  /* bytes of data per service */
#define OPAL_SVC_BUDGET     120 /* bytes all services may add to a beacon (2 + 4 + len each) */

/* Protocol identifiers: EtherTypes, in network byte order on the air. */
#define OPAL_PROTO_IPV4     0x0800
#define OPAL_PROTO_IPV6     0x86DD
#define OPAL_PROTO_LOCAL1   0x88B5 /* IEEE 802 local experimental: the L2 test tools */
#define OPAL_PROTO_LOCAL2   0x88B6
#define OPAL_MAX_CONTACTS   16
#define OPAL_NAME_LEN       16
#define OPAL_MAX_MESHES     4   /* meshes (group keys) a node can belong to; slot 1 is the classic keyed group */
#define OPAL_REPORT_MAX     140 /* links in one report answered over a unicast link */
#define OPAL_REPORT_BEACON  24  /* links in one periodic report carried by a beacon */

typedef struct {
    uint8_t b[6];
} opal_addr_t;

typedef struct opal opal_t;

typedef enum {
    OPAL_OK = 0,
    OPAL_ERR_ARG = -1,     /* bad argument */
    OPAL_ERR_UNKNOWN = -2, /* no such neighbour */
    OPAL_ERR_AWAY = -3,    /* neighbour announced it is on another channel */
    OPAL_ERR_BUSY = -4,    /* a rendezvous is already in progress */
    OPAL_ERR_NOMEM = -5,
    OPAL_ERR_RADIO = -6,
    OPAL_ERR_STATE = -7,
    OPAL_ERR_CRYPTO = -8,
    OPAL_ERR_TIME = -9,     /* privacy needs the time: call opal_set_time() first */
    OPAL_ERR_DISABLED = -10, /* the feature was left out of this build (Kconfig / CMake option) */
} opal_err_t;

typedef enum {
    OPAL_NBR_NEW,     /* first frame from this neighbour */
    OPAL_NBR_UPDATED, /* its attributes changed */
    OPAL_NBR_AWAY,    /* it announced a leave to another channel */
    OPAL_NBR_BACK,    /* heard again after an announced leave */
    OPAL_NBR_LOST,    /* not heard for too long */
} opal_nbr_event_t;

typedef struct {
    int slot; /* stable index in the neighbour table */
    opal_addr_t addr;
    uint8_t pub[OPAL_KEY_LEN];
    int8_t rssi;
    uint32_t age_ms; /* since last heard */
    uint16_t svc_version; /* changes when the neighbour's advertised services change */
    bool away;
    uint8_t away_channel;
    uint32_t away_remaining_ms;
    int contact;              /* index in the contact list, or -1 */
    const char *contact_name; /* NULL if not a recognised contact */
    uint8_t ratio;            /* % of its beacons received (from gaps in its beacon counter), EWMA */
    uint8_t meshes;           /* meshes it proved membership of: bit k-1 for mesh slot k */
} opal_nbr_info_t;

/* One link of a node's neighbour table, as reported to others (link reports). */
typedef struct {
    opal_addr_t addr;
    int8_t rssi;
    uint8_t ratio;   /* % of that neighbour's beacons received */
    uint32_t age_ms; /* since last heard (100 ms resolution on the air) */
} opal_link_t;

typedef struct {
    int slot;        /* 1..OPAL_MAX_MESHES */
    uint8_t id[4];   /* mesh identifier, derived from the key; advertised in beacons */
    int members;     /* neighbours that proved membership */
} opal_mesh_info_t;

/* Who gets an answer to a link query (opal_links_query from a neighbour). */
typedef enum {
    OPAL_REPORT_OFF = 0,     /* nobody */
    OPAL_REPORT_TRUSTED = 1, /* members of one of our meshes, and recognised contacts (default) */
    OPAL_REPORT_ALL = 2,     /* any neighbour */
} opal_report_policy_t;

typedef struct {
    uint32_t id; /* service identifier: first 4 bytes of SHA-256(service name), big-endian */
    uint8_t len;
    uint8_t data[OPAL_SVC_MAX_LEN];
} opal_svc_t;

typedef enum {
    OPAL_CHAN_SOCIAL,     /* on the social channel (also: rendezvous refused or ended) */
    OPAL_CHAN_RENDEZVOUS, /* moved to a rendezvous channel with a peer */
} opal_chan_state_t;

typedef struct {
    void *ctx;
    void (*neighbour)(void *ctx, const opal_nbr_info_t *nbr, opal_nbr_event_t ev);
    void (*unicast_rx)(void *ctx, const opal_addr_t *src, uint16_t proto, const uint8_t *data, size_t len,
                       int8_t rssi);
    void (*unicast_confirm)(void *ctx, uint32_t handle, bool acked);
    /* scope: 0 public, k = mesh slot k (encrypted under that mesh's key) */
    void (*group_rx)(void *ctx, const opal_addr_t *src, int scope, uint16_t proto, const uint8_t *data,
                     size_t len, int8_t rssi);
    /* the complete set of services a neighbour advertises, when it is first heard and whenever it changes */
    void (*services)(void *ctx, const opal_addr_t *src, const opal_svc_t *svc, int n);
    void (*channel)(void *ctx, opal_chan_state_t st, uint8_t channel, const opal_addr_t *peer, uint32_t lease_ms);
    void (*contact_added)(void *ctx, int index, const char *name, const opal_addr_t *from);
    /* A neighbour's link table: scope 0 answers our opal_links_query (n = -1: refused), scope k is a
     * periodic report received in mesh k. */
    void (*links)(void *ctx, const opal_addr_t *from, int scope, const opal_link_t *links, int n);
} opal_callbacks_t;

typedef struct {
    uint8_t social_channel; /* default 6 */
    uint32_t imin_ms;       /* Trickle minimum interval, default 100 ms */
    uint32_t imax_ms;       /* Trickle maximum interval, default 1000 ms */
    uint8_t k;              /* Trickle redundancy constant, default 2 (0 = never suppress) */
    uint8_t delta;          /* neighbour-set changes tolerated per interval, default 1 */
    uint32_t lost_ms;       /* neighbour timeout, 0 = 10 * imax + 1 s (also: 3 unacked unicasts) */
    uint32_t epoch_s;       /* privacy epoch length, default 900 s */
    char name[OPAL_NAME_LEN]; /* name given to contacts when sharing */
} opal_config_t;

typedef struct {
    uint32_t tx_beacon, tx_data, tx_group, tx_fail;
    uint32_t tx_bytes; /* OPAL frame bytes handed to the radio */
    uint32_t rx_beacon, rx_data, rx_group;
    uint32_t rx_bad, rx_auth_fail, rx_replay, rx_unknown, rx_foreign;
    uint32_t suppressed, rotations;
} opal_stats_t;

void opal_default_config(opal_config_t *cfg);
opal_t *opal_create(const opal_config_t *cfg, const opal_port_t *port, const opal_callbacks_t *cb);
void opal_destroy(opal_t *o);
int opal_start(opal_t *o);

/* Platform input. */
void opal_input(opal_t *o, const uint8_t src[6], const uint8_t *frame, size_t len, int8_t rssi);
void opal_tx_done(opal_t *o, uint32_t tag, bool acked);
/* Run timers. Returns the number of ms after which it should be called again at the latest. */
uint32_t opal_poll(opal_t *o);

/* Self. */
void opal_self(opal_t *o, opal_addr_t *addr, uint8_t pub[OPAL_KEY_LEN], uint8_t *channel, bool *privacy,
               uint32_t *epoch);
int opal_set_discovery(opal_t *o, uint32_t imin_ms, uint32_t imax_ms, uint8_t k, uint8_t delta);

/* NDS */
int opal_neighbours(opal_t *o, opal_nbr_info_t *out, int max);
int opal_neighbour_by_slot(opal_t *o, int slot, opal_addr_t *addr);

/* UDS: encrypted and authenticated; handle is reported in unicast_confirm. */
int opal_send(opal_t *o, const opal_addr_t *dst, uint16_t proto, const uint8_t *data, size_t len, uint32_t *handle);

/* GDS */
int opal_group_set_key(opal_t *o, const uint8_t key[16]); /* mesh slot 1; NULL leaves it */
int opal_group_send(opal_t *o, bool public_scope, uint16_t proto, const uint8_t *data, size_t len); /* public or slot 1 */

/* Meshes: a mesh is a group key. Members advertise the mesh id with a proof of the key in their beacons,
 * so they recognise each other with no member list; keyed group frames go to one mesh. */
int opal_mesh_join(opal_t *o, const uint8_t key[16], uint8_t id[4]); /* returns the slot (1..), or < 0 */
int opal_mesh_leave(opal_t *o, int slot);
int opal_meshes(opal_t *o, opal_mesh_info_t *out, int max);
int opal_mesh_send(opal_t *o, int slot, uint16_t proto, const uint8_t *data, size_t len);

/* Link reports (part of NDS). Our own table; asking a neighbour for its table (answer in callbacks.links);
 * who we answer; and the period of reports sent in the beacons to each mesh that has another member in
 * range (0, the default, never sends them). */
int opal_links(opal_t *o, opal_link_t *out, int max);
int opal_links_query(opal_t *o, const opal_addr_t *dst);
void opal_set_report(opal_t *o, opal_report_policy_t policy, uint32_t period_s);

/* SAS: advertise a service in the beacons (replaces its data if already registered). OPAL_ERR_NOMEM when
 * the beacon budget (OPAL_SVC_BUDGET) or the table is full. */
int opal_svc_register(opal_t *o, uint32_t id, const uint8_t *data, size_t len);
int opal_svc_withdraw(opal_t *o, uint32_t id);
/* The services callback runs again for every current neighbour, each at its next beacon (within
 * imax): for a host that subscribed after the services were learnt. Not a change for Trickle. */
void opal_svc_replay(opal_t *o);

/* CRS */
int opal_rendezvous(opal_t *o, const opal_addr_t *peer, uint8_t channel, uint32_t lease_ms);
int opal_rendezvous_end(opal_t *o);

/* Privacy extension. */
int opal_set_time(opal_t *o, uint64_t unix_s);
int opal_privacy(opal_t *o, bool on);
int opal_set_epoch_length(opal_t *o, uint32_t seconds); /* all nodes must agree */
int opal_contact_share(opal_t *o, const opal_addr_t *dst);
int opal_contacts(opal_t *o, char names[][OPAL_NAME_LEN], int max);

void opal_get_stats(opal_t *o, opal_stats_t *s);

/* Build features: bit 0 privacy, bit 1 rendezvous, bit 2 seen filter. */
#define OPAL_FEAT_PRIVACY 1u
#define OPAL_FEAT_RENDEZVOUS 2u
#define OPAL_FEAT_SEEN_FILTER 4u
unsigned opal_features(void);
const char *opal_err_str(int err);
void opal_addr_str(const opal_addr_t *a, char out[18]);
int opal_addr_parse(const char *s, opal_addr_t *a);

/* Crypto known-answer tests (RFC 7748, RFC 4231, RFC 3610). Returns the number of failures. */
int opal_selftest(void);

#ifdef __cplusplus
}
#endif
