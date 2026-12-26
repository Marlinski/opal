/* Host simulator: N OPAL nodes on a virtual radio medium with channels, range, loss and hardware ACKs. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "opal.h"

#define SIM_MAX_NODES 24
#define SIM_KV 12

typedef struct {
    char key[8];
    uint8_t val[600];
    int len;
} sim_kv_t;

typedef struct {
    int id;
    opal_t *o;
    opal_config_t cfg;
    bool up;
    uint8_t addr[6];
    uint8_t channel;
    uint64_t rng;
    sim_kv_t kv[SIM_KV];

    /* observed events */
    int ev[5]; /* per opal_nbr_event_t */
    int rx_count;
    uint16_t last_rx_proto, last_group_proto;
    char last_rx[256];
    opal_addr_t last_rx_src;
    int confirm_ok, confirm_fail;
    int group_pub, group_priv;
    char last_group[256];
    int svc_calls, svc_n; /* services callback: calls, size of the last set */
    opal_svc_t svc[OPAL_MAX_SERVICES];
    int chan_events;
    opal_chan_state_t chan_state;
    int contact_added;
    char contact_name[OPAL_NAME_LEN];
    char last_new_contact[OPAL_NAME_LEN]; /* contact name on the last NEW event, "" if none */
    opal_addr_t last_new_addr;
    int group_mesh[OPAL_MAX_MESHES + 1]; /* keyed group frames received, per mesh slot */
    int links_calls[OPAL_MAX_MESHES + 1]; /* links callback, per scope (0: query answers) */
    int links_n;                          /* size of the last report (-1: refused) */
    opal_addr_t links_from;
    opal_link_t links[OPAL_REPORT_MAX];

    /* sniffer: last DATA frame this node sent */
    uint8_t last_data[OPAL_MAX_FRAME];
    int last_data_len;
    uint32_t tx_frames, tx_beacons;
    uint64_t tx_airtime_us; /* 802.11 frame airtime at 6 Mb/s OFDM, ESP-NOW framing included */
} sim_node_t;

extern sim_node_t sim_nodes[SIM_MAX_NODES];
extern int sim_n;
extern uint32_t sim_now;
extern double sim_loss;
extern uint64_t sim_seed; /* varies the nodes' random streams between runs */

void sim_init(int n, const opal_config_t *cfg); /* cfg NULL = defaults */
void sim_start(int i);
void sim_stop(int i);    /* power off: destroys the core, keeps the persistent store */
void sim_restart(int i); /* power on again with the same store */
void sim_link(int i, int j, bool on);
void sim_run(uint32_t ms);
void sim_inject(int to, int from, const uint8_t *frame, int len);
bool sim_knows(int i, int j); /* does node i have node j's current address in its table */
void sim_free(void);
