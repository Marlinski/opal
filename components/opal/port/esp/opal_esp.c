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
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "opal";

typedef enum { EV_RX, EV_TXDONE } ev_type_t;

typedef struct {
    ev_type_t type;
    uint8_t src[6];
    int8_t rssi;
    bool ok;
    bool pooled; /* a confirm from the static pool, not malloc'd */
    uint16_t len;
    uint32_t tag;
    uint8_t data[];
} ev_t;

#define TXQ 24
#define MAX_PEERS 16 /* unicast peers kept registered with ESP-NOW (limit 20 incl. broadcast) */

typedef struct {
    uint8_t dst[6];
    uint16_t len;
    uint32_t tag;
    uint8_t *data;
} txi_t;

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
    bool busy;
    volatile uint32_t inflight_tag;
    uint8_t peers[MAX_PEERS][6];
    uint32_t peer_use[MAX_PEERS];
    int npeers;
    uint32_t use_clock;
} s;

static const uint8_t BCAST[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

/* A lost confirm would leave the radio marked busy forever, so confirms never depend on malloc or
 * on queue space: they come from a static pool (one frame is on air at a time, plus the one lost
 * at a re-init), and received frames never take the last QRESERVE slots of the queue. */
#define QLEN 48
#define QRESERVE 4
static ev_t txdone_pool[QRESERVE];
static unsigned txdone_next;

static void post_txdone(uint32_t tag, bool ok)
{
    ev_t *e = &txdone_pool[txdone_next++ % QRESERVE];
    e->type = EV_TXDONE;
    e->pooled = true;
    e->tag = tag;
    e->ok = ok;
    xQueueSend(s.q, &e, pdMS_TO_TICKS(10));
}

/* Demo and test switch: with the radio "off" the node neither sends nor hears anything, as if it had
 * left range. The Wi-Fi driver keeps running, so switching back on is instant. */
static volatile bool s_radio_off;

static void recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    if (s_radio_off) return;
    if (len <= 0 || len > OPAL_MAX_FRAME) return;
    if (uxQueueSpacesAvailable(s.q) <= QRESERVE) return; /* keep room for confirms */
    ev_t *e = malloc(sizeof *e + len);
    if (!e) return;
    e->type = EV_RX;
    e->pooled = false;
    memcpy(e->src, info->src_addr, 6);
    e->rssi = info->rx_ctrl ? info->rx_ctrl->rssi : 0;
    e->len = (uint16_t)len;
    memcpy(e->data, data, len);
    if (xQueueSend(s.q, &e, 0) != pdTRUE) free(e);
}

static void send_cb(const esp_now_send_info_t *info, esp_now_send_status_t status)
{
    (void)info;
    post_txdone(s.inflight_tag, status == ESP_NOW_SEND_SUCCESS);
}

static const struct {
    wifi_phy_mode_t mode;
    wifi_phy_rate_t rate;
} RATES[] = {
    {WIFI_PHY_MODE_11B, WIFI_PHY_RATE_1M_L}, {WIFI_PHY_MODE_11B, WIFI_PHY_RATE_2M_L}, {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_6M},
    {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_12M},  {WIFI_PHY_MODE_11G, WIFI_PHY_RATE_24M},
};
#if CONFIG_OPAL_PHY_RATE_1M
#define DEF_RATE 0
#elif CONFIG_OPAL_PHY_RATE_2M
#define DEF_RATE 1
#elif CONFIG_OPAL_PHY_RATE_12M
#define DEF_RATE 3
#elif CONFIG_OPAL_PHY_RATE_24M
#define DEF_RATE 4
#else
#define DEF_RATE 2
#endif
static int s_rate = DEF_RATE;

static void set_rate(const uint8_t *mac)
{
    esp_now_rate_config_t rc = {.phymode = RATES[s_rate].mode, .rate = RATES[s_rate].rate};
    esp_err_t err = esp_now_set_peer_rate_config(mac, &rc);
    if (err != ESP_OK) ESP_LOGW(TAG, "rate config: %s", esp_err_to_name(err));
}

int opal_esp_set_rate(int idx)
{
    if (idx < 0 || idx >= (int)(sizeof RATES / sizeof RATES[0])) return -1;
    s_rate = idx;
    if (!s.wifi_up) return 0;
    esp_now_peer_info_t p;
    for (bool first = true; esp_now_fetch_peer(first, &p) == ESP_OK; first = false) set_rate(p.peer_addr);
    set_rate(BCAST);
    return 0;
}

static void add_peer(const uint8_t *mac)
{
    esp_now_peer_info_t p = {0};
    memcpy(p.peer_addr, mac, 6);
    p.channel = 0; /* the current channel */
    p.ifidx = WIFI_IF_STA;
    p.encrypt = false; /* OPAL encrypts end to end itself */
    if (esp_now_add_peer(&p) == ESP_OK) set_rate(mac);
}

static void ensure_peer(const uint8_t *mac)
{
    s.use_clock++;
    for (int i = 0; i < s.npeers; i++)
        if (memcmp(s.peers[i], mac, 6) == 0) {
            s.peer_use[i] = s.use_clock;
            return;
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
    add_peer(mac);
}

static void send_next(void)
{
    if (s.busy || s.count == 0) return;
    txi_t it = s.txq[s.head];
    s.head = (s.head + 1) % TXQ;
    s.count--;
    if (memcmp(it.dst, BCAST, 6) != 0) ensure_peer(it.dst);
    s.busy = true;
    s.inflight_tag = it.tag;
    if (s_radio_off) { /* dropped on the floor, like a frame nobody hears */
        free(it.data);
        post_txdone(it.tag, false);
        return;
    }
    esp_err_t err = esp_now_send(it.dst, it.data, it.len);
    free(it.data);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "esp_now_send: %s", esp_err_to_name(err));
        post_txdone(it.tag, false);
    }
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
    s.wifi_up = true;
    if (s.busy) post_txdone(s.inflight_tag, false); /* lost with the old ESP-NOW instance */
    return 0;
}

int opal_esp_set_tx_power(int dbm)
{
    if (dbm < 2 || dbm > 20) return -1;
    s.tx_dbm = (int8_t)dbm;
    if (s.wifi_up && esp_wifi_set_max_tx_power(s.tx_dbm * 4) != ESP_OK) return -1;
    return 0;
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
        opal_input(s.o, e->src, e->data, e->len, e->rssi);
    } else {
        if (s.busy && e->tag == s.inflight_tag) s.busy = false;
        opal_tx_done(s.o, e->tag, e->ok);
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
        if (xQueueReceive(s.q, &e, ticks ? ticks : 1) == pdTRUE) {
            xSemaphoreTakeRecursive(s.mtx, portMAX_DELAY);
            do {
                handle(e);
                if (!e->pooled) free(e);
            } while (xQueueReceive(s.q, &e, 0) == pdTRUE);
            xSemaphoreGiveRecursive(s.mtx);
        }
        xSemaphoreTakeRecursive(s.mtx, portMAX_DELAY);
        wait = opal_poll(s.o);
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
    xTaskCreate(task, "opal", 6144, NULL, 6, NULL);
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
