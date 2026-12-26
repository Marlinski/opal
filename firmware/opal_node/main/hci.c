/*
 * OPAL HCI, controller side: the binary host interface specified in docs/hci.md.
 *
 * Packets travel as 0x00 COBS(packet) 0x00 on the USB console; main.c's console task hands every decoded
 * packet to hci_input(). Everything written to the port (packets, the console's text, logs) goes under one
 * lock, so that a packet is never cut by a log line.
 */
#include "hci.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "settings.h"
/* from the core's crypto layer, for CRYPTO.BENCH */
int oc_ccm_encrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen, const uint8_t *pt,
                   size_t len, uint8_t *ct);
int oc_ccm_decrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen, const uint8_t *ct,
                   size_t len, uint8_t *pt);
int oc_ccm_encrypt_psa(const uint8_t key[16], const uint8_t nonce[13], const uint8_t *aad, size_t alen,
                       const uint8_t *pt, size_t len, uint8_t *ct);
int opal_selftest(void);

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "driver/usb_serial_jtag.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "opal_esp.h"
#include "psa/crypto.h"
#include "sdkconfig.h"

#define HCI_API 2

enum {
    ST_OK = 0,
    ST_UNKNOWN = -20,
    ST_MALFORMED = -21,
    ST_UNKNOWN_SETTING = -22,
    ST_RANGE = -23,
    ST_NOT_APPLIED = -24,
    ST_NO_OTA = -30,
    ST_REJECTED = -31,
    ST_SHA = -32,
    ST_OFFSET = -33,
    ST_FLASH = -34,
};

static SemaphoreHandle_t s_out;
static volatile bool s_attached;

/* ---- output ---- */

static vprintf_like_t s_log_prev;

static int log_vprintf(const char *fmt, va_list ap)
{
    out_lock();
    int r = s_log_prev(fmt, ap);
    fflush(stdout);
    out_unlock();
    return r;
}

void hci_init(void)
{
    s_out = xSemaphoreCreateRecursiveMutex();
    s_log_prev = esp_log_set_vprintf(log_vprintf);
}

void out_lock(void)
{
    if (s_out) xSemaphoreTakeRecursive(s_out, portMAX_DELAY);
}

void out_unlock(void)
{
    if (s_out) xSemaphoreGiveRecursive(s_out);
}

bool hci_attached(void)
{
    return s_attached;
}

static size_t cobs_enc(const uint8_t *in, size_t n, uint8_t *out)
{
    size_t o = 1, code_at = 0;
    uint8_t code = 1;
    for (size_t i = 0; i < n; i++) {
        if (in[i]) {
            out[o++] = in[i];
            code++;
        }
        if (!in[i] || code == 0xff) {
            out[code_at] = code;
            code = 1;
            code_at = o++;
        }
    }
    out[code_at] = code;
    return o;
}

size_t hci_cobs_dec(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
    size_t i = 0, o = 0;
    while (i < n) {
        uint8_t code = in[i++];
        if (!code) return 0;
        for (uint8_t k = 1; k < code; k++) {
            if (i >= n || o >= cap) return 0;
            out[o++] = in[i++];
        }
        if (code != 0xff && i < n) {
            if (o >= cap) return 0;
            out[o++] = 0;
        }
    }
    return o;
}

static void send_pkt(const uint8_t *p, size_t n)
{
    static uint8_t enc[HCI_MAX_PACKET + HCI_MAX_PACKET / 254 + 4];
    out_lock();
    fflush(stdout);
    enc[0] = 0;
    size_t m = cobs_enc(p, n, enc + 1);
    enc[1 + m] = 0;
    usb_serial_jtag_write_bytes(enc, m + 2, pdMS_TO_TICKS(100));
    out_unlock();
}

/* packet builder */
typedef struct {
    uint8_t *b;
    size_t n, cap;
} pkt_t;
#define PKT(name, size)                                                                                            \
    uint8_t name##_buf[size];                                                                                      \
    pkt_t name = {name##_buf, 0, size}

static void p8(pkt_t *p, uint8_t v)
{
    if (p->n < p->cap) p->b[p->n++] = v;
}
static void p16(pkt_t *p, uint16_t v)
{
    p8(p, v & 0xff);
    p8(p, v >> 8);
}
static void p16be(pkt_t *p, uint16_t v)
{
    p8(p, v >> 8);
    p8(p, v & 0xff);
}
static void p32(pkt_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p8(p, (v >> (8 * i)) & 0xff);
}
static void p32be(pkt_t *p, uint32_t v)
{
    for (int i = 3; i >= 0; i--) p8(p, (v >> (8 * i)) & 0xff);
}
static void pbytes(pkt_t *p, const void *d, size_t n)
{
    if (p->n + n > p->cap) n = p->cap - p->n;
    memcpy(p->b + p->n, d, n);
    p->n += n;
}
static void pstr(pkt_t *p, const char *s)
{
    size_t n = strlen(s);
    if (n > 255) n = 255;
    p8(p, (uint8_t)n);
    pbytes(p, s, n);
}

/* reader */
typedef struct {
    const uint8_t *b;
    size_t n, i;
    bool bad;
} rd_t;

static uint8_t g8(rd_t *r)
{
    if (r->i + 1 > r->n) {
        r->bad = true;
        return 0;
    }
    return r->b[r->i++];
}
static uint16_t g16(rd_t *r)
{
    uint16_t v = g8(r);
    return v | (uint16_t)g8(r) << 8;
}
static uint16_t g16be(rd_t *r)
{
    uint16_t v = (uint16_t)g8(r) << 8;
    return v | g8(r);
}
static uint32_t g32(rd_t *r)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)g8(r) << (8 * i);
    return v;
}
static uint32_t g32be(rd_t *r)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v = v << 8 | g8(r);
    return v;
}
static const uint8_t *gbytes(rd_t *r, size_t n)
{
    if (r->i + n > r->n) {
        r->bad = true;
        return NULL;
    }
    const uint8_t *p = r->b + r->i;
    r->i += n;
    return p;
}
static size_t rest(rd_t *r)
{
    return r->n - r->i;
}

