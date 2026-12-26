/*
 * ESP32 port of OPAL (ESP-IDF 6, any chip with Wi-Fi: tested on ESP32-S3 and ESP32-C6).
 *
 * Frames travel as ESP-NOW vendor-specific action frames: the Wi-Fi hardware
 * performs CSMA/CA, sets the NAV and sends/receives the 802.11 ACK. The radio
 * stays on (no power save), on the social channel unless a rendezvous moves it.
 */
#pragma once

#include "esp_err.h"
#include "opal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialises Wi-Fi and ESP-NOW, creates the core and starts its task.
 * nvs_flash_init() must have been called. */
esp_err_t opal_esp_start(const opal_config_t *cfg, const opal_callbacks_t *cb);

/* The core is single-threaded: wrap every call from another task in lock/unlock.
 * Callbacks run in the OPAL task with the lock held. */
opal_t *opal_esp_lock(void);
/* Radio switch for demos and tests: off = no frame sent or received (the node seems out of range). */
void opal_esp_radio(bool on);
bool opal_esp_radio_on(void);
void opal_esp_unlock(void);
/* Free places in the radio transmit queue: a host interface waits for room instead of losing frames. */
int opal_esp_tx_room(void);

/* Transmit power ceiling in dBm (2..20), applied at once. Returns 0 or -1. */
int opal_esp_set_tx_power(int dbm);
/* The ceiling the radio applies, in 0.25 dBm (the driver rounds to the steps it supports). */
int opal_esp_tx_power_q(void);
int opal_esp_channel(void); /* the radio's current channel */

/* Ranging by FTM (opal_esp_range.c; feasibility, docs/ranging.md) */
#define OPAL_ESP_FTM_MAX_ENTRIES 64
typedef struct {
    uint8_t status;       /* wifi_ftm_status_t: 0 success */
    uint32_t rtt_raw_ns;  /* mean round-trip time */
    uint32_t rtt_est_ns;  /* the driver's estimate */
    uint32_t dist_est_cm; /* one way, from rtt_est */
    uint8_t n;            /* per-frame entries */
    int8_t rssi[OPAL_ESP_FTM_MAX_ENTRIES];
    uint32_t rtt_ps[OPAL_ESP_FTM_MAX_ENTRIES];
} opal_esp_ftm_result_t;
/* Opens (on) or closes the hidden SoftAP that answers FTM requests; gives its address. 0 or -1. */
int opal_esp_ftm_respond(bool on, uint8_t ap_mac[6]);
/* One FTM session with a responder (its AP address); channel 0: ours. frames: 0, 16, 24, 32 or 64.
 * 0, -1 setup, -2 refused by the driver, -3 no report in time. */
int opal_esp_ftm_initiate(const uint8_t resp_mac[6], uint8_t channel, uint8_t frames, uint16_t timeout_ms,
                          opal_esp_ftm_result_t *res);
/* PHY rate of every OPAL frame: 0 = 1, 1 = 2 Mb/s DSSS; 2 = 6, 3 = 12, 4 = 24 Mb/s OFDM. 0 or -1. */
int opal_esp_set_rate(int idx); /* index in the rate table (0 .. opal_esp_rate_count()-1), -1: automatic */
void opal_esp_rate_counters(uint32_t att[], uint32_t ok[]); /* per rate, since boot; arrays of rate_count */
void opal_esp_debug(uint32_t out[8]); /* sends, callbacks, rate changes, in flight, queued, then mean us: in esp_now_send, callback to next send, send to callback; resets the counts */
int opal_esp_peer_rate(const uint8_t mac[6]);                /* rate index used for this peer now, -1 unknown */
int opal_esp_rate_count(void);
int opal_esp_rate_kbps(int idx);
int opal_esp_set_window(int n);
void opal_esp_debug_wedge(void); /* test: every send fails with NO_MEM until the recovery restarts Wi-Fi */
void opal_esp_debug_no_retry(bool on); /* test: no retries at a more robust rate */
void opal_esp_debug_hold_rate(bool on); /* test: change a peer's rate only with nothing in flight */
uint32_t opal_esp_debug_held(void);    /* frames held back for that, so far */
uint32_t opal_esp_debug_rc_resets(void); /* rate controller restarts after a fall in signal, so far */
/* The rate controller of one neighbour: current step, then per step the first-attempt success ratio
 * (0..1024), the measured time per frame (us, 0: none) and its age (ms). Returns the step count, 0 if unknown. */
int opal_esp_rc_state(const uint8_t mac[6], int *cur, uint16_t p[], uint32_t dt[], uint32_t age[]);
int opal_esp_rc_ladder(int i); /* rate table index of step i */ /* frames handed to the driver at once, 1..8 */

/* Persistent settings of the application, in the same NVS namespace. */
int opal_esp_load(const char *key, void *buf, size_t len);
int opal_esp_store(const char *key, const void *buf, size_t len);

#ifdef __cplusplus
}
#endif
