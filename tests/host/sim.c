#include "sim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

sim_node_t sim_nodes[SIM_MAX_NODES];
int sim_n;
uint32_t sim_now;
double sim_loss;
uint64_t sim_seed;
static bool links[SIM_MAX_NODES][SIM_MAX_NODES];

typedef struct {
    uint32_t at;
    int from;
    uint8_t src[6], dst[6];
    uint8_t channel;
    uint8_t data[OPAL_MAX_FRAME];
    int len;
    uint32_t tag;
} air_t;

static air_t *air;
static int nair, cap;
static uint64_t loss_rng = 0x1234567;

static uint64_t xs(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

/* ---- port ---- */
static uint32_t p_now(void *c)
{
    (void)c;
    return sim_now;
}

static void p_random(void *c, void *buf, size_t len)
{
    sim_node_t *n = c;
    uint8_t *b = buf;
    for (size_t i = 0; i < len; i++) b[i] = (uint8_t)(xs(&n->rng) >> 24);
}

static int p_tx(void *c, const uint8_t dst[6], const uint8_t *f, size_t len, uint32_t tag)
{
    sim_node_t *n = c;
    if (nair == cap) {
        cap = cap ? cap * 2 : 64;
        air = realloc(air, cap * sizeof *air);
    }
    air_t *a = &air[nair++];
    a->at = sim_now + 1;
    a->from = n->id;
    memcpy(a->src, n->addr, 6);
    memcpy(a->dst, dst, 6);
    a->channel = n->channel;
    memcpy(a->data, f, len);
    a->len = (int)len;
    a->tag = tag;
    n->tx_frames++;
    /* ESP-NOW frame: 24-byte MAC header, 15 bytes of action/vendor framing, payload, FCS.
     * OFDM 6 Mb/s: 20 us preamble + 4 us per 24-bit symbol (16 service + 6 tail bits). */
    unsigned L = (unsigned)len + 24 + 15 + 4;
    n->tx_airtime_us += 20 + 4 * ((16 + 8 * L + 6 + 23) / 24);
    if (len > 4 && (f[2] & 0x0f) == 1) n->tx_beacons++;
    if (len > 4 && (f[2] & 0x0f) == 2) {
        memcpy(n->last_data, f, len);
        n->last_data_len = (int)len;
    }
    return 0;
}

static int p_set_channel(void *c, uint8_t ch)
{
    ((sim_node_t *)c)->channel = ch;
    return 0;
}

static int p_set_address(void *c, const uint8_t a[6])
{
    memcpy(((sim_node_t *)c)->addr, a, 6);
    return 0;
}

static sim_kv_t *kv_find(sim_node_t *n, const char *key, bool create)
{
    for (int i = 0; i < SIM_KV; i++)
        if (n->kv[i].len >= 0 && n->kv[i].key[0] && strcmp(n->kv[i].key, key) == 0) return &n->kv[i];
    if (!create) return NULL;
    for (int i = 0; i < SIM_KV; i++)
        if (!n->kv[i].key[0]) {
            snprintf(n->kv[i].key, sizeof n->kv[i].key, "%s", key);
            return &n->kv[i];
        }
    return NULL;
}

static int p_load(void *c, const char *key, void *buf, size_t len)
{
    sim_kv_t *k = kv_find(c, key, false);
    if (!k) return -1;
    int n = k->len < (int)len ? k->len : (int)len;
    memcpy(buf, k->val, n);
    return n;
}

static int p_store(void *c, const char *key, const void *buf, size_t len)
{
    sim_kv_t *k = kv_find(c, key, true);
    if (!k || len > sizeof k->val) return -1;
    memcpy(k->val, buf, len);
    k->len = (int)len;
    return 0;
}

/* ---- callbacks ---- */
static void cb_nbr(void *c, const opal_nbr_info_t *i, opal_nbr_event_t ev)
{
    sim_node_t *n = c;
    n->ev[ev]++;
    if (ev == OPAL_NBR_NEW) {
        snprintf(n->last_new_contact, OPAL_NAME_LEN, "%s", i->contact_name ? i->contact_name : "");
        n->last_new_addr = i->addr;
    }
}

static void cb_rx(void *c, const opal_addr_t *src, uint16_t proto, const uint8_t *d, size_t len, int8_t rssi)
{
    sim_node_t *n = c;
    (void)rssi;
    n->rx_count++;
    n->last_rx_proto = proto;
    n->last_rx_src = *src;
    snprintf(n->last_rx, sizeof n->last_rx, "%.*s", (int)len, (const char *)d);
}

static void cb_confirm(void *c, uint32_t h, bool ok)
{
    (void)h;
    sim_node_t *n = c;
    if (ok)
        n->confirm_ok++;
    else
        n->confirm_fail++;
}

static void cb_group(void *c, const opal_addr_t *src, int scope, uint16_t proto, const uint8_t *d, size_t len,
                     int8_t rssi)
{
    (void)src;
    (void)rssi;
    sim_node_t *n = c;
    n->last_group_proto = proto;
    if (scope == 0)
        n->group_pub++;
    else
        n->group_priv++;
    if (scope >= 0 && scope <= OPAL_MAX_MESHES) n->group_mesh[scope]++;
    snprintf(n->last_group, sizeof n->last_group, "%.*s", (int)len, (const char *)d);
}

static void cb_links(void *c, const opal_addr_t *from, int scope, const opal_link_t *l, int nl)
{
    sim_node_t *n = c;
    if (scope >= 0 && scope <= OPAL_MAX_MESHES) n->links_calls[scope]++;
    n->links_n = nl;
    n->links_from = *from;
    for (int i = 0; i < nl && i < OPAL_REPORT_MAX; i++) n->links[i] = l[i];
}

static void cb_svc(void *c, const opal_addr_t *src, const opal_svc_t *s, int ns)
{
    (void)src;
    sim_node_t *n = c;
    n->svc_calls++;
    n->svc_n = ns;
    for (int i = 0; i < ns && i < OPAL_MAX_SERVICES; i++) n->svc[i] = s[i];
}

static void cb_chan(void *c, opal_chan_state_t st, uint8_t ch, const opal_addr_t *peer, uint32_t lease)
{
    (void)ch;
    (void)peer;
    (void)lease;
    sim_node_t *n = c;
    n->chan_events++;
    n->chan_state = st;
}

static void cb_contact(void *c, int idx, const char *name, const opal_addr_t *from)
{
    (void)idx;
    (void)from;
    sim_node_t *n = c;
    n->contact_added++;
    snprintf(n->contact_name, OPAL_NAME_LEN, "%s", name);
}

static void create(int i)
{
    sim_node_t *n = &sim_nodes[i];
    opal_port_t port = {n, p_now, p_random, p_tx, p_set_channel, p_set_address, p_load, p_store};
    opal_callbacks_t cb = {n, cb_nbr, cb_rx, cb_confirm, cb_group, cb_svc, cb_chan, cb_contact, cb_links};
    n->o = opal_create(&n->cfg, &port, &cb);
}

void sim_init(int n, const opal_config_t *cfg)
{
    sim_free();
    sim_n = n;
    sim_now = 1000;
    sim_loss = 0;
    for (int i = 0; i < n; i++) {
        sim_node_t *s = &sim_nodes[i];
        memset(s, 0, sizeof *s);
        s->id = i;
        s->rng = (0x9e3779b97f4a7c15ull * (i + 1)) ^ 0xabcdef ^ (sim_seed * 0xd1b54a32d192ed03ull);
        if (!s->rng) s->rng = 1;
        if (cfg)
            s->cfg = *cfg;
        else
            opal_default_config(&s->cfg);
        snprintf(s->cfg.name, OPAL_NAME_LEN, "node%d", i);
        for (int j = 0; j < n; j++) links[i][j] = true;
        create(i);
    }
}

void sim_start(int i)
{
    sim_nodes[i].up = true;
    opal_start(sim_nodes[i].o);
}

void sim_stop(int i)
{
    sim_nodes[i].up = false;
    opal_destroy(sim_nodes[i].o);
    sim_nodes[i].o = NULL;
}

void sim_restart(int i)
{
    create(i);
    sim_start(i);
}

void sim_link(int i, int j, bool on)
{
    links[i][j] = links[j][i] = on;
}

static void deliver(air_t *a)
{
    bool acked = false;
    bool bcast = memcmp(a->dst, "\xff\xff\xff\xff\xff\xff", 6) == 0;
    for (int k = 0; k < sim_n; k++) {
        sim_node_t *r = &sim_nodes[k];
        if (k == a->from || !r->up || r->channel != a->channel || !links[a->from][k]) continue;
        if (sim_loss > 0 && (double)(xs(&loss_rng) % 1000000) / 1e6 < sim_loss) continue;
        if (bcast || memcmp(a->dst, r->addr, 6) == 0) {
            if (!bcast) acked = true;
            opal_input(r->o, a->src, a->data, a->len, -50);
        }
    }
    sim_node_t *s = &sim_nodes[a->from];
    if (s->up && s->o) opal_tx_done(s->o, a->tag, bcast || acked);
}

void sim_run(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t++) {
        sim_now++;
        for (int i = 0; i < nair;) {
            if ((int32_t)(sim_now - air[i].at) >= 0) {
                air_t a = air[i];
                air[i] = air[--nair];
                deliver(&a);
            } else {
                i++;
            }
        }
        for (int i = 0; i < sim_n; i++)
            if (sim_nodes[i].up) opal_poll(sim_nodes[i].o);
    }
}

void sim_inject(int to, int from, const uint8_t *f, int len)
{
    opal_input(sim_nodes[to].o, sim_nodes[from].addr, f, len, -50);
}

bool sim_knows(int i, int j)
{
    opal_nbr_info_t t[OPAL_MAX_NEIGHBOURS];
    int n = opal_neighbours(sim_nodes[i].o, t, OPAL_MAX_NEIGHBOURS);
    for (int k = 0; k < n; k++)
        if (memcmp(t[k].addr.b, sim_nodes[j].addr, 6) == 0) return true;
    return false;
}

void sim_free(void)
{
    for (int i = 0; i < sim_n; i++)
        if (sim_nodes[i].o) opal_destroy(sim_nodes[i].o);
    sim_n = 0;
    nair = 0;
}