/* ---- events (controller -> host) ---- */

void hci_unitdata_conf(uint16_t tag, bool delivered)
{
    PKT(p, 8);
    p8(&p, 0x81);
    p16(&p, tag);
    p8(&p, delivered);
    send_pkt(p.b, p.n);
}

void hci_unitdata_ind(const opal_addr_t *src, int rssi, uint16_t proto, const uint8_t *d, size_t len)
{
    static uint8_t buf[HCI_MAX_PACKET]; /* OPAL task only */
    pkt_t p = {buf, 0, sizeof buf};
    p8(&p, 0x82);
    pbytes(&p, src->b, 6);
    p8(&p, (uint8_t)(int8_t)rssi);
    p16be(&p, proto);
    pbytes(&p, d, len);
    send_pkt(p.b, p.n);
}

void hci_group_ind(const opal_addr_t *src, int rssi, int scope, uint16_t proto, const uint8_t *d, size_t len)
{
    static uint8_t buf[HCI_MAX_PACKET]; /* OPAL task only */
    pkt_t p = {buf, 0, sizeof buf};
    p8(&p, 0x83);
    pbytes(&p, src->b, 6);
    p8(&p, (uint8_t)(int8_t)rssi);
    p8(&p, (uint8_t)scope);
    p16be(&p, proto);
    pbytes(&p, d, len);
    send_pkt(p.b, p.n);
}

void hci_nbr_ind(const opal_nbr_info_t *n, uint8_t ev)
{
    PKT(p, 96);
    p8(&p, 0x84);
    p8(&p, ev);
    p8(&p, (uint8_t)n->slot);
    pbytes(&p, n->addr.b, 6);
    pbytes(&p, n->pub, 32);
    p8(&p, (uint8_t)n->rssi);
    p32(&p, n->age_ms);
    p16(&p, n->svc_version);
    p8(&p, n->away ? n->away_channel : 0);
    p32(&p, n->away ? n->away_remaining_ms : 0);
    p8(&p, (uint8_t)(int8_t)n->contact);
    pstr(&p, n->contact_name ? n->contact_name : "");
    p8(&p, n->ratio);
    p8(&p, n->meshes);
    send_pkt(p.b, p.n);
}

void hci_boot_ind(int reason)
{
    uint8_t p[2] = {0x8A, (uint8_t)reason};
    send_pkt(p, 2);
}

/* LINKS.ind: a neighbour's link table (answer to NBR.QUERY, scope 0, count 0xFF = refused; or a periodic
 * report received in mesh slot `scope`). */
void hci_links_ind(const opal_addr_t *from, int scope, const opal_link_t *l, int n)
{
    static uint8_t buf[16 + OPAL_REPORT_MAX * 12]; /* OPAL task only */
    pkt_t p = {buf, 0, sizeof buf};
    p8(&p, 0x89);
    pbytes(&p, from->b, 6);
    p8(&p, (uint8_t)scope);
    p8(&p, n < 0 ? 0xFF : (uint8_t)n);
    for (int i = 0; i < n; i++) {
        pbytes(&p, l[i].addr.b, 6);
        p8(&p, (uint8_t)l[i].rssi);
        p8(&p, l[i].ratio);
        p32(&p, l[i].age_ms);
    }
    send_pkt(p.b, p.n);
}

/* service subscriptions: the host only hears about the services it asked for */
#define SUBS 16
static uint32_t s_subs[SUBS];
static int s_nsubs;
static bool s_sub_all;

static bool subscribed(uint32_t id)
{
    if (s_sub_all) return true;
    for (int i = 0; i < s_nsubs; i++)
        if (s_subs[i] == id) return true;
    return false;
}

