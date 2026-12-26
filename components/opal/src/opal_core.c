/*
 * OPAL protocol core: discovery (Trickle), zero-handshake links, unicast,
 * group data, service advertisement, pairwise channel rendezvous and the privacy
 * extension. See docs/whitepaper.html for the design and docs/frames.md for
 * the wire format.
 */
#include "opal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "opal_config.h"
#include "opal_crypto.h"

/* ---- wire format ---------------------------------------------------------- */

#define MAGIC0 'O'
#define MAGIC1 'P'
#define HDR_LEN 5 /* magic(2) ver|type(1) flags(1) prio(1) */
#define TAG_LEN 8

#define T_BEACON 1
#define T_DATA 2
#define T_GROUP 3

#define F_PRIVACY 0x01

#define BEACON_FIXED (HDR_LEN + 32 + 4 + 2 + 1) /* + pub, seq, services version, home channel */
#define DATA_HDR (HDR_LEN + 4 + 4)              /* + link id, seq */
#define GROUP_HDR (HDR_LEN + 4 + 4)             /* + group id, seq */

#define TLV_SVC 1   /* [service id, 4][data...] */
#define TLV_AWAY 2  /* [channel][remaining ms, 4] */
#define TLV_RECOG 3 /* [tag, 8] */
#define TLV_EPOCH 4 /* [epoch, 4] */
#define TLV_SEEN 5  /* [Bloom filter of the neighbours heard, 16] */
#define TLV_BCNT 6  /* [beacon counter, 2]: gaps are missed beacons (link quality) */
#define TLV_MESH 7  /* [mesh id, 4][proof, 4]: membership, proof = HMAC(K_mesh, "opal-mesh" | pub | seq) */
#define TLV_MREP 8  /* [mesh id, 4][CCM(K_mesh, link report)][tag, 8]: periodic report to a mesh */
#define LINK_LEN 10 /* a link in a report: [addr, 6][rssi][ratio %][age, 2, in 100 ms] */
#define SEEN_BITS 128

/* first plaintext byte of a DATA frame */
#define IN_USER 0
#define IN_RDV_REQ 1 /* [channel][lease ms, 4] */
#define IN_RDV_ACK 2 /* [channel][lease ms, 4] */
#define IN_RDV_NAK 3
#define IN_RDV_END 4
#define IN_CONTACT 5 /* [R, 32][name, 16] */
#define IN_NBR_REQ 6 /* link query */
#define IN_NBR_REP 7 /* [status: 0 ok, 1 refused][count][links] */

