#include "opal_esp.h"

#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "opal";

typedef enum { EV_RX, EV_TXDONE } ev_type_t;
enum { CK_ESPNOW, CK_DIRECT };

typedef struct {
    ev_type_t type;
    uint8_t src[6];
    int8_t rssi;
    bool ok;
    bool pooled; /* a confirm from the static pool, not malloc'd */
    uint8_t kind; /* of a confirm: CK_ESPNOW (the oldest frame in flight) or CK_DIRECT (carries its own tag) */
    uint16_t len;
    uint32_t tag;
    uint8_t data[];
} ev_t;

#define TXQ 24
#define MAX_INFLIGHT 8
#define MAX_PEERS 16 /* unicast peers kept registered with ESP-NOW (limit 20 incl. broadcast) */

typedef struct {
    uint8_t dst[6];
    uint16_t len;
    uint32_t tag;
    uint8_t *data;
} txi_t;

/* A frame handed to ESP-NOW: kept until confirmed, so that a failed unicast can go again at a more
 * robust rate before the core hears of the failure. */
typedef struct {
    uint32_t tag;
    uint8_t *data;
    uint16_t len;
    int8_t slot;    /* peer slot, -1 for broadcast */
    uint8_t rate;   /* index in RATES of this attempt */
    uint8_t attempt;
    bool probe;
    bool used;
    bool held;      /* its rate was chosen before it was held back: keep it */
    bool alone;     /* nothing else was in flight when it was sent */
    int64_t t_sent; /* when this attempt was handed to ESP-NOW, us */
    uint32_t order; /* send order: ESP-NOW confirms come in it */
} fl_t;

/* ---- rate control, per peer -------------------------------------------------------------------- */

#define NSTEP 9
static const uint8_t LADDER[NSTEP] = {2, 11, 12, 13, 14, 15, 16, 17, 25}; /* 6M, MCS1..7, MCS7 SGI */

typedef struct {
    uint16_t p[NSTEP];          /* success ratio of first attempts, EWMA, 0..1024 */
    uint16_t att[NSTEP], ok[NSTEP]; /* in the current interval */
    uint32_t dt[NSTEP];         /* measured send-to-confirmation time of a frame alone in flight, us, EWMA; 0: none */
    uint32_t t_dt[NSTEP];       /* when dt was last measured, ms */
    uint32_t t_upd;             /* start of the interval, ms */
    uint32_t t_fail[NSTEP];     /* last failed probe of each step, ms */
    uint8_t fail_streak[NSTEP];  /* failed probes in a row: each doubles the rest */
    int8_t cur;                 /* step in use */
    int8_t applied;             /* rate index set in ESP-NOW for this peer, -1: none yet */
    int8_t probe_step;          /* step of the probe block in progress, -1: none */
    uint8_t probe_left;         /* frames of it still to send */
    uint8_t fail_run;           /* consecutive first-attempt failures at cur */
    uint16_t n_since_probe;
    uint8_t n_probes;
    int8_t rssi;                /* of its last frame */
    int16_t rssi_fast, rssi_slow; /* averages of its frames' RSSI, x16: weights 1/4 and 1/32 */
    bool init;
} rc_t;

static struct {
    opal_t *o;
    QueueHandle_t q;
    SemaphoreHandle_t mtx;
    nvs_handle_t nvs;
    bool wifi_up;
    int8_t tx_dbm; /* configured transmit power ceiling; 0 until loaded */
    uint8_t channel;
    uint8_t mac[6];
    txi_t txq[TXQ];
    int head, count;
    /* frames handed to ESP-NOW and not yet confirmed, oldest first: ESP-NOW confirms in order */
    fl_t fl[MAX_INFLIGHT];
    int fl_n;
    uint32_t order;
    int window; /* frames allowed in flight */
    uint8_t peers[MAX_PEERS][6];
    uint32_t peer_use[MAX_PEERS];
    rc_t rc[MAX_PEERS];
    int npeers;
    uint32_t use_clock;
} s;