void hci_svc_ind(const opal_addr_t *src, const opal_svc_t *s, int n)
{
    PKT(p, 8 + OPAL_MAX_SERVICES * (5 + OPAL_SVC_MAX_LEN));
    int count = 0;
    for (int i = 0; i < n; i++) count += subscribed(s[i].id);
    if (!count && n) return; /* nothing this host wants; an empty set (all withdrawn) still goes */
    p8(&p, 0x85);
    pbytes(&p, src->b, 6);
    p8(&p, (uint8_t)count);
    for (int i = 0; i < n; i++)
        if (subscribed(s[i].id)) {
            p32be(&p, s[i].id);
            p8(&p, s[i].len);
            pbytes(&p, s[i].data, s[i].len);
        }
    send_pkt(p.b, p.n);
}

void hci_chan_ind(int st, uint8_t ch, const opal_addr_t *peer, uint32_t lease)
{
    PKT(p, 16);
    static const uint8_t zero[6] = {0};
    p8(&p, 0x86);
    p8(&p, st == OPAL_CHAN_RENDEZVOUS ? 1 : 0);
    p8(&p, ch);
    p32(&p, lease);
    pbytes(&p, peer ? peer->b : zero, 6);
    send_pkt(p.b, p.n);
}

void hci_contact_ind(int idx, const char *name, const opal_addr_t *from)
{
    PKT(p, 32);
    p8(&p, 0x87);
    p8(&p, (uint8_t)idx);
    pstr(&p, name);
    pbytes(&p, from->b, 6);
    send_pkt(p.b, p.n);
}

/* ---- unicast confirmations: tags given by the host ---- */

#define TAGS 32
static struct {
    uint32_t handle;
    uint16_t tag;
} s_tags[TAGS];
static unsigned s_tag_i;

bool hci_confirm(uint32_t handle, bool ok)
{
    for (int i = 0; i < TAGS; i++)
        if (s_tags[i].handle == handle && s_tags[i].tag) {
            hci_unitdata_conf(s_tags[i].tag, ok);
            s_tags[i].tag = 0;
            return true;
        }
    return false;
}

/* ---- firmware update ---- */

static struct {
    bool on;
    esp_ota_handle_t h;
    const esp_partition_t *part;
    uint32_t size, next;
} ota;

/* ---- on-chip traffic test (PERF.TX / PERF.RX): measures the radio without the USB link ---- */

volatile uint32_t g_perf_ok, g_perf_fail; /* every unicast confirmation, counted by main.c */
static volatile uint32_t s_prx_units, s_prx_bytes, s_prx_first, s_prx_last; /* microseconds, low 32 bits */

void hci_perf_rx(size_t len)
{
    uint32_t t = (uint32_t)esp_timer_get_time();
    if (!s_prx_units) s_prx_first = t;
    s_prx_last = t;
    s_prx_units++;
    s_prx_bytes += len;
}

static int perf_tx(const uint8_t *dst, uint16_t size, uint16_t ms, uint8_t rate, uint8_t window, uint16_t proto, pkt_t *res)
{
    static uint8_t payload[OPAL_MAX_PAYLOAD];
    if (size < 1 || size > OPAL_MAX_PAYLOAD || ms < 100 || ms > 4000) return ST_RANGE;
    for (int i = 0; i < size; i++) payload[i] = (uint8_t)i;
    int32_t rate0 = settings_get(SET_PHY_RATE), win0 = settings_get(SET_TX_WINDOW);
    if (rate == 255) opal_esp_set_rate(-1); /* automatic */
    else if (rate && (rate > opal_esp_rate_count() || opal_esp_set_rate(rate - 1))) return ST_RANGE;
    static uint32_t att0[32], ok0r[32], att1[32], ok1r[32];
    opal_esp_rate_counters(att0, ok0r);
    if (window && opal_esp_set_window(window)) return ST_RANGE;
    opal_addr_t a;
    memcpy(a.b, dst, 6);
    uint32_t ok0 = g_perf_ok, fail0 = g_perf_fail, sent = 0, full = 0;
    int64_t in_send = 0;
    int st_last = 0; /* time spent in opal_send: framing and encryption */
    int64_t t0 = esp_timer_get_time(), end = t0 + (int64_t)ms * 1000;
    while (esp_timer_get_time() < end) {
        int64_t ts = esp_timer_get_time();
        opal_t *o = opal_esp_lock();
        int st = opal_send(o, &a, proto, payload, size, NULL);
        opal_esp_unlock();
        in_send += esp_timer_get_time() - ts;
        if (st == OPAL_OK) sent++;
        else if (st == OPAL_ERR_RADIO) { full++; vTaskDelay(1); }
        else { st_last = st; sent = 0; break; }
    }
    int64_t t1 = esp_timer_get_time(); /* last frame queued; now wait for the confirmations */
    while (g_perf_ok - ok0 + g_perf_fail - fail0 < sent && esp_timer_get_time() - t1 < 500000) vTaskDelay(1);
    int64_t t2 = esp_timer_get_time();
    opal_esp_rate_counters(att1, ok1r);
    int final_rate = opal_esp_peer_rate(dst);
    settings_set(SET_PHY_RATE, rate0); /* puts back the configured rate */
    opal_esp_set_window(win0);
    p32(res, sent);
    p32(res, g_perf_ok - ok0);
    p32(res, g_perf_fail - fail0);
    p32(res, (uint32_t)(t2 - t0)); /* first frame queued to last confirmation */
    p32(res, full);
    p32(res, (uint32_t)in_send);
    p32(res, (uint32_t)st_last);
    p8(res, (uint8_t)final_rate);
    int nr = opal_esp_rate_count(), used = 0;
    for (int i = 0; i < nr; i++) used += att1[i] != att0[i];
    p8(res, (uint8_t)used);
    for (int i = 0; i < nr; i++) /* attempts per rate: index, attempts, acknowledged */
        if (att1[i] != att0[i]) {
            p8(res, (uint8_t)i);
            p32(res, att1[i] - att0[i]);
            p32(res, ok1r[i] - ok0r[i]);
        }
    return sent ? ST_OK : (st_last ? st_last : ST_NOT_APPLIED); /* why the first send failed */
}