static const uint8_t BCAST[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

/* ---- state ---------------------------------------------------------------- */

typedef struct {
    bool used;
    opal_addr_t addr;
    uint8_t pub[32];
    uint8_t key[16];
    uint8_t lid[4];
    bool key_ok;
    bool key_tried; /* derivation attempted for the current pair of keys */
    uint8_t my_dir; /* direction bit of frames I send to this neighbour */
    uint8_t prio;
    int8_t rssi;
    uint32_t last_heard;
    uint16_t svc_ver;
    bool svc_replay; /* deliver its services again at its next beacon (a host subscribed late) */
    uint32_t rx_hi;
    uint64_t rx_win;
    bool rx_init;
    bool away;
    uint8_t away_ch;
    uint32_t away_until;
    int contact;
    uint8_t fails; /* consecutive unacknowledged unicasts */
    uint8_t meshes;   /* meshes it proved membership of, bit k-1 = slot k */
    uint16_t bcnt;    /* last beacon counter heard */
    bool bcnt_init;
    uint16_t ratio_q; /* beacon reception ratio, 0..65535, EWMA */
} nbr_t;

typedef struct {
    bool used;
    uint8_t key[16], id[4];
} mesh_t;

typedef struct {
    bool used;
    uint32_t tag;
    uint8_t kind;
    opal_addr_t dst;
} ptx_t;

enum { K_BEACON, K_USER, K_CTRL, K_GROUP };
enum { RDV_IDLE, RDV_PROPOSED, RDV_SWITCHING, RDV_ON };

typedef struct {
    uint32_t imin, imax, I, start, t;
    uint8_t k, c, delta, changes;
    bool fired;
} trickle_t;

typedef struct {
    char name[OPAL_NAME_LEN];
    uint8_t R[32];
} contact_t;

struct opal {
    opal_config_t cfg;
    opal_port_t port;
    opal_callbacks_t cb;
    bool started;

    /* identity in use */
    uint8_t priv[32], pub[32];
    opal_addr_t addr;
    uint8_t static_priv[32];
    uint8_t prio;
    uint8_t channel;

    uint32_t seq, seq_ceiling;
    uint32_t next_tag;
    ptx_t ptx[24];

    nbr_t nbr[OPAL_MAX_NEIGHBOURS];
    trickle_t tr;
    bool reply_pending;
    uint32_t reply_at;
    uint32_t quiet_until;
    uint32_t last_tx; /* any frame of ours: presence for our neighbours */

    opal_svc_t svcs[OPAL_MAX_SERVICES];
    int nsvcs;
    uint16_t svc_ver;

    mesh_t mesh[OPAL_MAX_MESHES];
    uint16_t bcnt;
    uint8_t report_policy;
    uint32_t report_period_ms, next_report;

    /* rendezvous */
    int rdv_state;
    int rdv_peer;
    uint8_t rdv_ch;
    uint32_t rdv_lease;
    uint32_t rdv_deadline; /* proposal timeout */
    uint32_t rdv_end;      /* lease end */
    uint32_t rdv_seen_by;  /* must hear the peer before this */
    bool rdv_seen;
    uint32_t switch_after_tag;
    bool switch_after_set;
    bool switch_is_return;

    /* privacy */
    bool time_known;
    uint64_t unix_base;
    uint32_t ms_base;
    bool priv_on, priv_init;
    uint8_t S[32], R[32];
    uint32_t epoch;
    contact_t contacts[OPAL_MAX_CONTACTS];
    int ncontacts;

    opal_stats_t st;
    uint8_t buf[OPAL_MAX_FRAME];
    uint8_t pt[OPAL_MAX_FRAME];
};

/* ---- helpers --------------------------------------------------------------- */

static inline bool reached(uint32_t now, uint32_t t)
{
    return (int32_t)(now - t) >= 0;
}

static inline uint32_t now_ms(opal_t *o)
{
    return o->port.now_ms(o->port.ctx);
}

static uint32_t rnd32(opal_t *o)
{
    uint32_t r;
    o->port.random(o->port.ctx, &r, sizeof r);
    return r;
}

static uint32_t rnd_range(opal_t *o, uint32_t lo, uint32_t hi) /* [lo, hi) */
{
    return hi > lo ? lo + rnd32(o) % (hi - lo) : lo;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int hmac2(uint8_t out[32], const uint8_t *key, size_t klen, const void *a, size_t alen, const void *b,
                 size_t blen)
{
    uint8_t m[128];
    if (alen + blen > sizeof m) return -1;
    memcpy(m, a, alen);
    if (blen) memcpy(m + alen, b, blen);
    return oc_hmac_sha256(out, key, klen, m, alen + blen);
}

/* HKDF-SHA256 (RFC 5869), output up to 32 bytes. */
static int hkdf(uint8_t *okm, size_t n, const uint8_t *salt, size_t slen, const uint8_t *ikm, size_t ilen,
                const char *info)
{
    uint8_t prk[32], t[32];
    uint8_t one = 1;
    if (n > 32 || oc_hmac_sha256(prk, salt, slen, ikm, ilen)) return -1;
    if (hmac2(t, prk, 32, info, strlen(info), &one, 1)) return -1;
    memcpy(okm, t, n);
    return 0;
}

static void derive_addr(const uint8_t pub[32], opal_addr_t *a)
{
    uint8_t m[9 + 32], h[32];
    memcpy(m, "opal-addr", 9);
    memcpy(m + 9, pub, 32);
    oc_sha256(h, m, sizeof m);
    memcpy(a->b, h, 6);
    a->b[0] = (a->b[0] & 0xfc) | 0x02; /* unicast, locally administered */
}

/* Addresses are already hashes: two bit positions come straight from their bytes. */
static void seen_add(uint8_t f[16], const uint8_t *a)
{
    unsigned h1 = ((a[2] << 8) | a[3]) % SEEN_BITS, h2 = ((a[4] << 8) | a[5]) % SEEN_BITS;
    f[h1 / 8] |= 1 << (h1 % 8);
    f[h2 / 8] |= 1 << (h2 % 8);
}

static bool seen_has(const uint8_t f[16], const uint8_t *a)
{
    unsigned h1 = ((a[2] << 8) | a[3]) % SEEN_BITS, h2 = ((a[4] << 8) | a[5]) % SEEN_BITS;
    return (f[h1 / 8] & (1 << (h1 % 8))) && (f[h2 / 8] & (1 << (h2 % 8)));
}

static bool addr_eq(const opal_addr_t *a, const uint8_t *b)
{
    return memcmp(a->b, b, 6) == 0;
}

void opal_addr_str(const opal_addr_t *a, char out[18])
{
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", a->b[0], a->b[1], a->b[2], a->b[3], a->b[4], a->b[5]);
}

int opal_addr_parse(const char *s, opal_addr_t *a)
{
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return OPAL_ERR_ARG;
    for (int i = 0; i < 6; i++) {
        if (v[i] > 255) return OPAL_ERR_ARG;
        a->b[i] = (uint8_t)v[i];
    }
    return OPAL_OK;
}

const char *opal_err_str(int e)
{
    switch (e) {
    case OPAL_OK: return "ok";
    case OPAL_ERR_ARG: return "bad argument";
    case OPAL_ERR_UNKNOWN: return "unknown neighbour";
    case OPAL_ERR_AWAY: return "neighbour is away on another channel";
    case OPAL_ERR_BUSY: return "rendezvous already in progress";
    case OPAL_ERR_NOMEM: return "out of memory";
    case OPAL_ERR_RADIO: return "radio error";
    case OPAL_ERR_STATE: return "wrong state";
    case OPAL_ERR_CRYPTO: return "crypto error";
    case OPAL_ERR_TIME: return "time not set";
    case OPAL_ERR_DISABLED: return "feature disabled in this build";
    default: return "?";
    }
}

/* ---- Trickle (RFC 6206) with a change threshold ----------------------------- */

static void tr_begin(trickle_t *t, uint32_t now, uint32_t r)
{
    t->start = now;
    t->t = t->I / 2 + (t->I > 1 ? r % (t->I / 2 + 1) : 0);
    t->c = 0;
    t->changes = 0;
    t->fired = false;
}

static void tr_reset(trickle_t *t, uint32_t now, uint32_t r)
{
    if (t->I == t->imin) return;
    t->I = t->imin;
    tr_begin(t, now, r);
}

/* Returns true when a beacon is due now. */
static bool tr_poll(trickle_t *t, uint32_t now, uint32_t r, bool *suppressed)
{
    bool fire = false;
    *suppressed = false;
    if (!t->fired && reached(now, t->start + t->t)) {
        t->fired = true;
        if (t->k == 0 || t->c < t->k)
            fire = true;
        else
            *suppressed = true;
    }
    if (reached(now, t->start + t->I)) {
        t->I = t->I * 2 > t->imax ? t->imax : t->I * 2;
        tr_begin(t, now, r);
    }
    return fire;
}

static uint32_t tr_next(const trickle_t *t)
{
    return t->fired ? t->start + t->I : t->start + t->t;
}

/* ---- persistence --------------------------------------------------------- */

static void store_contacts(opal_t *o)
{
    uint8_t blob[1 + OPAL_MAX_CONTACTS * sizeof(contact_t)];
    blob[0] = (uint8_t)o->ncontacts;
    memcpy(blob + 1, o->contacts, o->ncontacts * sizeof(contact_t));
    o->port.store(o->port.ctx, "ct", blob, 1 + o->ncontacts * sizeof(contact_t));
}

static void load_contacts(opal_t *o)
{
    uint8_t blob[1 + OPAL_MAX_CONTACTS * sizeof(contact_t)];
    int n = o->port.load(o->port.ctx, "ct", blob, sizeof blob);
    if (n < 1 || blob[0] > OPAL_MAX_CONTACTS || (size_t)n < 1 + blob[0] * sizeof(contact_t)) return;
    o->ncontacts = blob[0];
    memcpy(o->contacts, blob + 1, o->ncontacts * sizeof(contact_t));
}

#define SEQ_BLOCK 4096

static uint32_t next_seq(opal_t *o)
{
    uint32_t s = o->seq++;
    if (!reached(o->seq_ceiling, o->seq + 1)) { /* reserve the next block before using it */
        o->seq_ceiling = o->seq + SEQ_BLOCK;
        uint8_t b[4];
        put32(b, o->seq_ceiling);
        o->port.store(o->port.ctx, o->priv_on ? "pq" : "sq", b, 4);
    }
    return s;
}

/* Start a sequence space for the identity in use. Static identities resume above
 * the persisted ceiling; a fresh epoch identity starts at a random point so the
 * counter does not link it to the previous epoch. */
static void seq_restart(opal_t *o, bool fresh)
{
    uint8_t b[4];
    const char *key = o->priv_on ? "pq" : "sq";
    if (!fresh && o->port.load(o->port.ctx, key, b, 4) == 4)
        o->seq = get32(b);
    else
        o->seq = fresh ? (rnd32(o) & 0x3fffffff) : 0;
    o->seq_ceiling = o->seq + SEQ_BLOCK;
    put32(b, o->seq_ceiling);
    o->port.store(o->port.ctx, key, b, 4);
}

/* ---- links ----------------------------------------------------------------- */

/* X25519 costs ~125 ms on an ESP32 with mbedTLS: links are derived on first use,
 * never in the discovery path. */
static void derive_link(opal_t *o, nbr_t *n)
{
    uint8_t shared[32], salt[64], okm[20];
    static const uint8_t zero[32];
    n->key_ok = false;
    n->key_tried = true;
    if (oc_x25519(shared, o->priv, n->pub) || memcmp(shared, zero, 32) == 0) return;
    bool lo = memcmp(o->pub, n->pub, 32) < 0;
    memcpy(salt, lo ? o->pub : n->pub, 32);
    memcpy(salt + 32, lo ? n->pub : o->pub, 32);
    if (hkdf(okm, sizeof okm, salt, 64, shared, 32, "opal-link-v1")) return;
    memcpy(n->key, okm, 16);
    memcpy(n->lid, okm + 16, 4);
    n->my_dir = lo ? 0 : 1;
    n->key_ok = true;
}

static bool link_ready(opal_t *o, nbr_t *n)
{
    if (!n->key_tried) derive_link(o, n);
    return n->key_ok;
}

static void link_invalidate(nbr_t *n)
{
    n->key_ok = false;
    n->key_tried = false;
}

static nbr_t *find_nbr(opal_t *o, const uint8_t *addr)
{
    for (int i = 0; i < OPAL_MAX_NEIGHBOURS; i++)
        if (o->nbr[i].used && addr_eq(&o->nbr[i].addr, addr)) return &o->nbr[i];
    return NULL;
}

static uint8_t ratio_pct(const nbr_t *n);

static void fill_info(opal_t *o, nbr_t *n, opal_nbr_info_t *i)
{
    uint32_t now = now_ms(o);
    memset(i, 0, sizeof *i);
    i->slot = (int)(n - o->nbr);
    i->addr = n->addr;
    memcpy(i->pub, n->pub, 32);
    i->rssi = n->rssi;
    i->age_ms = now - n->last_heard;
    i->svc_version = n->svc_ver;
    i->away = n->away;
    i->away_channel = n->away_ch;
    i->away_remaining_ms = n->away && !reached(now, n->away_until) ? n->away_until - now : 0;
    i->contact = n->contact;
    i->contact_name = n->contact >= 0 && n->contact < o->ncontacts ? o->contacts[n->contact].name : NULL;
    i->ratio = n->bcnt_init ? ratio_pct(n) : 0;
    i->meshes = n->meshes;
}

static void emit_nbr(opal_t *o, nbr_t *n, opal_nbr_event_t ev)
{
    if (!o->cb.neighbour) return;
    opal_nbr_info_t i;
    fill_info(o, n, &i);
    o->cb.neighbour(o->cb.ctx, &i, ev);
}

/* A neighbour-set change: inconsistent only beyond delta changes per interval. */
static void nbr_change(opal_t *o)
{
    if (++o->tr.changes > o->tr.delta) tr_reset(&o->tr, now_ms(o), rnd32(o));
}

static uint32_t lost_ms(opal_t *o)
{
    return o->cfg.lost_ms ? o->cfg.lost_ms : 10 * o->tr.imax + 1000;
}

/* Replay window: 64 frames behind the highest sequence number seen. */
static bool replay_check(nbr_t *n, uint32_t seq)
{
    if (!n->rx_init || (int32_t)(seq - n->rx_hi) > 0) return true;
    uint32_t d = n->rx_hi - seq;
    return d < 64 && !(n->rx_win & (1ull << d));
}

static void replay_update(nbr_t *n, uint32_t seq)
{
    if (!n->rx_init) {
        n->rx_init = true;
        n->rx_hi = seq;
        n->rx_win = 1;
        return;
    }
    int32_t d = (int32_t)(seq - n->rx_hi);
    if (d > 0) {
        n->rx_win = d >= 64 ? 1 : (n->rx_win << d) | 1;
        n->rx_hi = seq;
    } else {
        n->rx_win |= 1ull << (uint32_t)(-d);
    }
}

/* ---- link reports and meshes ------------------------------------------------ */

static uint8_t ratio_pct(const nbr_t *n)
{
    return (uint8_t)(((uint32_t)n->ratio_q * 100 + 32767) / 65535);
}

/* Beacon counter of a neighbour: each gap is a beacon we missed. EWMA with weight 1/8. */
static void ratio_update(nbr_t *n, uint16_t cnt)
{
    if (!n->bcnt_init) {
        n->bcnt_init = true;
        n->bcnt = cnt;
        n->ratio_q = 65535;
        return;
    }
    uint16_t gap = (uint16_t)(cnt - n->bcnt);
    if (gap == 0) return;
    n->bcnt = cnt;
    if (gap > 1000) return; /* it restarted */
    for (unsigned m = 1; m < gap && m < 64; m++) n->ratio_q -= n->ratio_q >> 3;
    n->ratio_q += (65535 - n->ratio_q) >> 3;
}

static int link_table(opal_t *o, opal_link_t *out, int max)
{
    uint32_t now = now_ms(o);
    int k = 0;
    for (int i = 0; i < OPAL_MAX_NEIGHBOURS && k < max; i++) {
        nbr_t *n = &o->nbr[i];
        if (!n->used) continue;
        out[k].addr = n->addr;
        out[k].rssi = n->rssi;
        out[k].ratio = ratio_pct(n);
        out[k].age_ms = now - n->last_heard;
        k++;
    }
    return k;
}

static size_t links_encode(const opal_link_t *l, int n, uint8_t *p)
{
    p[0] = (uint8_t)n;
    size_t k = 1;
    for (int i = 0; i < n; i++, k += LINK_LEN) {
        uint32_t a = l[i].age_ms / 100;
        if (a > 0xffff) a = 0xffff;
        memcpy(p + k, l[i].addr.b, 6);
        p[k + 6] = (uint8_t)l[i].rssi;
        p[k + 7] = l[i].ratio;
        p[k + 8] = a >> 8;
        p[k + 9] = a & 0xff;
    }
    return k;
}

static int links_decode(const uint8_t *p, size_t len, opal_link_t *out, int max)
{
    if (len < 1) return -1;
    int n = p[0];
    if (n > max || 1 + (size_t)n * LINK_LEN > len) return -1;
    for (int i = 0; i < n; i++) {
        const uint8_t *e = p + 1 + i * LINK_LEN;
        memcpy(out[i].addr.b, e, 6);
        out[i].rssi = (int8_t)e[6];
        out[i].ratio = e[7];
        out[i].age_ms = (uint32_t)(e[8] << 8 | e[9]) * 100;
    }
    return n;
}

static void mesh_proof(const mesh_t *m, const uint8_t pub[32], uint32_t seq, uint8_t out[4])
{
    uint8_t s[4], h[32];
    put32(s, seq);
    uint8_t msg[9 + 32 + 4];
    memcpy(msg, "opal-mesh", 9);
    memcpy(msg + 9, pub, 32);
    memcpy(msg + 41, s, 4);
    oc_hmac_sha256(h, m->key, 16, msg, sizeof msg);
    memcpy(out, h, 4);
}

static int mesh_by_id(opal_t *o, const uint8_t id[4])
{
    for (int i = 0; i < OPAL_MAX_MESHES; i++)
        if (o->mesh[i].used && memcmp(o->mesh[i].id, id, 4) == 0) return i;
    return -1;
}

/* Meshes with at least one proven member in range (not away): bit k-1 = slot k. */
static uint8_t meshes_present(opal_t *o)
{
    uint8_t m = 0;
    for (int i = 0; i < OPAL_MAX_NEIGHBOURS; i++)
        if (o->nbr[i].used && !o->nbr[i].away) m |= o->nbr[i].meshes;
    return m;
}

static bool report_due(opal_t *o)
{
    return o->report_period_ms && reached(now_ms(o), o->next_report) && meshes_present(o);
}

/* ---- transmit ------------------------------------------------------------- */

static void hdr(uint8_t *p, uint8_t type, uint8_t flags, uint8_t prio)
{
    p[0] = MAGIC0;
    p[1] = MAGIC1;
    p[2] = (OPAL_VERSION << 4) | type;
    p[3] = flags;
    p[4] = prio;
}

#define NPTX (sizeof ((opal_t *)0)->ptx / sizeof ((opal_t *)0)->ptx[0])

static int send_frame(opal_t *o, const uint8_t *dst, const uint8_t *f, size_t len, uint8_t kind, uint32_t *tag_out)
{
    /* Every frame handed to the radio is tracked until its tx_done, so that each one gets exactly one
     * confirm. When the table is full, refuse up front: the caller sees OPAL_ERR_RADIO and retries. */
    ptx_t *slot = NULL;
    for (size_t i = 0; i < NPTX && !slot; i++)
        if (!o->ptx[i].used) slot = &o->ptx[i];
    if (!slot) return OPAL_ERR_RADIO;
    uint32_t tag = ++o->next_tag;
    if (o->port.tx(o->port.ctx, dst, f, len, tag) != 0) {
        o->st.tx_fail++;
        return OPAL_ERR_RADIO;
    }
    o->last_tx = now_ms(o);
    o->st.tx_bytes += (uint32_t)len;
    slot->used = true;
    slot->tag = tag;
    slot->kind = kind;
    memcpy(slot->dst.b, dst, 6);
    if (tag_out) *tag_out = tag;
    return OPAL_OK;
}

static uint32_t current_epoch(opal_t *o)
{
    uint64_t t = o->unix_base + (uint32_t)(now_ms(o) - o->ms_base) / 1000;
    return (uint32_t)(t / o->cfg.epoch_s);
}

static void recog_tag(const uint8_t R[32], uint32_t e, const uint8_t pub[32], uint8_t tag[8])
{
    uint8_t m[4 + 32], h[32];
    put32(m, e);
    memcpy(m + 4, pub, 32);
    oc_hmac_sha256(h, R, 32, m, sizeof m);
    memcpy(tag, h, 8);
}

/* away_ch != 0 adds a "leaving to away_ch for away_ms" announcement. */
static int send_beacon(opal_t *o, uint8_t away_ch, uint32_t away_ms, uint32_t *tag)
{
    uint8_t *p = o->buf;
    hdr(p, T_BEACON, o->priv_on ? F_PRIVACY : 0, o->prio);
    size_t n = HDR_LEN;
    memcpy(p + n, o->pub, 32);
    n += 32;
    uint32_t seq = next_seq(o);
    put32(p + n, seq);
    n += 4;
    p[n++] = o->svc_ver >> 8;
    p[n++] = o->svc_ver & 0xff;
    p[n++] = o->cfg.social_channel;
    if (o->priv_on) {
        p[n++] = TLV_EPOCH;
        p[n++] = 4;
        put32(p + n, o->epoch);
        n += 4;
        p[n++] = TLV_RECOG;
        p[n++] = 8;
        recog_tag(o->R, o->epoch, o->pub, p + n);
        n += 8;
    }
    if (away_ch) {
        p[n++] = TLV_AWAY;
        p[n++] = 5;
        p[n++] = away_ch;
        put32(p + n, away_ms);
        n += 4;
    }
    if (OPAL_FEATURE_SEEN_FILTER) {
        p[n++] = TLV_SEEN;
        p[n++] = 16;
        memset(p + n, 0, 16);
        for (int i = 0; i < OPAL_MAX_NEIGHBOURS; i++)
            if (o->nbr[i].used) seen_add(p + n, o->nbr[i].addr.b);
        n += 16;
    }
    p[n++] = TLV_BCNT;
    p[n++] = 2;
    o->bcnt++;
    p[n++] = o->bcnt >> 8;
    p[n++] = o->bcnt & 0xff;
    for (int i = 0; i < OPAL_MAX_MESHES; i++) {
        if (!o->mesh[i].used) continue;
        p[n++] = TLV_MESH;
        p[n++] = 8;
        memcpy(p + n, o->mesh[i].id, 4);
        mesh_proof(&o->mesh[i], o->pub, seq, p + n + 4);
        n += 8;
    }
    if (report_due(o)) {
        /* our link table, encrypted to each mesh that has another member in range */
        opal_link_t l[OPAL_REPORT_BEACON];
        int nl = link_table(o, l, OPAL_REPORT_BEACON);
        uint8_t pt[1 + OPAL_REPORT_BEACON * LINK_LEN];
        size_t pl = links_encode(l, nl, pt);
        uint8_t present = meshes_present(o);
        for (int i = 0; i < OPAL_MAX_MESHES; i++) {
            if (!o->mesh[i].used || !(present & (1u << i))) continue;
            if (n + 2 + 4 + pl + TAG_LEN > OPAL_MAX_FRAME - OPAL_SVC_BUDGET) break;
            uint8_t nonce[13] = {0};
            memcpy(nonce, o->addr.b, 6);
            put32(nonce + 6, seq);
            nonce[10] = 'M';
            p[n++] = TLV_MREP;
            p[n++] = (uint8_t)(4 + pl + TAG_LEN);
            memcpy(p + n, o->mesh[i].id, 4);
            if (oc_ccm_encrypt(o->mesh[i].key, nonce, o->pub, 32, pt, pl, p + n + 4)) {
                n -= 2;
                continue;
            }
            n += 4 + pl + TAG_LEN;
        }
        o->next_report = now_ms(o) + o->report_period_ms;
    }
    for (int i = 0; i < o->nsvcs; i++) {
        p[n++] = TLV_SVC;
        p[n++] = 4 + o->svcs[i].len;
        put32(p + n, o->svcs[i].id);
        n += 4;
        memcpy(p + n, o->svcs[i].data, o->svcs[i].len);
        n += o->svcs[i].len;
    }
    o->reply_pending = false;
    o->st.tx_beacon++;
    return send_frame(o, BCAST, p, n, K_BEACON, tag);
}

/* Plaintext of a DATA frame: [inner type] then, for user data, [protocol identifier, 2] [data]. */
static int send_data(opal_t *o, nbr_t *nb, uint8_t inner, uint16_t proto, const uint8_t *data, size_t len,
                     uint8_t kind, uint32_t *tag)
{
    if (!link_ready(o, nb)) return OPAL_ERR_CRYPTO;
    if (len > OPAL_MAX_PAYLOAD) return OPAL_ERR_ARG;
    uint8_t *f = o->buf;
    hdr(f, T_DATA, 0, o->prio);
    memcpy(f + HDR_LEN, nb->lid, 4);
    uint32_t seq = next_seq(o);
    put32(f + HDR_LEN + 4, seq);
    size_t h = 1;
    o->pt[0] = inner;
    if (inner == IN_USER) {
        o->pt[1] = proto >> 8;
        o->pt[2] = proto & 0xff;
        h = 3;
    }
    if (len) memcpy(o->pt + h, data, len);
    uint8_t nonce[13] = {0};
    put32(nonce, seq);
    nonce[4] = nb->my_dir;
    if (oc_ccm_encrypt(nb->key, nonce, f, DATA_HDR, o->pt, len + h, f + DATA_HDR)) return OPAL_ERR_CRYPTO;
    o->st.tx_data++;
    return send_frame(o, nb->addr.b, f, DATA_HDR + len + h + TAG_LEN, kind, tag);
}

/* ---- identity --------------------------------------------------------------- */

static void rederive_all(opal_t *o)
{
    for (int i = 0; i < OPAL_MAX_NEIGHBOURS; i++)
        if (o->nbr[i].used) link_invalidate(&o->nbr[i]);
}

static int apply_identity(opal_t *o, const uint8_t priv[32])
{
    memcpy(o->priv, priv, 32);
    if (oc_x25519_public(o->pub, o->priv)) return OPAL_ERR_CRYPTO;
    derive_addr(o->pub, &o->addr);
    o->port.set_address(o->port.ctx, o->addr.b);
    o->prio = (uint8_t)rnd32(o);
    rederive_all(o);
    return OPAL_OK;
}

static void privacy_secret_init(opal_t *o)
{
    if (o->priv_init) return;
    uint8_t b[36];
    if (o->port.load(o->port.ctx, "ps", b, 36) == 36 && o->port.load(o->port.ctx, "pr", o->R, 32) == 32) {
        memcpy(o->S, b, 32);
        o->epoch = get32(b + 32);
    } else {
        o->port.random(o->port.ctx, o->S, 32);
        hmac2(o->R, o->S, 32, "recog", 5, NULL, 0); /* R = H(S_0, "recog"), never ratcheted */
        o->epoch = o->time_known ? current_epoch(o) : 0;
        memcpy(b, o->S, 32);
        put32(b + 32, o->epoch);
        o->port.store(o->port.ctx, "ps", b, 36);
        o->port.store(o->port.ctx, "pr", o->R, 32);
    }
    o->priv_init = true;
}

/* Ratchet S forward to epoch e; the old secret is overwritten (forward secrecy). */
static void ratchet_to(opal_t *o, uint32_t e)
{
    if ((int32_t)(e - o->epoch) <= 0) return;
    uint32_t steps = e - o->epoch;
    if (steps > 20000) { /* very long gap: start a fresh chain, keep R */
        o->port.random(o->port.ctx, o->S, 32);
    } else {
        for (uint32_t i = 0; i < steps; i++) hmac2(o->S, o->S, 32, "ratchet", 7, NULL, 0);
    }
    o->epoch = e;
    uint8_t b[36];
    memcpy(b, o->S, 32);
    put32(b + 32, o->epoch);
    o->port.store(o->port.ctx, "ps", b, 36);
}

static int enter_epoch(opal_t *o, bool fresh_seq)
{
    uint8_t k[32];
    hmac2(k, o->S, 32, "key", 3, NULL, 0);
    int r = apply_identity(o, k);
    memset(k, 0, sizeof k);
    if (r) return r;
    seq_restart(o, fresh_seq);
    o->st.rotations++;
    /* every node rotates at the same boundary; a short random silence
     * keeps the order of reappearance from re-linking identities */
    uint32_t now = now_ms(o);
    o->quiet_until = now + rnd_range(o, 0, 1000);
    o->tr.I = 0; /* force a reset */
    tr_reset(&o->tr, now, rnd32(o));
    o->reply_pending = true;
    o->reply_at = o->quiet_until;
    return OPAL_OK;
}

/* ---- channel management ----------------------------------------------------- */

static void notify_channel(opal_t *o, opal_chan_state_t st, uint32_t lease)
{
    if (!o->cb.channel) return;
    nbr_t *p = o->rdv_peer >= 0 ? &o->nbr[o->rdv_peer] : NULL;
    o->cb.channel(o->cb.ctx, st, st == OPAL_CHAN_RENDEZVOUS ? o->rdv_ch : o->cfg.social_channel,
                  p ? &p->addr : NULL, lease);
}

static void do_switch(opal_t *o)
{
    uint32_t now = now_ms(o);
    o->port.set_channel(o->port.ctx, o->rdv_ch);
    o->channel = o->rdv_ch;
    o->rdv_state = RDV_ON;
    o->rdv_end = now + o->rdv_lease;
    o->rdv_seen = false;
    o->rdv_seen_by = now + 1500;
    o->tr.I = 0;
    tr_reset(&o->tr, now, rnd32(o));
    o->reply_pending = true;
    o->reply_at = now + rnd_range(o, 0, 10);
    notify_channel(o, OPAL_CHAN_RENDEZVOUS, o->rdv_lease);
}

static void return_social(opal_t *o)
{
    uint32_t now = now_ms(o);
    o->port.set_channel(o->port.ctx, o->cfg.social_channel);
    o->channel = o->cfg.social_channel;
    o->rdv_state = RDV_IDLE;
    o->switch_after_set = false;
    /* we could not hear the social channel: give everyone a fresh grace period */
    for (int i = 0; i < OPAL_MAX_NEIGHBOURS; i++)
        if (o->nbr[i].used && !o->nbr[i].away) o->nbr[i].last_heard = now;
    o->tr.I = 0;
    tr_reset(&o->tr, now, rnd32(o));
    o->reply_pending = true;
    o->reply_at = now + rnd_range(o, 0, 10);
    notify_channel(o, OPAL_CHAN_SOCIAL, 0);
    o->rdv_peer = -1;
}

static void rdv_abort(opal_t *o)
{
    o->rdv_state = RDV_IDLE;
    o->switch_after_set = false;
    notify_channel(o, OPAL_CHAN_SOCIAL, 0);
    o->rdv_peer = -1;
    /* cancel any away announcement already sent */
    o->reply_pending = true;
    o->reply_at = now_ms(o);
}

static void accept_rdv(opal_t *o, nbr_t *n, uint8_t ch, uint32_t lease)
{
    uint8_t m[5];
    uint32_t tag;
    o->rdv_peer = (int)(n - o->nbr);
    o->rdv_ch = ch;
    o->rdv_lease = lease;
    send_beacon(o, ch, lease, NULL); /* tell the others where we go */
    m[0] = ch;
    put32(m + 1, lease);
    if (send_data(o, n, IN_RDV_ACK, 0, m, 5, K_CTRL, &tag) != OPAL_OK) {
        rdv_abort(o);
        return;
    }
    o->rdv_state = RDV_SWITCHING;
    o->switch_after_tag = tag; /* switch once the peer has acknowledged our ACK */
    o->switch_after_set = true;
    o->switch_is_return = false;
}

/* ---- receive ------------------------------------------------------------------ */

static nbr_t *alloc_nbr(opal_t *o)
{
    nbr_t *oldest = NULL;
    for (int i = 0; i < OPAL_MAX_NEIGHBOURS; i++) {
        nbr_t *n = &o->nbr[i];
        if (!n->used) return n;
        if (i == o->rdv_peer) continue;
        if (!oldest || reached(oldest->last_heard, n->last_heard)) oldest = n;
    }
    if (oldest) emit_nbr(o, oldest, OPAL_NBR_LOST);
    return oldest;
}

static void rx_beacon(opal_t *o, const uint8_t *src, const uint8_t *f, size_t len, int8_t rssi)
{
    if (len < BEACON_FIXED) {
        o->st.rx_bad++;
        return;
    }
    const uint8_t *pub = f + HDR_LEN;
    opal_addr_t a;
    derive_addr(pub, &a);
    if (!addr_eq(&a, src)) { /* an address must be bound to its key */
        o->st.rx_bad++;
        return;
    }
    uint16_t aver = (uint16_t)(f[HDR_LEN + 36] << 8 | f[HDR_LEN + 37]);
    const uint8_t *away = NULL, *recog = NULL, *epoch = NULL, *seen = NULL, *bcnt = NULL;
    const uint8_t *mtlv[OPAL_MAX_MESHES * 2], *rtlv[OPAL_MAX_MESHES];
    uint8_t rlen[OPAL_MAX_MESHES];
    int nm = 0, nr = 0;
    opal_svc_t svcs[OPAL_MAX_SERVICES];
    int nsvc = 0;
    for (size_t i = BEACON_FIXED; i + 2 <= len;) {
        uint8_t t = f[i], l = f[i + 1];
        if (i + 2 + l > len) {
            o->st.rx_bad++;
            return;
        }
        const uint8_t *v = f + i + 2;
        if (t == TLV_AWAY && l == 5) away = v;
        if (t == TLV_RECOG && l == 8) recog = v;
        if (t == TLV_EPOCH && l == 4) epoch = v;
        if (t == TLV_SEEN && l == 16) seen = v;
        if (t == TLV_BCNT && l == 2) bcnt = v;
        if (t == TLV_MESH && l == 8 && nm < OPAL_MAX_MESHES * 2) mtlv[nm++] = v;
        if (t == TLV_MREP && l >= 4 + 1 + TAG_LEN && nr < OPAL_MAX_MESHES) {
            rlen[nr] = l;
            rtlv[nr++] = v;
        }
        if (t == TLV_SVC && l >= 4 && l - 4 <= OPAL_SVC_MAX_LEN && nsvc < OPAL_MAX_SERVICES) {
            svcs[nsvc].id = get32(v);
            svcs[nsvc].len = l - 4;
            memcpy(svcs[nsvc].data, v + 4, l - 4);
            nsvc++;
        }
        i += 2 + l;
    }
    o->st.rx_beacon++;
    uint32_t now = now_ms(o);
    nbr_t *n = find_nbr(o, src);
    bool is_new = false;
    if (n && memcmp(n->pub, pub, 32) != 0) n->used = false; /* cannot happen short of a hash collision */
    if (!n || !n->used) {
        n = alloc_nbr(o);
        if (!n) return;
        memset(n, 0, sizeof *n);
        n->used = true;
        n->addr = a;
        memcpy(n->pub, pub, 32);
        n->contact = -1;
        n->svc_ver = aver;
        link_invalidate(n);
        if (recog && epoch) {
            uint8_t tag[8];
            for (int c = 0; c < o->ncontacts; c++) {
                recog_tag(o->contacts[c].R, get32(epoch), pub, tag);
                if (memcmp(tag, recog, 8) == 0) {
                    n->contact = c;
                    break;
                }
            }
        }
        is_new = true;
    }
    n->prio = f[4];
    n->rssi = rssi;
    n->last_heard = now;
    if (bcnt) ratio_update(n, (uint16_t)(bcnt[0] << 8 | bcnt[1]));
    /* mesh membership: only a holder of the key can produce the proof, bound to this key and frame */
    uint32_t bseq = get32(f + HDR_LEN + 32);
    uint8_t meshes = 0;
    for (int i = 0; i < nm; i++) {
        int m = mesh_by_id(o, mtlv[i]);
        if (m < 0) continue;
        uint8_t pr[4];
        mesh_proof(&o->mesh[m], pub, bseq, pr);
        if (memcmp(pr, mtlv[i] + 4, 4) == 0) meshes |= 1u << m;
    }
    n->meshes = meshes;
    for (int i = 0; i < nr; i++) {
        int m = mesh_by_id(o, rtlv[i]);
        if (m < 0 || !(meshes & (1u << m))) continue;
        uint8_t nonce[13] = {0}, pt[1 + OPAL_REPORT_BEACON * LINK_LEN];
        size_t cl = rlen[i] - 4;
        if (cl - TAG_LEN > sizeof pt) continue;
        memcpy(nonce, src, 6);
        put32(nonce + 6, bseq);
        nonce[10] = 'M';
        if (oc_ccm_decrypt(o->mesh[m].key, nonce, pub, 32, rtlv[i] + 4, cl, pt)) {
            o->st.rx_auth_fail++;
            continue;
        }
        opal_link_t l[OPAL_REPORT_BEACON];
        int k = links_decode(pt, cl - TAG_LEN, l, OPAL_REPORT_BEACON);
        if (k >= 0 && o->cb.links) o->cb.links(o->cb.ctx, &a, m + 1, l, k);
    }
    if (o->rdv_state == RDV_ON && (int)(n - o->nbr) == o->rdv_peer) o->rdv_seen = true;

    /* The sender has not heard us (it is new, rebooted, or missed our frames):
     * answer now rather than wait for our Trickle timer, which its silence
     * about us cannot reset. */
    bool missing_me = OPAL_FEATURE_SEEN_FILTER && seen && !seen_has(seen, o->addr.b);
    if (missing_me && !o->reply_pending) {
        o->reply_pending = true;
        o->reply_at = now + rnd_range(o, 2, 20);
    }

    if (is_new) {
        emit_nbr(o, n, OPAL_NBR_NEW);
        if (o->cb.services) o->cb.services(o->cb.ctx, &n->addr, svcs, nsvc);
        nbr_change(o);
        /* answer a newcomer at once, after a short random delay */
        if (!o->reply_pending) {
            o->reply_pending = true;
            o->reply_at = now + rnd_range(o, 2, 20);
        }
    } else if (aver != n->svc_ver) {
        n->svc_ver = aver;
        n->svc_replay = false;
        emit_nbr(o, n, OPAL_NBR_UPDATED);
        if (o->cb.services) o->cb.services(o->cb.ctx, &n->addr, svcs, nsvc);
        tr_reset(&o->tr, now, rnd32(o)); /* inconsistency */
    } else {
        if (n->svc_replay) { /* unchanged: a replay for the host, not news for Trickle */
            n->svc_replay = false;
            if (o->cb.services) o->cb.services(o->cb.ctx, &n->addr, svcs, nsvc);
        }
        if (!missing_me) o->tr.c++; /* consistent */
    }

    if (away) {
        n->away = true;
        n->away_ch = away[0];
        n->away_until = now + get32(away + 1);
        emit_nbr(o, n, OPAL_NBR_AWAY);
    } else if (n->away) {
        n->away = false;
        emit_nbr(o, n, OPAL_NBR_BACK);
    }
}

static void rx_inner(opal_t *o, nbr_t *n, const uint8_t *pt, size_t len, int8_t rssi)
{
    uint8_t inner = pt[0];
    const uint8_t *d = pt + 1;
    size_t dl = len - 1;
    int idx = (int)(n - o->nbr);
    switch (inner) {
    case IN_USER:
        if (dl < 2) {
            o->st.rx_bad++;
            break;
        }
        if (o->cb.unicast_rx)
            o->cb.unicast_rx(o->cb.ctx, &n->addr, (uint16_t)(d[0] << 8 | d[1]), d + 2, dl - 2, rssi);
        break;
    case IN_RDV_REQ:
        if (dl < 5) break;
        if (o->rdv_state == RDV_PROPOSED && o->rdv_peer == idx) {
            /* both proposed at once: the higher priority byte keeps its proposal */
            bool mine = o->prio != n->prio ? o->prio > n->prio : memcmp(o->addr.b, n->addr.b, 6) > 0;
            if (mine) break;
            o->rdv_state = RDV_IDLE;
        }
        if (!OPAL_FEATURE_RENDEZVOUS || o->rdv_state != RDV_IDLE || d[0] < 1 || d[0] > 13) {
            send_data(o, n, IN_RDV_NAK, 0, NULL, 0, K_CTRL, NULL);
            break;
        }
        accept_rdv(o, n, d[0], get32(d + 1));
        break;
    case IN_RDV_ACK:
        if (o->rdv_state == RDV_PROPOSED && o->rdv_peer == idx && dl >= 5) {
            uint32_t tag;
            o->rdv_state = RDV_SWITCHING;
            send_beacon(o, o->rdv_ch, o->rdv_lease, &tag);
            o->switch_after_tag = tag;
            o->switch_after_set = true;
            o->switch_is_return = false;
        }
        break;
    case IN_RDV_NAK:
        if (o->rdv_state == RDV_PROPOSED && o->rdv_peer == idx) rdv_abort(o);
        break;
    case IN_RDV_END:
        if (o->rdv_state == RDV_ON && o->rdv_peer == idx) return_social(o);
        break;
    case IN_CONTACT:
        if (OPAL_FEATURE_PRIVACY && dl >= 32 + OPAL_NAME_LEN) {
            int c;
            for (c = 0; c < o->ncontacts; c++)
                if (memcmp(o->contacts[c].R, d, 32) == 0) break;
            if (c == o->ncontacts) {
                if (o->ncontacts == OPAL_MAX_CONTACTS) break;
                o->ncontacts++;
            }
            memcpy(o->contacts[c].R, d, 32);
            memcpy(o->contacts[c].name, d + 32, OPAL_NAME_LEN);
            o->contacts[c].name[OPAL_NAME_LEN - 1] = 0;
            store_contacts(o);
            n->contact = c;
            if (o->cb.contact_added) o->cb.contact_added(o->cb.ctx, c, o->contacts[c].name, &n->addr);
        }
        break;
    case IN_NBR_REQ: {
        bool ok = o->report_policy == OPAL_REPORT_ALL ||
                  (o->report_policy == OPAL_REPORT_TRUSTED && (n->contact >= 0 || n->meshes != 0));
        static uint8_t rep[2 + OPAL_REPORT_MAX * LINK_LEN];
        size_t len2 = 2;
        rep[0] = ok ? 0 : 1;
        rep[1] = 0;
        if (ok) {
            opal_link_t l[OPAL_REPORT_MAX];
            int k = link_table(o, l, OPAL_REPORT_MAX);
            len2 = 1 + links_encode(l, k, rep + 1);
        }
        send_data(o, n, IN_NBR_REP, 0, rep, len2, K_CTRL, NULL);
        break;
    }
    case IN_NBR_REP: {
        if (dl < 2 || !o->cb.links) break;
        if (d[0] != 0) {
            o->cb.links(o->cb.ctx, &n->addr, 0, NULL, -1);
            break;
        }
        static opal_link_t l[OPAL_REPORT_MAX];
        int k = links_decode(d + 1, dl - 1, l, OPAL_REPORT_MAX);
        if (k >= 0) o->cb.links(o->cb.ctx, &n->addr, 0, l, k);
        break;
    }
    default: break;
    }
}

static void rx_data(opal_t *o, const uint8_t *src, const uint8_t *f, size_t len, int8_t rssi)
{
    if (len < DATA_HDR + 1 + TAG_LEN) {
        o->st.rx_bad++;
        return;
    }
    nbr_t *n = find_nbr(o, src);
    if (!n || !link_ready(o, n)) { /* no beacon heard yet: no key to decrypt with */
        o->st.rx_unknown++;
        return;
    }
    if (memcmp(f + HDR_LEN, n->lid, 4) != 0) {
        o->st.rx_bad++;
        return;
    }
    uint32_t seq = get32(f + HDR_LEN + 4);
    if (!replay_check(n, seq)) {
        o->st.rx_replay++;
        return;
    }
    uint8_t nonce[13] = {0};
    put32(nonce, seq);
    nonce[4] = n->my_dir ^ 1; /* the sender's direction */
    size_t clen = len - DATA_HDR;
    if (oc_ccm_decrypt(n->key, nonce, f, DATA_HDR, f + DATA_HDR, clen, o->pt)) {
        o->st.rx_auth_fail++;
        return;
    }
    replay_update(n, seq);
    o->st.rx_data++;
    n->last_heard = now_ms(o);
    n->rssi = rssi;
    if (o->rdv_state == RDV_ON && (int)(n - o->nbr) == o->rdv_peer) o->rdv_seen = true;
    rx_inner(o, n, o->pt, clen - TAG_LEN, rssi);
}

static void rx_group(opal_t *o, const uint8_t *src, const uint8_t *f, size_t len, int8_t rssi)
{
    if (len < GROUP_HDR + 2) {
        o->st.rx_bad++;
        return;
    }
    static const uint8_t pub_gid[4] = {0};
    opal_addr_t a;
    memcpy(a.b, src, 6);
    nbr_t *n = find_nbr(o, src);
    if (memcmp(f + HDR_LEN, pub_gid, 4) == 0) {
        o->st.rx_group++;
        const uint8_t *p = f + GROUP_HDR;
        if (o->cb.group_rx)
            o->cb.group_rx(o->cb.ctx, &a, 0, (uint16_t)(p[0] << 8 | p[1]), p + 2, len - GROUP_HDR - 2, rssi);
        return;
    }
    int m = mesh_by_id(o, f + HDR_LEN);
    if (m < 0 || len < GROUP_HDR + 2 + TAG_LEN) return;
    uint32_t seq = get32(f + HDR_LEN + 4);
    if (n && !replay_check(n, seq)) {
        o->st.rx_replay++;
        return;
    }
    uint8_t nonce[13] = {0};
    memcpy(nonce, src, 6);
    put32(nonce + 6, seq);
    nonce[10] = 'G';
    if (oc_ccm_decrypt(o->mesh[m].key, nonce, f, GROUP_HDR, f + GROUP_HDR, len - GROUP_HDR, o->pt)) {
        o->st.rx_auth_fail++;
        return;
    }
    if (n) replay_update(n, seq);
    o->st.rx_group++;
    if (o->cb.group_rx)
        o->cb.group_rx(o->cb.ctx, &a, m + 1, (uint16_t)(o->pt[0] << 8 | o->pt[1]), o->pt + 2,
                       len - GROUP_HDR - TAG_LEN - 2, rssi);
}

void opal_input(opal_t *o, const uint8_t src[6], const uint8_t *f, size_t len, int8_t rssi)
{
    if (!o->started) return;
    if (len < HDR_LEN || f[0] != MAGIC0 || f[1] != MAGIC1) {
        o->st.rx_foreign++;
        return;
    }
    if ((f[2] >> 4) != OPAL_VERSION) {
        o->st.rx_bad++;
        return;
    }
    if (memcmp(src, o->addr.b, 6) == 0) return;
    switch (f[2] & 0x0f) {
    case T_BEACON: rx_beacon(o, src, f, len, rssi); break;
    case T_DATA: rx_data(o, src, f, len, rssi); break;
    case T_GROUP: rx_group(o, src, f, len, rssi); break;
    default: o->st.rx_bad++; break;
    }
}

void opal_tx_done(opal_t *o, uint32_t tag, bool acked)
{
    ptx_t *p = NULL;
    for (size_t i = 0; i < NPTX && !p; i++)
        if (o->ptx[i].used && o->ptx[i].tag == tag) p = &o->ptx[i];
    if (p) {
        p->used = false;
        if (p->kind == K_USER && o->cb.unicast_confirm) o->cb.unicast_confirm(o->cb.ctx, tag, acked);
        if (p->kind == K_USER || p->kind == K_CTRL) {
            nbr_t *n = find_nbr(o, p->dst.b);
            if (acked) {
                            if (n) n->fails = 0;
            } else {
                o->st.tx_fail++;
                /* three unacknowledged unicasts in a row: gone, without waiting for the timeout */
                if (n && ++n->fails >= 3 && (int)(n - o->nbr) != o->rdv_peer) {
                    emit_nbr(o, n, OPAL_NBR_LOST);
                    n->used = false;
                    nbr_change(o);
                }
            }
        }
    }
    if (o->switch_after_set && o->switch_after_tag == tag) {
        o->switch_after_set = false;
        if (o->switch_is_return)
            return_social(o);
        else if (o->rdv_state == RDV_SWITCHING) {
            if (acked)
                do_switch(o);
            else
                rdv_abort(o); /* the peer did not get our ACK: stay */
        }
    }
}

/* ---- timers ----------------------------------------------------------------- */

uint32_t opal_poll(opal_t *o)
{
    if (!o->started) return 1000;
    uint32_t now = now_ms(o);

    if (o->priv_on && o->time_known) {
        uint32_t e = current_epoch(o);
        if ((int32_t)(e - o->epoch) > 0) {
            ratchet_to(o, e);
            enter_epoch(o, true);
        }
    }

    if (o->rdv_state == RDV_PROPOSED && reached(now, o->rdv_deadline)) rdv_abort(o);
    if (o->rdv_state == RDV_ON && (reached(now, o->rdv_end) || (!o->rdv_seen && reached(now, o->rdv_seen_by))))
        return_social(o);

    if (o->rdv_state != RDV_ON) {
        uint32_t lm = lost_ms(o);
        for (int i = 0; i < OPAL_MAX_NEIGHBOURS; i++) {
            nbr_t *n = &o->nbr[i];
            if (!n->used || i == o->rdv_peer) continue;
            uint32_t dl = n->last_heard + lm;
            if (n->away && (int32_t)(n->away_until + lm - dl) > 0) dl = n->away_until + lm;
            if (reached(now, dl)) {
                emit_nbr(o, n, OPAL_NBR_LOST);
                n->used = false;
                nbr_change(o);
            }
        }
    }

    bool quiet = !reached(now, o->quiet_until);
    if (o->reply_pending && reached(now, o->reply_at) && !quiet) send_beacon(o, 0, 0, NULL);
    bool sup;
    if (tr_poll(&o->tr, now, rnd32(o), &sup)) {
        if (!quiet) send_beacon(o, 0, 0, NULL);
    } else if (sup) {
        o->st.suppressed++;
    }
    /* liveness floor: suppression must never silence a node for long enough
     * that its neighbours declare it lost */
    if (!quiet && reached(now, o->last_tx + 2 * o->tr.imax)) send_beacon(o, 0, 0, NULL);
    /* a periodic report is due and another member is in range: send it, whatever Trickle decided */
    if (!quiet && o->rdv_state != RDV_ON && report_due(o)) send_beacon(o, 0, 0, NULL);

    uint32_t next = tr_next(&o->tr);
    if (o->reply_pending && (int32_t)(o->reply_at - next) < 0) next = o->reply_at;
    int32_t d = (int32_t)(next - now);
    if (d < 1) d = 1;
    if (d > 100) d = 100;
    return (uint32_t)d;
}

/* ---- API --------------------------------------------------------------------- */

void opal_default_config(opal_config_t *c)
{
    memset(c, 0, sizeof *c);
    c->social_channel = OPAL_CFG_SOCIAL_CHANNEL;
    c->imin_ms = OPAL_CFG_IMIN_MS;
    c->imax_ms = OPAL_CFG_IMAX_MS;
    c->k = OPAL_CFG_K;
    c->delta = OPAL_CFG_DELTA;
    c->epoch_s = OPAL_CFG_EPOCH_S;
    strcpy(c->name, "opal");
}

opal_t *opal_create(const opal_config_t *cfg, const opal_port_t *port, const opal_callbacks_t *cb)
{
    if (oc_init()) return NULL;
    opal_t *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    o->cfg = *cfg;
    o->report_policy = OPAL_REPORT_TRUSTED;
    o->port = *port;
    if (cb) o->cb = *cb;
    o->rdv_peer = -1;
    o->tr.imin = cfg->imin_ms;
    o->tr.imax = cfg->imax_ms;
    o->tr.k = cfg->k;
    o->tr.delta = cfg->delta;
    return o;
}

void opal_destroy(opal_t *o)
{
    if (o) {
        memset(o, 0, sizeof *o);
        free(o);
    }
}

int opal_start(opal_t *o)
{
    if (o->port.load(o->port.ctx, "sk", o->static_priv, 32) != 32) {
        o->port.random(o->port.ctx, o->static_priv, 32);
        o->port.store(o->port.ctx, "sk", o->static_priv, 32);
    }
    load_contacts(o);
    o->channel = o->cfg.social_channel;
    o->port.set_channel(o->port.ctx, o->channel);
    int r = apply_identity(o, o->static_priv);
    if (r) return r;
    seq_restart(o, false);
    uint32_t now = now_ms(o);
    o->tr.I = o->tr.imin;
    tr_begin(&o->tr, now, rnd32(o));
    o->started = true;
    o->last_tx = now;
    /* a newcomer speaks first */
    o->reply_pending = true;
    o->reply_at = now + rnd_range(o, 0, 10);
    return OPAL_OK;
}

void opal_self(opal_t *o, opal_addr_t *addr, uint8_t pub[32], uint8_t *channel, bool *privacy, uint32_t *epoch)
{
    if (addr) *addr = o->addr;
    if (pub) memcpy(pub, o->pub, 32);
    if (channel) *channel = o->channel;
    if (privacy) *privacy = o->priv_on;
    if (epoch) *epoch = o->epoch;
}

int opal_set_discovery(opal_t *o, uint32_t imin, uint32_t imax, uint8_t k, uint8_t delta)
{
    if (imin < 10 || imax < imin) return OPAL_ERR_ARG;
    o->tr.imin = imin;
    o->tr.imax = imax;
    o->tr.k = k;
    o->tr.delta = delta;
    o->tr.I = imin;
    tr_begin(&o->tr, now_ms(o), rnd32(o));
    return OPAL_OK;
}

int opal_neighbours(opal_t *o, opal_nbr_info_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < OPAL_MAX_NEIGHBOURS && n < max; i++)
        if (o->nbr[i].used) fill_info(o, &o->nbr[i], &out[n++]);
    return n;
}

int opal_neighbour_by_slot(opal_t *o, int slot, opal_addr_t *addr)
{
    if (slot < 0 || slot >= OPAL_MAX_NEIGHBOURS || !o->nbr[slot].used) return OPAL_ERR_UNKNOWN;
    *addr = o->nbr[slot].addr;
    return OPAL_OK;
}

static int usable_nbr(opal_t *o, const opal_addr_t *dst, nbr_t **out)
{
    nbr_t *n = find_nbr(o, dst->b);
    if (!n) return OPAL_ERR_UNKNOWN;
    if (n->away && !(o->rdv_state == RDV_ON && (int)(n - o->nbr) == o->rdv_peer)) return OPAL_ERR_AWAY;
    *out = n;
    return OPAL_OK;
}

int opal_send(opal_t *o, const opal_addr_t *dst, uint16_t proto, const uint8_t *data, size_t len, uint32_t *handle)
{
    nbr_t *n;
    int r = usable_nbr(o, dst, &n);
    if (r) return r;
    return send_data(o, n, IN_USER, proto, data, len, K_USER, handle);
}

static void mesh_id(const uint8_t key[16], uint8_t id[4])
{
    uint8_t m[8 + 16], h[32];
    memcpy(m, "opal-gid", 8);
    memcpy(m + 8, key, 16);
    oc_sha256(h, m, sizeof m);
    memcpy(id, h, 4);
    if (memcmp(id, "\0\0\0\0", 4) == 0) id[0] = 1; /* 0 means public */
}

static int mesh_set(opal_t *o, int i, const uint8_t key[16])
{
    memcpy(o->mesh[i].key, key, 16);
    mesh_id(key, o->mesh[i].id);
    o->mesh[i].used = true;
    for (int k = 0; k < OPAL_MAX_NEIGHBOURS; k++) o->nbr[k].meshes &= ~(1u << i); /* proven again at its next beacon */
    tr_reset(&o->tr, now_ms(o), rnd32(o)); /* tell the neighbourhood soon */
    return i + 1;
}

int opal_mesh_join(opal_t *o, const uint8_t key[16], uint8_t id[4])
{
    if (!key) return OPAL_ERR_ARG;
    uint8_t want[4];
    mesh_id(key, want);
    int i = mesh_by_id(o, want);
    if (i < 0)
        for (i = 0; i < OPAL_MAX_MESHES && o->mesh[i].used; i++) {}
    if (i == OPAL_MAX_MESHES) return OPAL_ERR_NOMEM;
    if (id) memcpy(id, want, 4);
    return mesh_set(o, i, key);
}

int opal_mesh_leave(opal_t *o, int slot)
{
    if (slot < 1 || slot > OPAL_MAX_MESHES || !o->mesh[slot - 1].used) return OPAL_ERR_ARG;
    memset(&o->mesh[slot - 1], 0, sizeof o->mesh[0]);
    for (int k = 0; k < OPAL_MAX_NEIGHBOURS; k++) o->nbr[k].meshes &= ~(1u << (slot - 1));
    return OPAL_OK;
}

int opal_meshes(opal_t *o, opal_mesh_info_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < OPAL_MAX_MESHES && n < max; i++) {
        if (!o->mesh[i].used) continue;
        out[n].slot = i + 1;
        memcpy(out[n].id, o->mesh[i].id, 4);
        out[n].members = 0;
        for (int k = 0; k < OPAL_MAX_NEIGHBOURS; k++)
            if (o->nbr[k].used && (o->nbr[k].meshes & (1u << i))) out[n].members++;
        n++;
    }
    return n;
}

