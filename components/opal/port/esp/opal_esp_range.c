/* Ranging by 802.11mc Fine Timing Measurement (FTM), for the feasibility tests of docs/ranging.md.
 *
 * In ESP-IDF an FTM responder is a SoftAP. A node that agrees to be ranged opens a hidden SoftAP on the
 * social channel (ESP-NOW stays on the station interface and keeps working in AP+STA mode); the initiator
 * already knows the responder's AP address and channel, so there is no scan and no association. */
#include "opal_esp.h"

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "opal-range";

static SemaphoreHandle_t s_done;
static wifi_event_ftm_report_t s_rep;
static wifi_ftm_report_entry_t s_ent[OPAL_ESP_FTM_MAX_ENTRIES];
static uint8_t s_n_ent;
static bool s_handler;

static void on_ftm(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    const wifi_event_ftm_report_t *r = data;
    s_rep = *r;
    s_n_ent = 0;
    if (r->ftm_report_num_entries) {
        uint8_t n = r->ftm_report_num_entries < OPAL_ESP_FTM_MAX_ENTRIES ? r->ftm_report_num_entries
                                                                          : OPAL_ESP_FTM_MAX_ENTRIES;
        if (esp_wifi_ftm_get_report(s_ent, n) == ESP_OK) s_n_ent = n;
    }
    xSemaphoreGive(s_done);
}

static int ensure_handler(void)
{
    if (s_handler) return 0;
    s_done = xSemaphoreCreateBinary();
    if (!s_done) return -1;
    if (esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_FTM_REPORT, on_ftm, NULL) != ESP_OK) return -1;
    s_handler = true;
    return 0;
}

int opal_esp_ftm_respond(bool on, uint8_t ap_mac[6])
{
    if (!on) return esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK ? 0 : -1;
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP+STA: %s", esp_err_to_name(err));
        return -1;
    }
    /* the AP's default on 2.4 GHz is 40 MHz; FTM between the two ends wants the same 20 MHz as ESP-NOW */
    wifi_bandwidths_t bw = {.ghz_2g = WIFI_BW20};
    esp_wifi_set_bandwidths(WIFI_IF_AP, &bw);
    esp_wifi_set_bandwidths(WIFI_IF_STA, &bw);
    wifi_config_t ap = {0};
    memcpy(ap.ap.ssid, "opal-ftm", 8);
    ap.ap.ssid_len = 8;
    ap.ap.ssid_hidden = 1;
    ap.ap.channel = (uint8_t)opal_esp_channel();
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ap.ap.max_connection = 1;
    ap.ap.beacon_interval = 1000; /* TU: the AP only exists for FTM, beacon as little as allowed */
    ap.ap.ftm_responder = true;
    err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP config: %s", esp_err_to_name(err));
        esp_wifi_set_mode(WIFI_MODE_STA);
        return -1;
    }
    if (ap_mac) esp_wifi_get_mac(WIFI_IF_AP, ap_mac);
    return 0;
}

int opal_esp_ftm_initiate(const uint8_t resp_mac[6], uint8_t channel, uint8_t frames, uint16_t timeout_ms,
                          opal_esp_ftm_result_t *res)
{
    if (ensure_handler() != 0) return -1;
    xSemaphoreTake(s_done, 0); /* a stale report */
    wifi_ftm_initiator_cfg_t cfg = {0};
    memcpy(cfg.resp_mac, resp_mac, 6);
    cfg.channel = channel ? channel : (uint8_t)opal_esp_channel();
    cfg.frm_count = frames;
    cfg.burst_period = 2; /* 200 ms between bursts, when there are several */
    esp_err_t err = esp_wifi_ftm_initiate_session(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "FTM session: %s", esp_err_to_name(err));
        return -2;
    }
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        esp_wifi_ftm_end_session();
        return -3;
    }
    res->status = (uint8_t)s_rep.status;
    res->rtt_raw_ns = s_rep.rtt_raw;
    res->rtt_est_ns = s_rep.rtt_est;
    res->dist_est_cm = s_rep.dist_est;
    res->n = s_n_ent;
    for (int i = 0; i < s_n_ent; i++) {
        res->rssi[i] = s_ent[i].rssi;
        res->rtt_ps[i] = s_ent[i].rtt;
    }
    return 0;
}