static int ota_begin(uint32_t size, pkt_t *res)
{
    if (ota.on) esp_ota_abort(ota.h);
    ota.on = false;
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    if (!p) return ST_NO_OTA;
    if (!size || size > p->size) return OPAL_ERR_ARG;
    if (esp_ota_begin(p, size, &ota.h) != ESP_OK) return ST_FLASH;
    ota.on = true;
    ota.part = p;
    ota.size = size;
    ota.next = 0;
    p32(res, p->size);
    pstr(res, p->label);
    return ST_OK;
}

static int ota_data(uint32_t off, const uint8_t *d, size_t n, pkt_t *res)
{
    int st = ST_OK;
    if (!ota.on)
        st = OPAL_ERR_STATE;
    else if (off != ota.next)
        st = ST_OFFSET;
    else if (off + n > ota.size)
        st = OPAL_ERR_ARG;
    else if (esp_ota_write(ota.h, d, n) != ESP_OK) {
        esp_ota_abort(ota.h);
        ota.on = false;
        st = ST_FLASH;
    } else
        ota.next += n;
    p32(res, ota.next);
    return st;
}

static int ota_end(const uint8_t sha[32])
{
    if (!ota.on) return OPAL_ERR_STATE;
    ota.on = false;
    if (ota.next != ota.size) {
        esp_ota_abort(ota.h);
        return OPAL_ERR_STATE;
    }
    if (esp_ota_end(ota.h) != ESP_OK) return ST_REJECTED; /* header, chip, the build's own digest */
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    psa_hash_setup(&op, PSA_ALG_SHA_256);
    static uint8_t b[1024];
    for (uint32_t o = 0; o < ota.size; o += sizeof b) {
        uint32_t k = ota.size - o < sizeof b ? ota.size - o : sizeof b;
        if (esp_partition_read(ota.part, o, b, k) != ESP_OK) {
            psa_hash_abort(&op);
            return ST_FLASH;
        }
        psa_hash_update(&op, b, k);
    }
    uint8_t got[32];
    size_t gl;
    psa_hash_finish(&op, got, sizeof got, &gl);
    if (memcmp(got, sha, 32)) return ST_SHA;
    if (esp_ota_set_boot_partition(ota.part) != ESP_OK) return ST_FLASH;
    return ST_OK;
}

/* ---- commands ---- */

/* A setting as CONFIG.* return it: id u8, value i32, min i32, max i32, default i32, flags u8, name str */
static void put_setting(pkt_t *res, int id)
{
    const setting_t *s = settings_info(id);
    p8(res, (uint8_t)id);
    p32(res, (uint32_t)settings_get(id));
    p32(res, (uint32_t)s->min);
    p32(res, (uint32_t)s->max);
    p32(res, (uint32_t)s->def);
    p8(res, s->flags);
    pstr(res, s->name);
}

static void cmd_info(pkt_t *res)
{
    uint8_t pub[32], ch;
    bool priv;
    uint32_t e;
    opal_addr_t a;
    opal_t *o = opal_esp_lock();
    opal_self(o, &a, pub, &ch, &priv, &e);
    opal_esp_unlock();
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_VALID;
    if (run) esp_ota_get_state_partition(run, &st);
    p8(res, HCI_API);
    pstr(res, CONFIG_IDF_TARGET);
    p16(res, ci.revision);
    pstr(res, app->version);
    pstr(res, hci_node_name());
    pbytes(res, a.b, 6);
    pbytes(res, pub, 32);
    p8(res, ch);
    p8(res, priv);
    p32(res, e);
    p8(res, (uint8_t)opal_features());
    p8(res, esp_ota_get_next_update_partition(NULL) != NULL);
    p8(res, st == ESP_OTA_IMG_PENDING_VERIFY);
    pstr(res, run ? run->label : "");
    p8(res, HCI_DATA_CREDITS);
}