int opal_group_set_key(opal_t *o, const uint8_t key[16])
{
    if (!key) {
        if (o->mesh[0].used) opal_mesh_leave(o, 1);
        return OPAL_OK;
    }
    int r = mesh_set(o, 0, key);
    return r < 0 ? r : OPAL_OK;
}

/* Group frame body: [protocol identifier, 2] [data], in clear for public scope, under CCM otherwise. */
static int group_send(opal_t *o, int slot, uint16_t proto, const uint8_t *data, size_t len)
{
    if (len > OPAL_MAX_PAYLOAD) return OPAL_ERR_ARG;
    if (slot && (slot < 1 || slot > OPAL_MAX_MESHES || !o->mesh[slot - 1].used)) return OPAL_ERR_STATE;
    uint8_t *f = o->buf;
    hdr(f, T_GROUP, 0, o->prio);
    uint32_t seq = next_seq(o);
    put32(f + HDR_LEN + 4, seq);
    size_t n;
    o->pt[0] = proto >> 8;
    o->pt[1] = proto & 0xff;
    if (len) memcpy(o->pt + 2, data, len);
    if (!slot) {
        memset(f + HDR_LEN, 0, 4);
        memcpy(f + GROUP_HDR, o->pt, len + 2);
        n = GROUP_HDR + len + 2;
    } else {
        const mesh_t *m = &o->mesh[slot - 1];
        memcpy(f + HDR_LEN, m->id, 4);
        uint8_t nonce[13] = {0};
        memcpy(nonce, o->addr.b, 6);
        put32(nonce + 6, seq);
        nonce[10] = 'G';
        if (oc_ccm_encrypt(m->key, nonce, f, GROUP_HDR, o->pt, len + 2, f + GROUP_HDR)) return OPAL_ERR_CRYPTO;
        n = GROUP_HDR + len + 2 + TAG_LEN;
    }
    o->st.tx_group++;
    return send_frame(o, BCAST, f, n, K_GROUP, NULL);
}

