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
/* PHY rate of every OPAL frame: 0 = 1, 1 = 2 Mb/s DSSS; 2 = 6, 3 = 12, 4 = 24 Mb/s OFDM. 0 or -1. */
int opal_esp_set_rate(int idx); /* index in the rate table (0 .. opal_esp_rate_count()-1), -1: automatic */
void opal_esp_rate_counters(uint32_t att[], uint32_t ok[]); /* per rate, since boot; arrays of rate_count */
void opal_esp_debug(uint32_t out[8]); /* sends, callbacks, rate changes, in flight, queued, then mean us: in esp_now_send, callback to next send, send to callback; resets the counts */
int opal_esp_peer_rate(const uint8_t mac[6]);                /* rate index used for this peer now, -1 unknown */
int opal_esp_rate_count(void);
int opal_esp_rate_kbps(int idx);
int opal_esp_set_window(int n);
void opal_esp_debug_wedge(void); /* test: every send fails with NO_MEM until the recovery restarts Wi-Fi */ /* frames handed to the driver at once, 1..8 */

/* Persistent settings of the application, in the same NVS namespace. */
int opal_esp_load(const char *key, void *buf, size_t len);
int opal_esp_store(const char *key, const void *buf, size_t len);

#ifdef __cplusplus
}
#endif