static int command(uint8_t op, rd_t *r, pkt_t *res)
{
    opal_t *o;
    int st = ST_OK;
    switch (op) {
    case 0x01:
        cmd_info(res);
        return ST_OK;
    case 0x02:
        s_attached = true;
        o = opal_esp_lock();
        opal_svc_replay(o); /* what it learnt while no host was attached */
        opal_esp_unlock();
        return ST_OK;
    case 0x03: {
        static opal_nbr_info_t t[OPAL_MAX_NEIGHBOURS];
        o = opal_esp_lock();
        int n = opal_neighbours(o, t, OPAL_MAX_NEIGHBOURS);
        opal_esp_unlock();
        for (int i = 0; i < n; i++) hci_nbr_ind(&t[i], 0xFF);
        p8(res, (uint8_t)n);
        return ST_OK;
    }
    case 0x04: {
        uint32_t id = g32be(r);
        size_t n = rest(r);
        const uint8_t *d = gbytes(r, n);
        if (r->bad) return ST_MALFORMED;
        o = opal_esp_lock();
        st = opal_svc_register(o, id, d, n);
        opal_esp_unlock();
        return st;
    }
    case 0x05: {
        uint32_t id = g32be(r);
        if (r->bad) return ST_MALFORMED;
        o = opal_esp_lock();
        st = opal_svc_withdraw(o, id);
        opal_esp_unlock();
        return st;
    }
    case 0x06:
    case 0x07: {
        uint32_t id = g32be(r);
        if (r->bad) return ST_MALFORMED;
        bool add = op == 0x06;
        if (add) { /* the neighbours' current services come again, within one beacon interval */
            o = opal_esp_lock();
            opal_svc_replay(o);
            opal_esp_unlock();
        }
        if (id == 0xFFFFFFFF) {
            s_sub_all = add;
            if (!add) s_nsubs = 0;
            return ST_OK;
        }
        for (int i = 0; i < s_nsubs; i++)
            if (s_subs[i] == id) {
                if (!add) s_subs[i] = s_subs[--s_nsubs];
                return ST_OK;
            }
        if (!add) return ST_OK;
        if (s_nsubs == SUBS) return OPAL_ERR_NOMEM;
        s_subs[s_nsubs++] = id;
        return ST_OK;
    }
    case 0x08: {
        const uint8_t *k = rest(r) ? gbytes(r, 16) : NULL;
        if (r->bad || rest(r)) return ST_MALFORMED;
        o = opal_esp_lock();
        st = opal_group_set_key(o, k);
        opal_esp_unlock();
        if (st == OPAL_OK) mesh_store(1, k);
        return st;
    }
    case 0x09: {
        opal_addr_t a;
        const uint8_t *b = gbytes(r, 6);
        uint8_t ch = g8(r);
        uint32_t lease = g32(r);
        if (r->bad) return ST_MALFORMED;
        memcpy(a.b, b, 6);
        o = opal_esp_lock();
        st = opal_rendezvous(o, &a, ch, lease);
        opal_esp_unlock();
        return st;
    }
    case 0x0A:
        o = opal_esp_lock();
        st = opal_rendezvous_end(o);
        opal_esp_unlock();
        return st;
    case 0x0B: {
        uint8_t on = g8(r);
        uint32_t ep = g32(r);
        if (r->bad) return ST_MALFORMED;
        o = opal_esp_lock();
        if (ep) st = opal_set_epoch_length(o, ep);
        if (st == ST_OK) st = opal_privacy(o, on != 0);
        opal_esp_unlock();
        return st;
    }
    case 0x0C: {
        uint64_t t = g32(r);
        t |= (uint64_t)g32(r) << 32;
        if (r->bad) return ST_MALFORMED;
        o = opal_esp_lock();
        st = opal_set_time(o, t);
        opal_esp_unlock();
        return st;
    }
    case 0x0D: {
        opal_addr_t a;
        const uint8_t *b = gbytes(r, 6);
        if (r->bad) return ST_MALFORMED;
        memcpy(a.b, b, 6);
        o = opal_esp_lock();
        st = opal_contact_share(o, &a);
        opal_esp_unlock();
        return st;
    }
    case 0x0E: {
        uint8_t n = g8(r);
        const uint8_t *s = gbytes(r, n);
        if (r->bad || n == 0 || n >= OPAL_NAME_LEN) return OPAL_ERR_ARG;
        char name[OPAL_NAME_LEN] = {0};
        memcpy(name, s, n);
        opal_esp_store("nm", name, n + 1);
        return ST_OK;
    }
    case 0x0F: {
        opal_stats_t s;
        o = opal_esp_lock();
        opal_get_stats(o, &s);
        opal_esp_unlock();
        uint32_t v[] = {s.tx_beacon, s.tx_data,     s.tx_group,  s.tx_fail,    s.tx_bytes,
                        s.rx_beacon, s.rx_data,     s.rx_group,  s.rx_bad,     s.rx_auth_fail,
                        s.rx_replay, s.rx_unknown, s.rx_foreign, s.suppressed, s.rotations};
        for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) p32(res, v[i]);
        return ST_OK;
    }
    case 0x10: {
        uint8_t on = g8(r);
        if (r->bad) return ST_MALFORMED;
        opal_esp_radio(on != 0);
        if (on) {
            o = opal_esp_lock();
            st = opal_set_discovery(o, CONFIG_OPAL_IMIN_MS, CONFIG_OPAL_IMAX_MS, CONFIG_OPAL_TRICKLE_K,
                                    CONFIG_OPAL_TRICKLE_DELTA);
            opal_esp_unlock();
        }
        return st;
    }
    case 0x11: {
        uint32_t imin = g32(r), imax = g32(r);
        uint8_t k = g8(r), delta = g8(r);
        if (r->bad) return ST_MALFORMED;
        o = opal_esp_lock();
        st = opal_set_discovery(o, imin, imax, k, delta);
        opal_esp_unlock();
        return st;
    }
    case 0x12: { /* CONFIG.GET: one setting, or all of them */
        if (rest(r) > 0) {
            uint8_t id = g8(r);
            if (r->bad) return ST_MALFORMED;
            if (!settings_info(id)) return ST_UNKNOWN_SETTING;
            p8(res, 1);
            put_setting(res, id);
        } else {
            p8(res, SET_COUNT);
            for (int i = 1; i <= SET_COUNT; i++) put_setting(res, i);
        }
        return ST_OK;
    }
    case 0x13: { /* CONFIG.SET */
        uint8_t id = g8(r);
        int32_t v = (int32_t)g32(r);
        if (r->bad) return ST_MALFORMED;
        int e = settings_set(id, v);
        if (e == -1) return ST_UNKNOWN_SETTING;
        if (e == -2) return ST_RANGE;
        if (e == -3) return ST_NOT_APPLIED;
        put_setting(res, id);
        return ST_OK;
    }
    case 0x14: { /* CONFIG.RESET: one setting, or all (no parameter) */
        uint8_t id = rest(r) > 0 ? g8(r) : 0;
        if (r->bad) return ST_MALFORMED;
        if (settings_reset(id) != 0) return ST_UNKNOWN_SETTING;
        return ST_OK;
    }
    case 0x15: { /* NBR.QUERY: the answer comes as LINKS.ind */
        const uint8_t *b = gbytes(r, 6);
        if (r->bad) return ST_MALFORMED;
        opal_addr_t a;
        memcpy(a.b, b, 6);
        o = opal_esp_lock();
        st = opal_links_query(o, &a);
        opal_esp_unlock();
        return st;
    }
    case 0x16: { /* MESH.JOIN */
        const uint8_t *k = gbytes(r, 16);
        if (r->bad) return ST_MALFORMED;
        uint8_t id[4];
        o = opal_esp_lock();
        int slot = opal_mesh_join(o, k, id);
        opal_esp_unlock();
        if (slot < 0) return slot;
        mesh_store(slot, k);
        p8(res, (uint8_t)slot);
        pbytes(res, id, 4);
        return ST_OK;
    }
    case 0x17: { /* MESH.LEAVE */
        uint8_t slot = g8(r);
        if (r->bad) return ST_MALFORMED;
        o = opal_esp_lock();
        st = opal_mesh_leave(o, slot);
        opal_esp_unlock();
        if (st == OPAL_OK) mesh_store(slot, NULL);
        return st;
    }
    case 0x18: { /* MESH.LIST */
        opal_mesh_info_t m[OPAL_MAX_MESHES];
        o = opal_esp_lock();
        int n = opal_meshes(o, m, OPAL_MAX_MESHES);
        opal_esp_unlock();
        p8(res, (uint8_t)n);
        for (int i = 0; i < n; i++) {
            p8(res, (uint8_t)m[i].slot);
            pbytes(res, m[i].id, 4);
            p8(res, (uint8_t)m[i].members);
        }
        return ST_OK;
    }
    case 0x19: { /* PERF.TX: dst6 size16 ms16 rate8 window8 -> sent acked failed us full (u32 each) */
        const uint8_t *dst = gbytes(r, 6);
        uint16_t size = g16(r), ms = g16(r);
        uint8_t rate = g8(r), window = g8(r);
        if (r->bad) return ST_MALFORMED;
        /* optional: 1 sends test protocol 0x88B5, which the receiver hands to its host instead of counting */
        uint8_t to_host = rest(r) ? g8(r) : 0;
        return perf_tx(dst, size, ms, rate, window, to_host ? OPAL_PROTO_LOCAL1 : OPAL_PROTO_LOCAL2, res);
    }
    case 0x1A: { /* PERF.RX: reset8 -> units bytes first_us last_us (u32 each), then reset if asked */
        uint8_t reset = g8(r);
        if (r->bad) return ST_MALFORMED;
        p32(res, s_prx_units);
        p32(res, s_prx_bytes);
        p32(res, s_prx_first);
        p32(res, s_prx_last);
        if (reset) s_prx_units = s_prx_bytes = 0;
        return ST_OK;
    }
    case 0x1C: { /* RADIO.DEBUG [wedge u8] -> 8 counters (u32 each); wedge 1: test the stuck-driver recovery */
        uint8_t t = rest(r) ? g8(r) : 0; /* 1 wedge; 2 / 3 retries off / on; 4 / 5 hold rate changes on / off */
        if (t == 1) opal_esp_debug_wedge();
        if (t == 2 || t == 3) opal_esp_debug_no_retry(t == 2);
        if (t == 4 || t == 5) opal_esp_debug_hold_rate(t == 4);
        uint32_t d[8];
        opal_esp_debug(d);
        for (int i = 0; i < 8; i++) p32(res, d[i]);
        p32(res, g_usb_rescues); /* 9th: bytes rescued from a stalled USB receive FIFO, times */
        p32(res, opal_esp_debug_held()); /* 10th: frames held back for a rate change (test) */
        p32(res, opal_esp_debug_rc_resets()); /* 11th: rate controller restarts after a fall in signal */
        return ST_OK;
    }
    case 0x1D: { /* RANGE.RESPOND on u8 -> ap_mac[6]: the hidden SoftAP that answers FTM (feasibility) */
        uint8_t on = g8(r);
        if (r->bad) return ST_MALFORMED;
        uint8_t mac[6] = {0};
        if (opal_esp_ftm_respond(on != 0, mac) != 0) return ST_NOT_APPLIED;
        for (int i = 0; i < 6; i++) p8(res, mac[i]);
        return ST_OK;
    }
    case 0x1E: { /* RANGE.FTM resp_mac[6] channel u8 frames u8 -> status u8, rtt_raw u32, rtt_est u32,
                  * dist_cm u32, n u8, n x (rssi i8, rtt_ps u32) */
        const uint8_t *mac = gbytes(r, 6);
        uint8_t ch = g8(r), frames = g8(r);
        if (r->bad) return ST_MALFORMED;
        static opal_esp_ftm_result_t fr;
        int e = opal_esp_ftm_initiate(mac, ch, frames, 4000, &fr);
        if (e != 0) return e == -3 ? ST_NOT_APPLIED : ST_RANGE;
        p8(res, fr.status);
        p32(res, fr.rtt_raw_ns);
        p32(res, fr.rtt_est_ns);
        p32(res, fr.dist_est_cm);
        p8(res, fr.n);
        for (int i = 0; i < fr.n; i++) {
            p8(res, (uint8_t)fr.rssi[i]);
            p32(res, fr.rtt_ps[i]);
        }
        return ST_OK;
    }
    case 0x1F: { /* RADIO.RC dst[6] -> cur u8, n u8, n x (rate u8, p u16, dt_us u32, age_ms u32) */
        const uint8_t *mac = gbytes(r, 6);
        if (r->bad) return ST_MALFORMED;
        int cur = 0;
        uint16_t p[16];
        uint32_t dt[16], age[16];
        opal_esp_lock();
        int n = opal_esp_rc_state(mac, &cur, p, dt, age);
        opal_esp_unlock();
        if (!n) return ST_UNKNOWN;
        p8(res, (uint8_t)cur);
        p8(res, (uint8_t)n);
        for (int i = 0; i < n; i++) {
            p8(res, (uint8_t)opal_esp_rc_ladder(i));
            p16(res, p[i]);
            p32(res, dt[i]);
            p32(res, age[i]);
        }
        return ST_OK;
    }
    case 0x1B: { /* CRYPTO.BENCH: len16 n16 -> us per encryption, us per decryption (u32 each) */
        uint16_t len = g16(r), n = g16(r);
        if (r->bad || len > OPAL_MAX_PAYLOAD || !n) return ST_MALFORMED;
        static uint8_t pt[OPAL_MAX_PAYLOAD + 16], ct[OPAL_MAX_PAYLOAD + 16];
        uint8_t key[16] = {1, 2, 3}, nonce[13] = {4}, aad[12] = {5};
        int64_t t0 = esp_timer_get_time();
        for (int i = 0; i < n; i++) oc_ccm_encrypt(key, nonce, aad, sizeof aad, pt, len, ct);
        int64_t t1 = esp_timer_get_time();
        for (int i = 0; i < n; i++) oc_ccm_decrypt(key, nonce, aad, sizeof aad, ct, len + 8, pt);
        int64_t t2 = esp_timer_get_time();
        p32(res, (uint32_t)((t1 - t0) / n));
        p32(res, (uint32_t)((t2 - t1) / n));
        /* the generic version: its time, and whether both agree on random inputs of every length */
        static uint8_t ct2[OPAL_MAX_PAYLOAD + 16];
        int64_t t3 = esp_timer_get_time();
        for (int i = 0; i < n; i++) oc_ccm_encrypt_psa(key, nonce, aad, sizeof aad, pt, len, ct2);
        p32(res, (uint32_t)((esp_timer_get_time() - t3) / n));
        uint32_t mismatches = 0;
        for (int l = 0; l <= OPAL_MAX_PAYLOAD; l += 7) {
            esp_fill_random(pt, l);
            esp_fill_random(key, 16);
            esp_fill_random(nonce, 13);
            int al = l % 30;
            oc_ccm_encrypt(key, nonce, pt + 1, al, pt, l, ct);
            oc_ccm_encrypt_psa(key, nonce, pt + 1, al, pt, l, ct2);
            if (memcmp(ct, ct2, l + 8)) mismatches++;
            static uint8_t back[OPAL_MAX_PAYLOAD + 16];
            if (oc_ccm_decrypt(key, nonce, pt + 1, al, ct, l + 8, back) || memcmp(back, pt, l)) mismatches++;
            ct[l / 2] ^= 1; /* a flipped bit must be rejected */
            if (!oc_ccm_decrypt(key, nonce, pt + 1, al, ct, l + 8, back)) mismatches++;
        }
        p32(res, mismatches);
        p32(res, (uint32_t)opal_selftest());
        return ST_OK;
    }
    case 0x30: {
        uint32_t size = g32(r);
        if (r->bad) return ST_MALFORMED;
        return ota_begin(size, res);
    }
    case 0x31: {
        uint32_t off = g32(r);
        size_t n = rest(r);
        const uint8_t *d = gbytes(r, n);
        if (r->bad || n > 1024) return ST_MALFORMED;
        return ota_data(off, d, n, res);
    }
    case 0x32: {
        const uint8_t *sha = gbytes(r, 32);
        if (r->bad) return ST_MALFORMED;
        return ota_end(sha);
    }
    case 0x33:
        if (ota.on) esp_ota_abort(ota.h);
        ota.on = false;
        return ST_OK;
    case 0x34:
        return ST_OK; /* the restart happens after the reply, in hci_input */
    }
    return ST_UNKNOWN;
}