int opal_group_send(opal_t *o, bool public_scope, uint16_t proto, const uint8_t *data, size_t len)
{
    return group_send(o, public_scope ? 0 : 1, proto, data, len);
}

int opal_mesh_send(opal_t *o, int slot, uint16_t proto, const uint8_t *data, size_t len)
{
    if (slot < 1) return OPAL_ERR_ARG;
    return group_send(o, slot, proto, data, len);
}

int opal_links(opal_t *o, opal_link_t *out, int max)
{
    return link_table(o, out, max);
}

int opal_links_query(opal_t *o, const opal_addr_t *dst)
{
    nbr_t *n;
    int r = usable_nbr(o, dst, &n);
    if (r) return r;
    return send_data(o, n, IN_NBR_REQ, 0, NULL, 0, K_CTRL, NULL);
}

void opal_set_report(opal_t *o, opal_report_policy_t policy, uint32_t period_s)
{
    o->report_policy = (uint8_t)policy;
    o->report_period_ms = period_s * 1000;
    o->next_report = now_ms(o);
}

static void svc_changed(opal_t *o);

int opal_svc_register(opal_t *o, uint32_t id, const uint8_t *data, size_t len)
{
    if (len > OPAL_SVC_MAX_LEN || (len && !data)) return OPAL_ERR_ARG;
    int i;
    size_t used = 0;
    for (i = 0; i < o->nsvcs; i++)
        if (o->svcs[i].id == id) break;
    for (int k = 0; k < o->nsvcs; k++)
        if (k != i) used += 2 + 4 + o->svcs[k].len;
    if (used + 2 + 4 + len > OPAL_SVC_BUDGET) return OPAL_ERR_NOMEM;
    if (i == o->nsvcs) {
        if (o->nsvcs == OPAL_MAX_SERVICES) return OPAL_ERR_NOMEM;
        o->nsvcs++;
    }
    o->svcs[i].id = id;
    o->svcs[i].len = (uint8_t)len;
    if (len) memcpy(o->svcs[i].data, data, len);
    svc_changed(o);
    return OPAL_OK;
}

