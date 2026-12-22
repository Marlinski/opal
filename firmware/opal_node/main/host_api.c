/*
 * Machine interface for a host (the Android test app, scripts): JSON lines over the same console.
 *
 * Request:  j <id> <op> [args]        payloads and names are hex, so nothing needs escaping
 * Reply:    {"id":N,"ok":true,...}    or {"id":N,"ok":false,"err":"..."}
 * Events:   {"ev":"nbr"|"rx"|"ack"|"group"|"attr"|"chan"|"contact",...}
 *
 * The first `j` request switches event output to JSON; `j <id> text` switches it back. Lines that do
 * not start with '{' (prompt, echo, logs) are not part of the interface and a host ignores them.
 * Every line is written with a single call so that the OPAL task and the console never interleave.
 */
#include "host_api.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_timer.h"
#include "opal_esp.h"
#include "sdkconfig.h"

static volatile bool g_api;

bool api_active(void)
{
    return g_api;
}

/* ---- line builder ---- */

/* A line holds at most one 1440-byte payload in hex plus its fields. Lines live on the heap: the
 * OPAL task's stack is 6 KB. If the heap is exhausted the line is dropped, never truncated. */
#define LINE_CAP 3200
typedef struct {
    size_t n;
    char b[LINE_CAP];
} line_t;

static line_t *lnew(void)
{
    line_t *l = malloc(sizeof *l);
    if (l) l->n = 0;
    return l;
}

static void lp(line_t *l, const char *fmt, ...)
{
    if (l->n >= sizeof l->b) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(l->b + l->n, sizeof l->b - l->n, fmt, ap);
    va_end(ap);
    if (r > 0) l->n += (size_t)r;
    if (l->n > sizeof l->b - 1) l->n = sizeof l->b - 1;
}

static void lhex(line_t *l, const uint8_t *d, size_t len)
{
    for (size_t i = 0; i < len && l->n + 3 < sizeof l->b; i++) lp(l, "%02x", d[i]);
}

static void lstr(line_t *l, const char *s) /* JSON string body; names are short and plain */
{
    for (; *s && l->n + 7 < sizeof l->b; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            lp(l, "\\%c", c);
        else if (c < 0x20)
            lp(l, "\\u%04x", c);
        else
            lp(l, "%c", c);
    }
}

static void lend(line_t *l)
{
    lp(l, "}\n");
    fwrite(l->b, 1, l->n, stdout);
    fflush(stdout);
    free(l);
}

static void laddr(line_t *l, const char *key, const opal_addr_t *a)
{
    char s[18];
    opal_addr_str(a, s);
    lp(l, ",\"%s\":\"%s\"", key, s);
}

static long long now_us(void)
{
    return (long long)esp_timer_get_time();
}

/* ---- attribute cache: the core reports attributes only when they change ---- */

#define AC_N 24
static struct {
    opal_addr_t addr;
    opal_attr_t at;
    bool used;
} ac[AC_N];

static void ac_put(const opal_addr_t *a, const opal_attr_t *at)
{
    int free_i = -1;
    for (int i = 0; i < AC_N; i++) {
        if (ac[i].used && !memcmp(&ac[i].addr, a, sizeof *a) && ac[i].at.type == at->type) {
            ac[i].at = *at;
            return;
        }
        if (!ac[i].used && free_i < 0) free_i = i;
    }
    if (free_i < 0) free_i = (int)(esp_timer_get_time() % AC_N);
    ac[free_i].used = true;
    ac[free_i].addr = *a;
    ac[free_i].at = *at;
}

static void ac_drop(const opal_addr_t *a)
{
    for (int i = 0; i < AC_N; i++)
        if (ac[i].used && !memcmp(&ac[i].addr, a, sizeof *a)) ac[i].used = false;
}

/* ---- events ---- */

static const char *EVN[] = {"new", "updated", "away", "back", "lost"};