static const uint8_t BCAST[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

/* A lost confirm would leave a frame counted in flight forever, so confirms never depend on malloc or
 * on queue space: they come from a static pool (at most MAX_INFLIGHT frames are on air, plus those
 * lost at a re-init), and received frames never take the last QRESERVE slots of the queue. */
#define QLEN 80
#define QRESERVE (TXQ + 2 * MAX_INFLIGHT) /* every queued frame can fail at once (radio off) */
static ev_t txdone_pool[QRESERVE];
static unsigned txdone_next;

static void post_txdone(uint32_t tag, bool ok, uint8_t kind)
{
    ev_t *e = &txdone_pool[txdone_next++ % QRESERVE];
    e->type = EV_TXDONE;
    e->pooled = true;
    e->kind = kind;
    e->tag = tag;
    e->ok = ok;
    xQueueSend(s.q, &e, pdMS_TO_TICKS(10));
}

/* Demo and test switch: with the radio "off" the node neither sends nor hears anything, as if it had
 * left range. The Wi-Fi driver keeps running, so switching back on is instant. */
static volatile bool s_radio_off;

static void rx_push(const uint8_t *src, const uint8_t *data, int len, int rssi)
{
    if (s_radio_off) return;
    if (len <= 0 || len > OPAL_MAX_FRAME) return;
    if (uxQueueSpacesAvailable(s.q) <= QRESERVE) return; /* keep room for confirms */
    ev_t *e = malloc(sizeof *e + len);
    if (!e) return;
    e->type = EV_RX;
    e->pooled = false;
    memcpy(e->src, src, 6);
    e->rssi = (int8_t)rssi;
    e->len = (uint16_t)len;
    memcpy(e->data, data, len);
    if (xQueueSend(s.q, &e, 0) != pdTRUE) free(e);
}

static void recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    rx_push(info->src_addr, data, len, info->rx_ctrl ? info->rx_ctrl->rssi : 0);
}


static volatile uint32_t s_sends, s_cbs, s_rate_changes;
static volatile int64_t s_t_cb, s_t_send;       /* last callback, last send, us */
static volatile uint64_t s_sum_call, s_sum_gap, s_sum_flight; /* us: in esp_now_send, callback to next send, send to callback */
static volatile uint32_t s_n_gap, s_watchdog, s_send_err;
static volatile uint16_t s_last_err;
static int64_t s_nomem_since; /* first of a run of ESP_ERR_ESPNOW_NO_MEM, us; 0: none */
static volatile bool s_wedged;   /* test of the recovery */
static volatile bool s_no_retry; /* test: no retries, so a fixed rate never changes */
static uint8_t s_wd_run;      /* watchdog firings with no confirmation between them */
static volatile uint32_t s_restarts;
static volatile uint32_t s_rc_resets; /* rate controller restarts after a fall in signal */
static volatile uint32_t s_loops;  /* task loop turns */
static volatile uint8_t s_stage;   /* where the task is: 1 waiting, 2 events, 3 poll */

static void send_cb(const esp_now_send_info_t *info, esp_now_send_status_t status)
{
    (void)info;
    s_cbs++;
    int64_t t = esp_timer_get_time();
    s_sum_flight += t - s_t_send; /* meaningful with one frame in flight */
    s_wd_run = 0;
    s_t_cb = t;
    /* the tag is matched in the OPAL task: confirms come in send order */
    post_txdone(0, status == ESP_NOW_SEND_SUCCESS, CK_ESPNOW);
}

/* Every rate ESP-NOW can send at on a 20 MHz channel. The phy_rate setting is an index in this table
 * plus one (0 is kept for automatic selection). */
static const struct {
    wifi_phy_mode_t mode;
    wifi_phy_rate_t rate;
    uint32_t kbps;
} RATES[] = {
    {WIFI_PHY_MODE_11B, WIFI_PHY_RATE_1M_L, 1000},      {WIFI_PHY_MODE_11B, WIFI_PHY_RATE_2M_L, 2000},
    {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_6M, 6000},        {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_9M, 9000},
    {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_12M, 12000},      {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_18M, 18000},
    {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_24M, 24000},      {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_36M, 36000},
    {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_48M, 48000},      {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_54M, 54000},
    {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS0_LGI, 6500}, {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS1_LGI, 13000},
    {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS2_LGI, 19500}, {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS3_LGI, 26000},
    {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS4_LGI, 39000}, {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS5_LGI, 52000},
    {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS6_LGI, 58500}, {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS7_LGI, 65000},
    {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS0_SGI, 7200}, {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS1_SGI, 14400},
    {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS2_SGI, 21700}, {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS3_SGI, 28900},
    {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS4_SGI, 43300}, {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS5_SGI, 57800},
    {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS6_SGI, 65000}, {WIFI_PHY_MODE_HT20, WIFI_PHY_RATE_MCS7_SGI, 72200},
};
#define NRATES ((int)(sizeof RATES / sizeof RATES[0]))
#if CONFIG_OPAL_PHY_RATE_1M
#define DEF_RATE 0
#elif CONFIG_OPAL_PHY_RATE_2M
#define DEF_RATE 1
#elif CONFIG_OPAL_PHY_RATE_12M
#define DEF_RATE 4
#elif CONFIG_OPAL_PHY_RATE_24M
#define DEF_RATE 6
#else
#define DEF_RATE 2
#endif
static int s_rate = DEF_RATE;

int opal_esp_rate_count(void)
{
    return NRATES;
}

int opal_esp_rate_kbps(int idx)
{
    return idx >= 0 && idx < NRATES ? RATES[idx].kbps : 0;
}

static bool s_auto; /* rate chosen per peer by the controller below; else s_rate for every unicast */
static uint32_t s_att[NRATES], s_ok[NRATES]; /* attempts and acknowledged attempts per rate, since boot */