void opal_svc_replay(opal_t *o)
{
    for (int i = 0; i < OPAL_MAX_NEIGHBOURS; i++)
        if (o->nbr[i].used) o->nbr[i].svc_replay = true;
}

int opal_svc_withdraw(opal_t *o, uint32_t id)
{
    for (int i = 0; i < o->nsvcs; i++)
        if (o->svcs[i].id == id) {
            o->svcs[i] = o->svcs[--o->nsvcs];
            svc_changed(o);
            return OPAL_OK;
        }
    return OPAL_OK;
}

static void svc_changed(opal_t *o)
{
    o->svc_ver++;
    tr_reset(&o->tr, now_ms(o), rnd32(o)); /* our own state changed: an inconsistency */
    o->reply_pending = true;               /* and say it now */
    o->reply_at = now_ms(o);
}

int opal_rendezvous(opal_t *o, const opal_addr_t *peer, uint8_t channel, uint32_t lease_ms)
{
    if (!OPAL_FEATURE_RENDEZVOUS) return OPAL_ERR_DISABLED;
    if (o->rdv_state != RDV_IDLE) return OPAL_ERR_BUSY;
    if (channel < 1 || channel > 13 || channel == o->cfg.social_channel || lease_ms == 0) return OPAL_ERR_ARG;
    nbr_t *n;
    int r = usable_nbr(o, peer, &n);
    if (r) return r;
    uint8_t m[5];
    m[0] = channel;
    put32(m + 1, lease_ms);
    r = send_data(o, n, IN_RDV_REQ, 0, m, 5, K_CTRL, NULL);
    if (r) return r;
    o->rdv_state = RDV_PROPOSED;
    o->rdv_peer = (int)(n - o->nbr);
    o->rdv_ch = channel;
    o->rdv_lease = lease_ms;
    o->rdv_deadline = now_ms(o) + 1000;
    return OPAL_OK;
}