static void l_nbr(line_t *l, const opal_nbr_info_t *n)
{
    laddr(l, "addr", &n->addr);
    lp(l, ",\"slot\":%d,\"rssi\":%d,\"age_ms\":%" PRIu32, n->slot, n->rssi, n->age_ms);
    if (n->contact_name) {
        lp(l, ",\"contact\":\"");
        lstr(l, n->contact_name);
        lp(l, "\"");
    }
    if (n->away) lp(l, ",\"away_ch\":%u,\"away_ms\":%" PRIu32, n->away_channel, n->away_remaining_ms);
    lp(l, ",\"attrs\":{");
    bool first = true;
    for (int i = 0; i < AC_N; i++)
        if (ac[i].used && !memcmp(&ac[i].addr, &n->addr, sizeof n->addr)) {
            lp(l, "%s\"%u\":\"", first ? "" : ",", ac[i].at.type);
            lhex(l, ac[i].at.value, ac[i].at.len);
            lp(l, "\"");
            first = false;
        }
    lp(l, "}");
}

void api_ev_nbr(const opal_nbr_info_t *n, int ev)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"ev\":\"nbr\",\"kind\":\"%s\",\"t_us\":%lld", EVN[ev], now_us());
    l_nbr(l, n);
    lend(l);
}

void api_ev_rx(const opal_addr_t *src, const uint8_t *d, size_t len, int rssi)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"ev\":\"rx\",\"t_us\":%lld,\"rssi\":%d", now_us(), rssi);
    laddr(l, "src", src);
    lp(l, ",\"hex\":\"");
    lhex(l, d, len);
    lp(l, "\"");
    lend(l);
}

void api_ev_ack(uint32_t h, bool ok)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"ev\":\"ack\",\"t_us\":%lld,\"h\":%" PRIu32 ",\"delivered\":%s", now_us(), h, ok ? "true" : "false");
    lend(l);
}

void api_ev_group(const opal_addr_t *src, bool pub, const uint8_t *d, size_t len, int rssi)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"ev\":\"group\",\"t_us\":%lld,\"public\":%s,\"rssi\":%d", now_us(), pub ? "true" : "false", rssi);
    laddr(l, "src", src);
    lp(l, ",\"hex\":\"");
    lhex(l, d, len);
    lp(l, "\"");
    lend(l);
}

void api_note_attr(const opal_addr_t *src, const opal_attr_t *at)
{
    if (at->len)
        ac_put(src, at);
    else
        for (int i = 0; i < AC_N; i++)
            if (ac[i].used && !memcmp(&ac[i].addr, src, sizeof *src) && ac[i].at.type == at->type) ac[i].used = false;
}

void api_note_nbr(const opal_nbr_info_t *n, int ev)
{
    if (ev == OPAL_NBR_LOST) ac_drop(&n->addr);
}

void api_ev_attr(const opal_addr_t *src, const opal_attr_t *at)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"ev\":\"attr\",\"t_us\":%lld,\"type\":%u", now_us(), at->type);
    laddr(l, "src", src);
    lp(l, ",\"hex\":\"");
    lhex(l, at->value, at->len);
    lp(l, "\"");
    lend(l);
}

void api_ev_chan(int st, uint8_t ch, const opal_addr_t *peer, uint32_t lease)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"ev\":\"chan\",\"t_us\":%lld,\"state\":\"%s\",\"channel\":%u,\"lease_ms\":%" PRIu32, now_us(),
       st == OPAL_CHAN_RENDEZVOUS ? "rendezvous" : "social", ch, lease);
    if (peer) laddr(l, "peer", peer);
    lend(l);
}

void api_ev_contact(int idx, const char *name, const opal_addr_t *from)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"ev\":\"contact\",\"index\":%d,\"name\":\"", idx);
    lstr(l, name);
    lp(l, "\"");
    laddr(l, "from", from);
    lend(l);
}

/* ---- requests ---- */

static int unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = strlen(s);
    if (n % 2 || n / 2 > cap) return -1;
    for (size_t i = 0; i < n / 2; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    return (int)(n / 2);
}