static uint32_t ms_now(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* Beacons and group frames go to everyone in range, so they keep the robust default rate; only
 * unicast frames, acknowledged by one receiver, use the faster rates. */
static uint64_t s_sum_apply;

static void apply_rate(const uint8_t *mac, int r)
{
    esp_now_rate_config_t rc = {.phymode = RATES[r].mode, .rate = RATES[r].rate};
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_now_set_peer_rate_config(mac, &rc);
    s_sum_apply += esp_timer_get_time() - t0;
    if (err != ESP_OK) ESP_LOGW(TAG, "rate config: %s", esp_err_to_name(err));
}

/* Goodput of a 1500-byte frame at a rate, in kb/s: payload time plus the fixed cost of a channel
 * access (preamble, DIFS, mean backoff, SIFS, ACK), about 160 us. Only used to compare rates. */
static uint32_t step_tp(int k)
{
    uint32_t kbps = RATES[LADDER[k]].kbps;
    uint32_t us = 160 + 1500u * 8 * 1000 / kbps;
    return 1500u * 8 * 1000 / us;
}

/* First guess from the received signal: each step's sensitivity, no margin (measured on the bench: MCS3 delivers
 * every first attempt at -81 dBm); a guess too high falls back after two failures. */
static int rssi_step(int rssi)
{
    static const int8_t need[NSTEP] = {-88, -85, -82, -79, -75, -71, -69, -67, -66};
    int k = 0;
    while (k + 1 < NSTEP && rssi >= need[k + 1]) k++;
    return k;
}

static void rc_reset(rc_t *c, int rssi)
{
    int g = rssi ? rssi_step(rssi) : 0;
    for (int k = 0; k < NSTEP; k++) {
        c->p[k] = k <= g ? 900 : 0;
        c->att[k] = c->ok[k] = 0;
        c->t_fail[k] = 0;
        c->fail_streak[k] = 0;
        c->dt[k] = 0;
    }
    c->cur = (int8_t)g;
    c->fail_run = 0;
    c->n_since_probe = 0;
    c->probe_step = -1;
    c->probe_left = 0;
    c->t_upd = ms_now();
    c->init = true;
}

/* What does not depend on the rate: the send call and the gap to the next send (measured: about 0.5 ms). */
#define RC_FIXED_US 500

/* Frames per second a step delivers: its measured send-to-confirmation time when recent (that includes the
 * driver's own retries), else the airtime model, plus the fixed cost; times the success ratio. */
static uint32_t rc_tp(const rc_t *c, int k, uint32_t now)
{
    uint32_t us = c->dt[k] && now - c->t_dt[k] < 2000 ? c->dt[k] : 1500u * 8 * 1000 / step_tp(k) + 600;
    return 1000000u / (us + RC_FIXED_US) * c->p[k] / 1024;
}

/* The step with the best goodput. Within 5%, the higher step wins: with one frame in flight the driver's fixed
 * cost per frame makes neighbouring steps measure alike, and the faster one leaves more air to the others. */
static int rc_best(const rc_t *c, uint32_t now)
{
    int best = 0;
    uint32_t bt = 0;
    for (int k = 0; k < NSTEP; k++) {
        if (!c->dt[k] && k != c->cur) continue; /* only steps actually measured compete */
        uint32_t t = rc_tp(c, k, now);
        if ((uint64_t)t * 105 >= (uint64_t)bt * 100) bt = t > bt ? t : bt, best = k;
    }
    /* leave the current step only for 10% better: a frame's time swings with the driver's hidden retries */
    if (best != c->cur && c->cur >= 0 && c->cur < NSTEP && c->p[c->cur] > 512 &&
        (uint64_t)rc_tp(c, best, now) * 100 < (uint64_t)rc_tp(c, c->cur, now) * 110)
        return c->cur;
    return best;
}

/* Every 25 ms, fold the interval's counts into the success averages (weight 1/4). */
static void rc_update(rc_t *c, uint32_t now)
{
    if (now - c->t_upd < 25) return;
    for (int k = 0; k < NSTEP; k++)
        if (c->att[k]) {
            uint32_t r = (uint32_t)c->ok[k] * 1024 / c->att[k];
            c->p[k] = (uint16_t)((c->p[k] * 3 + r) / 4);
            c->att[k] = c->ok[k] = 0;
        }
    c->t_upd = now;
    if (c->probe_step < 0) c->cur = (int8_t)rc_best(c, now);
}

/* The rate of a frame's next attempt. Probes go in blocks of a few frames, so that their spacing can be
 * measured: mostly the step above, now and then the one below, and a step that failed lately rests. */
static int rc_pick(rc_t *c, uint8_t attempt, bool *probe)
{
    *probe = false;
    if (attempt == 1) return LADDER[c->cur > 1 ? c->cur - 2 : 0];
    if (attempt >= 2) return DEF_RATE;
    if (c->probe_left) {
        c->probe_left--;
        *probe = true;
        return LADDER[c->probe_step];
    }
    c->probe_step = -1;
    /* a step above that was never measured is worth a look soon: climbing from the first guess takes 10 frames
     * a step instead of 50 */
    bool unknown_up = c->cur + 1 < NSTEP && !c->dt[c->cur + 1] && !c->t_fail[c->cur + 1];
    if (++c->n_since_probe >= (unknown_up ? 10 : 50)) {
        uint32_t now = ms_now();
        int k = (++c->n_probes % 4 == 0) ? c->cur - 1 : c->cur + 1;
        /* a failed probe costs the driver's whole retry chain (about 8 ms at a step that does not work): a step
         * that keeps failing rests 100 ms, then 200, 400 ... up to 3.2 s, or until the signal rises */
        if (k >= 0 && k < NSTEP && now - c->t_fail[k] >= (100u << c->fail_streak[k])) {
            c->n_since_probe = 0;
            c->probe_step = (int8_t)k;
            c->probe_left = 5;
            *probe = true;
            return LADDER[k];
        }
    }
    return LADDER[c->cur];
}

static int step_of(int rate)
{
    for (int k = 0; k < NSTEP; k++)
        if (LADDER[k] == rate) return k;
    return -1;
}

static void rc_result(rc_t *c, const fl_t *f, bool ok)
{
    int k = step_of(f->rate);
    int64_t t = esp_timer_get_time();
    uint32_t now = (uint32_t)(t / 1000);
    if (f->attempt == 0 && k >= 0) { /* only first attempts measure a rate */
        c->att[k]++;
        if (ok) {
            c->ok[k]++;
            if (k == c->cur) c->fail_run = 0;
            /* a frame alone in flight: from its send to its confirmation is the time the rate costs */
            if (f->alone && f->t_sent) {
                uint32_t d = (uint32_t)(t - f->t_sent);
                if (d < 50000) {
                    c->dt[k] = c->dt[k] && now - c->t_dt[k] < 1000 ? (c->dt[k] * 7 + d) / 8 : d;
                    c->t_dt[k] = now;
                }
            }
        } else {
            if (f->probe) {
                c->t_fail[k] = now;
                if (c->fail_streak[k] < 5) c->fail_streak[k]++;
                c->probe_left = 0; /* abandon the block */
            }
            if (k == c->cur && ++c->fail_run >= 2 && c->cur > 0) { /* fast way down: do not wait for the average */
                c->p[c->cur] /= 2;
                c->cur--;
                c->fail_run = 0;
            }
        }
    }
    if (f->probe && ok && c->probe_left == 0 && k == c->probe_step && c->dt[k]) {
        /* the block is in: compare now, and if the step above won, look further up soon */
        int was = c->cur;
        c->probe_step = -1;
        c->fail_streak[k] = 0;
        c->cur = (int8_t)rc_best(c, now);
        if (c->cur > was) c->n_since_probe = 40;
    }
    rc_update(c, now);
}

int opal_esp_set_rate(int idx)
{
    if (idx < -1 || idx >= NRATES) return -1;
    s_auto = idx < 0;
    if (idx >= 0) s_rate = idx;
    for (int i = 0; i < MAX_PEERS; i++) s.rc[i].applied = -1; /* set again at the next frame */
    return 0;
}

void opal_esp_rate_counters(uint32_t att[], uint32_t ok[])
{
    memcpy(att, s_att, sizeof s_att);
    memcpy(ok, s_ok, sizeof s_ok);
}

int opal_esp_peer_rate(const uint8_t mac[6])
{
    for (int i = 0; i < s.npeers; i++)
        if (memcmp(s.peers[i], mac, 6) == 0) return s_auto ? LADDER[s.rc[i].cur] : s_rate;
    return -1;
}

static void add_peer(const uint8_t *mac)
{
    esp_now_peer_info_t p = {0};
    memcpy(p.peer_addr, mac, 6);
    p.channel = 0; /* the current channel */
    p.ifidx = WIFI_IF_STA;
    p.encrypt = false; /* OPAL encrypts end to end itself */
    if (esp_now_add_peer(&p) == ESP_OK && memcmp(mac, BCAST, 6) == 0) apply_rate(mac, DEF_RATE);
}

/* Signal of the stations heard lately, peers or not yet: the first rate guess for a new peer. */
#define NRSSI 16
static struct {
    uint8_t mac[6];
    int8_t rssi;
    uint32_t use;
} s_rssi[NRSSI];

static void rssi_note(const uint8_t *mac, int rssi)
{
    int j = 0;
    for (int i = 0; i < NRSSI; i++) {
        if (memcmp(s_rssi[i].mac, mac, 6) == 0) {
            j = i;
            break;
        }
        if (s_rssi[i].use < s_rssi[j].use) j = i;
    }
    memcpy(s_rssi[j].mac, mac, 6);
    s_rssi[j].rssi = (int8_t)rssi;
    s_rssi[j].use = ++s.use_clock;
}

static int rssi_of(const uint8_t *mac)
{
    for (int i = 0; i < NRSSI; i++)
        if (memcmp(s_rssi[i].mac, mac, 6) == 0) return s_rssi[i].rssi;
    return 0;
}

static int ensure_peer(const uint8_t *mac)
{
    s.use_clock++;
    for (int i = 0; i < s.npeers; i++)
        if (memcmp(s.peers[i], mac, 6) == 0) {
            s.peer_use[i] = s.use_clock;
            return i;
        }
    int slot = s.npeers;
    if (s.npeers == MAX_PEERS) {
        slot = 0;
        for (int i = 1; i < MAX_PEERS; i++)
            if (s.peer_use[i] < s.peer_use[slot]) slot = i;
        esp_now_del_peer(s.peers[slot]);
    } else {
        s.npeers++;
    }
    memcpy(s.peers[slot], mac, 6);
    s.peer_use[slot] = s.use_clock;
    s.rc[slot].init = false;
    s.rc[slot].applied = -1;
    s.rc[slot].rssi = (int8_t)rssi_of(mac);
    s.rc[slot].rssi_fast = s.rc[slot].rssi_slow = (int16_t)(s.rc[slot].rssi * 16);
    add_peer(mac);
    return slot;
}

static int peer_slot(const uint8_t *mac)
{
    for (int i = 0; i < s.npeers; i++)
        if (memcmp(s.peers[i], mac, 6) == 0) return i;
    return -1;
}

/* Hands one attempt to ESP-NOW. False if the driver refused it (the frame is then the caller's). */
/* Test (s_hold_rate): change a peer's rate only with nothing in flight. A frame that needs a change waits
 * here, and goes first once the radio is free. */
static fl_t s_def;
static bool s_def_used;
static volatile bool s_hold_rate;
static volatile uint32_t s_held;

static bool attempt(fl_t *f)
{
    const uint8_t *dst = BCAST;
    if (f->slot >= 0) {
        rc_t *c = &s.rc[f->slot];
        dst = s.peers[f->slot];
        if (f->held) {
            f->held = false; /* chosen already */
        } else if (s_auto) {
            if (!c->init) rc_reset(c, c->rssi);
            f->rate = (uint8_t)rc_pick(c, f->attempt, &f->probe);
        } else {
            f->rate = (uint8_t)(f->attempt ? DEF_RATE : s_rate);
        }
        if (s_hold_rate && c->applied != f->rate && s.fl_n > 0) {
            s_def = *f;
            s_def.held = true;
            s_def_used = true;
            s_held++;
            return true; /* the port has it */
        }
        if (c->applied != f->rate) {
            apply_rate(dst, f->rate);
            c->applied = (int8_t)f->rate;
            s_rate_changes++;
        }
    } else {
        f->rate = DEF_RATE;
    }
    int64_t t0 = esp_timer_get_time();
    if (s_t_cb && s.fl_n == s.window - 1) { /* the pipeline had a free place since the last callback */
        s_sum_gap += t0 - s_t_cb;
        s_n_gap++;
    }
    esp_err_t err = s_wedged ? ESP_ERR_ESPNOW_NO_MEM : esp_now_send(dst, f->data, f->len);
    int64_t t1 = esp_timer_get_time();
    s_sum_call += t1 - t0;
    if (err != ESP_OK) {
        s_send_err++;
        s_last_err = (uint16_t)err;
        if (err == ESP_ERR_ESPNOW_NO_MEM && !s_nomem_since) s_nomem_since = t1;
        return false;
    }
    s_nomem_since = 0;
    s_t_send = t1;
    s_sends++;
    s_att[f->rate]++;
    f->alone = s.fl_n == 0;
    f->t_sent = t1;
    f->used = true;
    f->order = ++s.order;
    for (int i = 0; i < MAX_INFLIGHT; i++)
        if (!s.fl[i].used) {
            s.fl[i] = *f;
            break;
        }
    s.fl_n++;
    return true;
}

static void send_next(void)
{
    if (s_def_used && s.fl_n == 0) {
        fl_t f = s_def;
        s_def_used = false;
        if (!attempt(&f)) {
            free(f.data);
            post_txdone(f.tag, false, CK_DIRECT);
        }
    }
    while (!s_def_used && s.count > 0 && s.fl_n < s.window) {
        txi_t it = s.txq[s.head];
        s.head = (s.head + 1) % TXQ;
        s.count--;
        if (s_radio_off) { /* dropped on the floor, like a frame nobody hears */
            free(it.data);
            post_txdone(it.tag, false, CK_DIRECT);
            continue;
        }
        fl_t f = {.tag = it.tag, .data = it.data, .len = it.len, .slot = -1};
        if (memcmp(it.dst, BCAST, 6) != 0) f.slot = (int8_t)ensure_peer(it.dst);
        if (!attempt(&f)) {
            free(it.data);
            post_txdone(it.tag, false, CK_DIRECT);
        }
    }
}

int opal_esp_set_window(int n)
{
    if (n < 1 || n > MAX_INFLIGHT) return -1;
    s.window = n;
    return 0;
}

/* ---- port ---- */

static uint32_t p_now(void *c)
{
    (void)c;
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void p_random(void *c, void *buf, size_t len)
{
    (void)c;
    esp_fill_random(buf, len); /* hardware RNG; the radio is on, so it is a true RNG */
}

static int p_tx(void *c, const uint8_t dst[6], const uint8_t *f, size_t len, uint32_t tag)
{
    (void)c;
    if (s.count == TXQ || len > OPAL_MAX_FRAME) return -1;
    uint8_t *d = malloc(len);
    if (!d) return -1;
    memcpy(d, f, len);
    txi_t *it = &s.txq[(s.head + s.count) % TXQ];
    memcpy(it->dst, dst, 6);
    it->len = (uint16_t)len;
    it->tag = tag;
    it->data = d;
    s.count++;
    send_next();
    return 0;
}

int opal_esp_tx_room(void)
{
    return TXQ - s.count;
}

static int p_set_channel(void *c, uint8_t ch)
{
    (void)c;
    s.channel = ch;
    if (!s.wifi_up) return 0;
    esp_err_t err = esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
    if (err != ESP_OK) ESP_LOGE(TAG, "set channel %u: %s", ch, esp_err_to_name(err));
    return err == ESP_OK ? 0 : -1;
}

/* ESP-NOW out of buffers for a second: it lost some (seen with static Wi-Fi transmit buffers). Start it
 * again; its peers are added back as frames go to them. */
static void wifi_bringup(void);

static void espnow_restart(void)
{
    static int64_t t_last;
    int64_t t = esp_timer_get_time();
    if (t_last && t - t_last < 10000000) {
        /* a Wi-Fi restart did not clear it (seen with two frames in flight): only a reset of the chip does */
        ESP_LOGE(TAG, "Wi-Fi transmit path stuck again after a restart: resetting the controller");
        esp_restart();
    }
    t_last = t;
    ESP_LOGW(TAG, "Wi-Fi transmit path stuck for 1 s: restarting Wi-Fi");
    esp_now_deinit();
    esp_wifi_stop();
    wifi_bringup();
    s_nomem_since = 0;
    s_wedged = false;
    s_restarts++;
}

void opal_esp_debug_wedge(void)
{
    s_wedged = true;
}

void opal_esp_debug_no_retry(bool on)
{
    s_no_retry = on;
}

void opal_esp_debug_hold_rate(bool on)
{
    s_hold_rate = on;
}

uint32_t opal_esp_debug_held(void)
{
    return s_held;
}

uint32_t opal_esp_debug_rc_resets(void)
{
    return s_rc_resets;
}

int opal_esp_rc_ladder(int i)
{
    return i >= 0 && i < NSTEP ? LADDER[i] : -1;
}

int opal_esp_rc_state(const uint8_t mac[6], int *cur, uint16_t p[], uint32_t dt[], uint32_t age[])
{
    int k = peer_slot(mac);
    if (k < 0) return 0;
    const rc_t *c = &s.rc[k];
    uint32_t now = ms_now();
    *cur = c->cur;
    for (int i = 0; i < NSTEP; i++) {
        p[i] = c->p[i];
        dt[i] = c->dt[i];
        age[i] = c->dt[i] ? now - c->t_dt[i] : 0;
    }
    return NSTEP;
}

/* The 802.11 ACK is sent only for frames addressed to the radio's own MAC,
 * so the MAC must be the OPAL address. Changing it needs Wi-Fi stopped. */
static int p_set_address(void *c, const uint8_t a[6])
{
    (void)c;
    if (s.wifi_up && memcmp(a, s.mac, 6) == 0) return 0;
    memcpy(s.mac, a, 6);
    if (s.wifi_up) {
        esp_now_deinit();
        esp_wifi_stop();
    }
    ESP_ERROR_CHECK(esp_wifi_set_mac(WIFI_IF_STA, a));
    wifi_bringup();
    return 0;
}

static void wifi_bringup(void)
{
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE); /* always listening */
    if (s.tx_dbm == 0) s.tx_dbm = CONFIG_OPAL_TX_POWER_DBM;
    esp_wifi_set_max_tx_power(s.tx_dbm * 4); /* unit: 0.25 dBm */
    ESP_ERROR_CHECK(esp_wifi_set_channel(s.channel, WIFI_SECOND_CHAN_NONE));
    ESP_ERROR_CHECK(esp_now_init());
    esp_now_register_recv_cb(recv_cb);
    esp_now_register_send_cb(send_cb);
    add_peer(BCAST);
    s.npeers = 0;
    for (int i = 0; i < MAX_PEERS; i++) s.rc[i].applied = -1;
    s.wifi_up = true;
    for (int i = 0; i < MAX_INFLIGHT; i++) /* lost with the old ESP-NOW instance: confirmed as failed */
        if (s.fl[i].used) post_txdone(0, false, CK_ESPNOW);
}

int opal_esp_set_tx_power(int dbm)
{
    if (dbm < 2 || dbm > 20) return -1;
    s.tx_dbm = (int8_t)dbm;
    if (s.wifi_up && esp_wifi_set_max_tx_power(s.tx_dbm * 4) != ESP_OK) return -1;
    return 0;
}

int opal_esp_channel(void)
{
    return s.channel;
}

int opal_esp_tx_power_q(void)
{
    int8_t q = 0;
    if (s.wifi_up && esp_wifi_get_max_tx_power(&q) == ESP_OK) return q;
    return s.tx_dbm * 4;
}

int opal_esp_load(const char *key, void *buf, size_t len)
{
    size_t n = len;
    return nvs_get_blob(s.nvs, key, buf, &n) == ESP_OK ? (int)n : -1;
}

int opal_esp_store(const char *key, const void *buf, size_t len)
{
    if (nvs_set_blob(s.nvs, key, buf, len) != ESP_OK) return -1;
    return nvs_commit(s.nvs) == ESP_OK ? 0 : -1;
}

static int p_load(void *c, const char *key, void *buf, size_t len)
{
    (void)c;
    return opal_esp_load(key, buf, len);
}

static int p_store(void *c, const char *key, const void *buf, size_t len)
{
    (void)c;
    return opal_esp_store(key, buf, len);
}

/* ---- task ---- */

static void handle(ev_t *e)
{
    if (e->type == EV_RX) {
        int k = peer_slot(e->src);
        if (e->rssi) rssi_note(e->src, e->rssi);
        if (k >= 0 && e->rssi) {
            rc_t *c = &s.rc[k];
            /* a sudden drop of 10 dB (a wall, a pocket): start again from the signal, without waiting */
            /* a sudden fall of 10 dB in the averaged signal (a wall, a pocket): start again from the signal.
             * One frame is not enough: at -80 dBm single readings swing by that much. */
            if (!c->rssi_slow) c->rssi_fast = c->rssi_slow = (int16_t)(e->rssi * 16);
            c->rssi_fast += (int16_t)((e->rssi * 16 - c->rssi_fast) / 4);
            c->rssi_slow += (int16_t)((e->rssi * 16 - c->rssi_slow) / 32);
            if (c->init && s_auto && c->rssi_fast < c->rssi_slow - 10 * 16) {
                rc_reset(c, c->rssi_fast / 16);
                c->rssi_slow = c->rssi_fast;
                s_rc_resets++;
            } else if (c->init && s_auto && c->rssi_fast > c->rssi_slow + 6 * 16) {
                /* the signal came back up by 6 dB: the steps that failed may work now, try them without waiting */
                for (int k = 0; k < NSTEP; k++) c->t_fail[k] = 0, c->fail_streak[k] = 0;
                c->n_since_probe = 50;
                c->rssi_slow = c->rssi_fast;
            }
            c->rssi = e->rssi;
        }
        opal_input(s.o, e->src, e->data, e->len, e->rssi);
    } else {
        if (e->kind == CK_DIRECT) {
            opal_tx_done(s.o, e->tag, e->ok);
            return;
        }
        int k = -1; /* ESP-NOW confirms come in send order: the oldest frame in flight */
        for (int i = 0; i < MAX_INFLIGHT; i++)
            if (s.fl[i].used && (k < 0 || s.fl[i].order < s.fl[k].order)) k = i;
        if (k < 0) return; /* nothing in flight matches: stale */
        fl_t f = s.fl[k];
        s.fl[k].used = false;
        s.fl_n--;
        if (e->ok) s_ok[f.rate]++;
        if (f.slot >= 0 && s_auto) rc_result(&s.rc[f.slot], &f, e->ok);
        /* a failed unicast goes again at a more robust rate: the core hears of a failure only when the
         * neighbour did not answer at 6 Mb/s either (the receiver drops a duplicate as a replay) */
        int tries = s_no_retry ? 1 : s_auto ? 3 : (s_rate == DEF_RATE ? 1 : 2);
        if (!e->ok && f.slot >= 0 && f.attempt + 1 < tries && !s_radio_off) {
            f.attempt++;
            if (attempt(&f)) return; /* the retry takes the freed place in flight */
        }
        free(f.data);
        send_next(); /* the radio first: the next frame goes out while the core and the host hear of this one */
        opal_tx_done(s.o, f.tag, e->ok);
        send_next();
    }
}

static void task(void *arg)
{
    (void)arg;
    uint32_t wait = 1;
    for (;;) {
        ev_t *e = NULL;
        TickType_t ticks = pdMS_TO_TICKS(wait);
        s_loops++;
        s_stage = 1;
        if (xQueueReceive(s.q, &e, ticks ? ticks : 1) == pdTRUE) {
            s_stage = 2;
            xSemaphoreTakeRecursive(s.mtx, portMAX_DELAY);
            do {
                handle(e);
                if (!e->pooled) free(e);
            } while (xQueueReceive(s.q, &e, 0) == pdTRUE);
            xSemaphoreGiveRecursive(s.mtx);
        }
        xSemaphoreTakeRecursive(s.mtx, portMAX_DELAY);
        /* Watchdog: frames in flight and no word from ESP-NOW for a second. Its confirmations were lost
         * (seen once under heavy rate changes); fail the frames rather than stop sending for good. */
        int64_t quiet = esp_timer_get_time() - (s_t_cb > s_t_send ? s_t_cb : s_t_send);
        if (s.fl_n > 0 && quiet > 1000000) {
            ESP_LOGW(TAG, "%d confirmations missing; failing those frames", s.fl_n);
            for (int i = 0; i < MAX_INFLIGHT; i++)
                if (s.fl[i].used) {
                    s.fl[i].used = false;
                    free(s.fl[i].data);
                    opal_tx_done(s.o, s.fl[i].tag, false);
                }
            s.fl_n = 0;
            s_watchdog++;
            if (++s_wd_run >= 2) { /* twice in a row: the transmit path is stuck, not a lost confirmation */
                s_wd_run = 0;
                espnow_restart();
            }
            send_next();
        }
        if (s_nomem_since && esp_timer_get_time() - s_nomem_since > 1000000) espnow_restart();
        s_stage = 3;
        wait = opal_poll(s.o);
        if (s.fl_n > 0 && wait > 100) wait = 100;
        xSemaphoreGiveRecursive(s.mtx);
    }
}

opal_t *opal_esp_lock(void)
{
    xSemaphoreTakeRecursive(s.mtx, portMAX_DELAY);
    return s.o;
}

void opal_esp_unlock(void)
{
    xSemaphoreGiveRecursive(s.mtx);
}

esp_err_t opal_esp_start(const opal_config_t *cfg, const opal_callbacks_t *cb)
{
    ESP_ERROR_CHECK(nvs_open("opal", NVS_READWRITE, &s.nvs));
    s.q = xQueueCreate(QLEN, sizeof(ev_t *));
    if (!s.window) s.window = 1;
    s.mtx = xSemaphoreCreateRecursiveMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    s.channel = cfg->social_channel;

    opal_port_t port = {NULL, p_now, p_random, p_tx, p_set_channel, p_set_address, p_load, p_store};
    s.o = opal_create(cfg, &port, cb);
    if (!s.o) return ESP_ERR_NO_MEM;
    xSemaphoreTakeRecursive(s.mtx, portMAX_DELAY);
    int r = opal_start(s.o);
    xSemaphoreGiveRecursive(s.mtx);
    if (r != OPAL_OK) {
        ESP_LOGE(TAG, "start: %s", opal_err_str(r));
        return ESP_FAIL;
    }
    xTaskCreatePinnedToCore(task, "opal", 6144, NULL, 6, NULL, 1); /* the Wi-Fi task runs on core 0 */
    return ESP_OK;
}

void opal_esp_radio(bool on)
{
    s_radio_off = !on;
}

bool opal_esp_radio_on(void)
{
    return !s_radio_off;
}

void opal_esp_debug(uint32_t out[8])
{
    out[5] = s_sends ? (uint32_t)(s_sum_call / s_sends) : 0;
    out[6] = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL); /* bytes of internal RAM free */
    out[7] = s_cbs ? (uint32_t)(s_sum_flight / s_cbs) : 0;
    s_sum_call = s_sum_gap = s_sum_flight = 0;
    s_n_gap = 0;
    out[0] = s_sends;
    s_sends = 0;
    out[1] = s_cbs;
    s_cbs = 0;
    out[2] = s_rate_changes;
    out[3] = (uint32_t)s.fl_n | (s_watchdog & 0xf) << 8 | (s_restarts & 0xf) << 12 | (uint32_t)s_last_err << 16;
    out[2] |= s_send_err << 16;
    s_send_err = 0;
    /* us per rate change (8 bits), task loop turns (20 bits), task stage (4 bits) */
    uint32_t rc_us = s_rate_changes ? (uint32_t)(s_sum_apply / s_rate_changes) : 0;
    out[4] = (rc_us > 255 ? 255 : rc_us) | (s_loops & 0xfffff) << 8 | (uint32_t)s_stage << 28;
    s_sum_apply = 0;
    s_rate_changes = 0;

}