int opal_rendezvous_end(opal_t *o)
{
    if (o->rdv_state != RDV_ON) return OPAL_ERR_STATE;
    uint32_t tag;
    if (send_data(o, &o->nbr[o->rdv_peer], IN_RDV_END, 0, NULL, 0, K_CTRL, &tag) == OPAL_OK) {
        o->switch_after_tag = tag;
        o->switch_after_set = true;
        o->switch_is_return = true;
    } else {
        return_social(o);
    }
    return OPAL_OK;
}

int opal_set_time(opal_t *o, uint64_t unix_s)
{
    o->unix_base = unix_s;
    o->ms_base = now_ms(o);
    o->time_known = true;
    return OPAL_OK;
}

int opal_privacy(opal_t *o, bool on)
{
    if (!OPAL_FEATURE_PRIVACY) return on ? OPAL_ERR_DISABLED : OPAL_OK;
    if (on == o->priv_on) return OPAL_OK;
    if (on) {
        if (!o->time_known) return OPAL_ERR_TIME;
        privacy_secret_init(o);
        ratchet_to(o, current_epoch(o));
        o->priv_on = true;
        return enter_epoch(o, false);
    }
    o->priv_on = false;
    int r = apply_identity(o, o->static_priv);
    if (r) return r;
    seq_restart(o, false);
    uint32_t now = now_ms(o);
    o->tr.I = 0;
    tr_reset(&o->tr, now, rnd32(o));
    o->reply_pending = true;
    o->reply_at = now;
    return OPAL_OK;
}