static void reply_err(long id, const char *err)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"id\":%ld,\"ok\":false,\"err\":\"", id);
    lstr(l, err);
    lp(l, "\"");
    lend(l);
}

static void reply_ok(long id)
{
    line_t *l = lnew();
    if (!l) return;
    lp(l, "{\"id\":%ld,\"ok\":true", id);
    lend(l);
}

static int done(long id, int r)
{
    if (r == OPAL_OK)
        reply_ok(id);
    else
        reply_err(id, opal_err_str(r));
    return r == OPAL_OK ? 0 : 1;
}

static int dst(opal_t *o, const char *s, opal_addr_t *a)
{
    (void)o;
    return opal_addr_parse(s, a);
}

int api_cmd(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: j <id> <op> [args]   (machine interface, JSON replies; see host_api.c)\n");
        return 1;
    }
    long id = strtol(argv[1], NULL, 10);
    const char *op = argv[2];
    static uint8_t buf[OPAL_MAX_PAYLOAD];
    opal_t *o;
    opal_addr_t a;
    int r;
    g_api = strcmp(op, "text") != 0;

    if (!strcmp(op, "hello") || !strcmp(op, "info")) {
        uint8_t pub[32], ch;
        bool priv;
        uint32_t e;
        o = opal_esp_lock();
        opal_self(o, &a, pub, &ch, &priv, &e);
        opal_esp_unlock();
        esp_chip_info_t ci;
        esp_chip_info(&ci);
        const esp_app_desc_t *app = esp_app_get_description();
        unsigned f = opal_features();
        line_t *l = lnew();
    if (!l) return 1;
        lp(l, "{\"id\":%ld,\"ok\":true,\"api\":1,\"chip\":\"%s\",\"rev\":%d,\"firmware\":\"", id, CONFIG_IDF_TARGET,
           ci.revision);
        lstr(l, app->version);
        lp(l, "\",\"name\":\"");
        lstr(l, api_name());
        lp(l, "\"");
        laddr(l, "addr", &a);
        lp(l, ",\"pub\":\"");
        lhex(l, pub, 32);
        lp(l, "\",\"channel\":%u,\"privacy\":%s,\"epoch\":%" PRIu32
               ",\"features\":{\"privacy\":%s,\"rendezvous\":%s,\"seen_filter\":%s}",
           ch, priv ? "true" : "false", e, f & OPAL_FEAT_PRIVACY ? "true" : "false",
           f & OPAL_FEAT_RENDEZVOUS ? "true" : "false", f & OPAL_FEAT_SEEN_FILTER ? "true" : "false");
        lend(l);
        return 0;
    }
    if (!strcmp(op, "text")) {
        reply_ok(id);
        return 0;
    }
    if (!strcmp(op, "nbrs")) {
        static opal_nbr_info_t t[OPAL_MAX_NEIGHBOURS];
        o = opal_esp_lock();
        int n = opal_neighbours(o, t, OPAL_MAX_NEIGHBOURS);
        opal_esp_unlock();
        line_t *l = lnew();
    if (!l) return 1;
        lp(l, "{\"id\":%ld,\"ok\":true,\"nbrs\":[", id);
        for (int i = 0; i < n; i++) {
            lp(l, "%s{\"_\":0", i ? "," : "");
            l_nbr(l, &t[i]);
            lp(l, "}");
        }
        lp(l, "]");
        lend(l);
        return 0;
    }
    if (!strcmp(op, "send") && argc == 5) {
        int len = unhex(argv[4], buf, sizeof buf);
        if (len <= 0) return done(id, OPAL_ERR_ARG);
        uint32_t h = 0;
        o = opal_esp_lock();
        r = dst(o, argv[3], &a);
        long long t = now_us();
        if (r == OPAL_OK) r = opal_send(o, &a, buf, (size_t)len, &h);
        opal_esp_unlock();
        if (r != OPAL_OK) return done(id, r);
        line_t *l = lnew();
    if (!l) return 1;
        lp(l, "{\"id\":%ld,\"ok\":true,\"h\":%" PRIu32 ",\"t_us\":%lld", id, h, t);
        lend(l);
        return 0;
    }
    if (!strcmp(op, "bcast") && argc == 4) {
        int len = unhex(argv[3], buf, sizeof buf);
        if (len <= 0) return done(id, OPAL_ERR_ARG);
        o = opal_esp_lock();
        r = opal_group_send(o, true, buf, (size_t)len);
        opal_esp_unlock();
        return done(id, r);
    }
    if (!strcmp(op, "attr") && (argc == 4 || argc == 5)) {
        int len = argc == 5 ? unhex(argv[4], buf, OPAL_ATTR_MAX_LEN) : 0;
        if (len < 0) return done(id, OPAL_ERR_ARG);
        o = opal_esp_lock();
        r = opal_attr_publish(o, (uint8_t)atoi(argv[3]), buf, (size_t)len);
        opal_esp_unlock();
        return done(id, r);
    }
    if (!strcmp(op, "rdv") && argc == 6) {
        o = opal_esp_lock();
        r = dst(o, argv[3], &a);
        if (r == OPAL_OK) r = opal_rendezvous(o, &a, (uint8_t)atoi(argv[4]), (uint32_t)atoi(argv[5]) * 1000);
        opal_esp_unlock();
        return done(id, r);
    }
    if (!strcmp(op, "rdvend")) {
        o = opal_esp_lock();
        r = opal_rendezvous_end(o);
        opal_esp_unlock();
        return done(id, r);
    }
    if (!strcmp(op, "time") && argc == 4) {
        o = opal_esp_lock();
        r = opal_set_time(o, strtoull(argv[3], NULL, 10));
        opal_esp_unlock();
        return done(id, r);
    }
    if (!strcmp(op, "privacy") && (argc == 4 || argc == 5)) {
        o = opal_esp_lock();
        r = OPAL_OK;
        if (argc == 5) r = opal_set_epoch_length(o, (uint32_t)atoi(argv[4]));
        if (r == OPAL_OK) r = opal_privacy(o, !strcmp(argv[3], "on"));
        opal_esp_unlock();
        return done(id, r);
    }
    if (!strcmp(op, "radio") && argc == 4) {
        /* off: the node goes silent and deaf, as if it had left range; on: it comes back and announces
         * itself at once (Trickle restarts at Imin) */
        bool on = !strcmp(argv[3], "on");
        opal_esp_radio(on);
        r = OPAL_OK;
        if (on) {
            o = opal_esp_lock();
            r = opal_set_discovery(o, CONFIG_OPAL_IMIN_MS, CONFIG_OPAL_IMAX_MS, CONFIG_OPAL_TRICKLE_K, CONFIG_OPAL_TRICKLE_DELTA);
            opal_esp_unlock();
        }
        return done(id, r);
    }
    if (!strcmp(op, "share") && argc == 4) {
        o = opal_esp_lock();
        r = dst(o, argv[3], &a);
        if (r == OPAL_OK) r = opal_contact_share(o, &a);
        opal_esp_unlock();
        return done(id, r);
    }
    if (!strcmp(op, "stats")) {
        opal_stats_t s;
        o = opal_esp_lock();
        opal_get_stats(o, &s);
        opal_esp_unlock();
        line_t *l = lnew();
    if (!l) return 1;
        lp(l,
           "{\"id\":%ld,\"ok\":true,\"tx_beacon\":%" PRIu32 ",\"tx_data\":%" PRIu32 ",\"tx_group\":%" PRIu32
           ",\"tx_fail\":%" PRIu32 ",\"rx_beacon\":%" PRIu32 ",\"rx_data\":%" PRIu32 ",\"rx_group\":%" PRIu32
           ",\"suppressed\":%" PRIu32 ",\"rotations\":%" PRIu32,
           id, s.tx_beacon, s.tx_data, s.tx_group, s.tx_fail, s.rx_beacon, s.rx_data, s.rx_group, s.suppressed,
           s.rotations);
        lend(l);
        return 0;
    }
    reply_err(id, "unknown op or wrong arguments");
    return 1;
}
