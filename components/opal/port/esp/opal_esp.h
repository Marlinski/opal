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

/* Persistent settings of the application, in the same NVS namespace. */
int opal_esp_load(const char *key, void *buf, size_t len);
int opal_esp_store(const char *key, const void *buf, size_t len);

#ifdef __cplusplus
}
#endif