int opal_set_epoch_length(opal_t *o, uint32_t seconds)
{
    if (!OPAL_FEATURE_PRIVACY) return OPAL_ERR_DISABLED;
    if (seconds < 10) return OPAL_ERR_ARG;
    o->cfg.epoch_s = seconds;
    if (o->priv_on) { /* re-enter under the new numbering */
        privacy_secret_init(o);
        ratchet_to(o, current_epoch(o));
        return enter_epoch(o, true);
    }
    return OPAL_OK;
}

int opal_contact_share(opal_t *o, const opal_addr_t *dst)
{
    if (!OPAL_FEATURE_PRIVACY) return OPAL_ERR_DISABLED;
    nbr_t *n;
    int r = usable_nbr(o, dst, &n);
    if (r) return r;
    privacy_secret_init(o);
    uint8_t m[32 + OPAL_NAME_LEN] = {0};
    memcpy(m, o->R, 32);
    memcpy(m + 32, o->cfg.name, strnlen(o->cfg.name, OPAL_NAME_LEN - 1));
    return send_data(o, n, IN_CONTACT, 0, m, sizeof m, K_CTRL, NULL);
}

int opal_contacts(opal_t *o, char names[][OPAL_NAME_LEN], int max)
{
    int n = o->ncontacts < max ? o->ncontacts : max;
    for (int i = 0; i < n; i++) memcpy(names[i], o->contacts[i].name, OPAL_NAME_LEN);
    return n;
}

unsigned opal_features(void)
{
    return (OPAL_FEATURE_PRIVACY ? OPAL_FEAT_PRIVACY : 0) | (OPAL_FEATURE_RENDEZVOUS ? OPAL_FEAT_RENDEZVOUS : 0) |
           (OPAL_FEATURE_SEEN_FILTER ? OPAL_FEAT_SEEN_FILTER : 0);
}

void opal_get_stats(opal_t *o, opal_stats_t *s)
{
    *s = o->st;
}