static uint8_t s_consumed; /* console task only */

void hci_flow_flush(void)
{
    if (!s_consumed) return;
    uint8_t p[2] = {0x88, s_consumed};
    s_consumed = 0;
    send_pkt(p, 2);
}

void hci_input(const uint8_t *b, size_t n)
{
    if (!n) return;
    rd_t r = {.b = b, .n = n, .i = 1};
    uint8_t code = b[0];
    hci_on_command();
    if (code == 0x40 || code == 0x41) {
        s_consumed++; /* the credit comes back even if the request fails */
        /* Backpressure: take the next data request only when the radio queue has room (a few places are
         * kept for beacons and acknowledgements). Meanwhile the credits stay out, the host waits, and its
         * kernel queues the packets instead of the dongle losing them. Bounded, so a stuck radio drops. */
        for (int i = 0; i < 500 && opal_esp_tx_room() < 6; i++) vTaskDelay(1);
    }
    if (code == 0x40) { /* UNITDATA.req */
        uint16_t tag = g16(&r);
        const uint8_t *dst = gbytes(&r, 6);
        uint16_t proto = g16be(&r);
        size_t len = rest(&r);
        const uint8_t *sdu = gbytes(&r, len);
        if (r.bad || len > OPAL_MAX_PAYLOAD) {
            if (tag) hci_unitdata_conf(tag, false);
            return;
        }
        opal_addr_t a;
        memcpy(a.b, dst, 6);
        uint32_t h = 0;
        opal_t *o = opal_esp_lock();
        int st = opal_send(o, &a, proto, sdu, len, &h);
        if (st == OPAL_OK && tag) { /* recorded before the OPAL task can confirm it */
            s_tags[s_tag_i % TAGS].handle = h;
            s_tags[s_tag_i % TAGS].tag = tag;
            s_tag_i++;
        }
        opal_esp_unlock();
        if (st != OPAL_OK && tag) hci_unitdata_conf(tag, false);
        return;
    }
    if (code == 0x41) { /* GROUP.req */
        uint8_t scope = g8(&r);
        uint16_t proto = g16be(&r);
        size_t len = rest(&r);
        const uint8_t *sdu = gbytes(&r, len);
        if (r.bad || len > OPAL_MAX_PAYLOAD) return;
        opal_t *o = opal_esp_lock();
        if (scope == 0) opal_group_send(o, true, proto, sdu, len);
        else opal_mesh_send(o, scope, proto, sdu, len);
        opal_esp_unlock();
        return;
    }
    if (code < 0x01 || code > 0x3F) return;
    uint8_t seq = g8(&r);
    static uint8_t resbuf[512]; /* console task only */
    pkt_t res = {resbuf, 0, sizeof resbuf};
    p8(&res, 0x80);
    p8(&res, code);
    p8(&res, seq);
    p8(&res, 0);
    int st = r.bad ? ST_MALFORMED : command(code, &r, &res);
    res.b[3] = (uint8_t)(int8_t)st;
    if (st != ST_OK && code != 0x31) res.n = 4; /* OTA.DATA keeps its `next` on error */
    send_pkt(res.b, res.n);
    if (code == 0x34) {
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    }
}
