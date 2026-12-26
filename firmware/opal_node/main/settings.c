#include "settings.h"

#include <stdio.h>

#include "nvs.h"
#include "opal.h"
#include "opal_esp.h"
#include "sdkconfig.h"

#ifndef CONFIG_OPAL_EPOCH_S
#define CONFIG_OPAL_EPOCH_S 900
#endif

static const setting_t T[SET_COUNT] = {
    {SET_TX_POWER, 0, "tx_power_dbm", 2, 20, CONFIG_OPAL_TX_POWER_DBM},
    {SET_PHY_RATE, 0, "phy_rate", 0, 26, 0}, /* automatic, per neighbour */
    {SET_SOCIAL_CHANNEL, SET_F_REBOOT, "social_channel", 1, 13, CONFIG_OPAL_SOCIAL_CHANNEL},
    {SET_IMIN_MS, 0, "trickle_imin_ms", 10, 10000, CONFIG_OPAL_IMIN_MS},
    {SET_IMAX_MS, 0, "trickle_imax_ms", 10, 60000, CONFIG_OPAL_IMAX_MS},
    {SET_TRICKLE_K, 0, "trickle_k", 0, 16, CONFIG_OPAL_TRICKLE_K},
    {SET_TRICKLE_DELTA, 0, "trickle_delta", 0, 16, CONFIG_OPAL_TRICKLE_DELTA},
    {SET_EPOCH_S, 0, "privacy_epoch_s", 10, 86400, CONFIG_OPAL_EPOCH_S},
    {SET_NBR_REPORT, 0, "nbr_report", 0, 2, OPAL_REPORT_TRUSTED},
    {SET_LINK_REPORT_S, 0, "link_report_s", 0, 3600, 0},
    {SET_TX_WINDOW, 0, "tx_window", 1, 8, 1}, /* more than 1 locks ESP-NOW up now and then (bench 2026-12-26-l2rate) */
};
static int32_t V[SET_COUNT];

static void key(int id, char k[8]) { snprintf(k, 8, "set%02x", id); }

const setting_t *settings_info(int id) { return id >= 1 && id <= SET_COUNT ? &T[id - 1] : NULL; }

int32_t settings_get(int id) { return settings_info(id) ? V[id - 1] : 0; }

void settings_load(void)
{
    nvs_handle_t h;
    bool open = nvs_open("opal", NVS_READONLY, &h) == ESP_OK;
    for (int i = 0; i < SET_COUNT; i++) {
        int32_t v;
        char k[8];
        key(T[i].id, k);
        V[i] = open && nvs_get_i32(h, k, &v) == ESP_OK && v >= T[i].min && v <= T[i].max ? v : T[i].def;
    }
    if (open) nvs_close(h);
}

static int apply(int id)
{
    opal_t *o;
    int r = 0;
    switch (id) {
    case SET_TX_POWER:
        return opal_esp_set_tx_power(V[id - 1]);
    case SET_PHY_RATE:
        return opal_esp_set_rate(V[id - 1] - 1); /* 0: automatic, per neighbour */
    case SET_TX_WINDOW:
        return opal_esp_set_window(V[id - 1]);
    case SET_IMIN_MS:
    case SET_IMAX_MS:
    case SET_TRICKLE_K:
    case SET_TRICKLE_DELTA:
        o = opal_esp_lock();
        r = opal_set_discovery(o, V[SET_IMIN_MS - 1], V[SET_IMAX_MS - 1], V[SET_TRICKLE_K - 1], V[SET_TRICKLE_DELTA - 1]);
        opal_esp_unlock();
        return r;
    case SET_EPOCH_S:
        o = opal_esp_lock();
        r = opal_set_epoch_length(o, V[id - 1]);
        opal_esp_unlock();
        return r == OPAL_ERR_DISABLED ? 0 : r; /* without the privacy extension it is just stored */
    case SET_NBR_REPORT:
    case SET_LINK_REPORT_S:
        o = opal_esp_lock();
        opal_set_report(o, (opal_report_policy_t)V[SET_NBR_REPORT - 1], (uint32_t)V[SET_LINK_REPORT_S - 1]);
        opal_esp_unlock();
        return 0;
    default:
        return 0; /* after a reboot */
    }
}

static void store(int id)
{
    nvs_handle_t h;
    if (nvs_open("opal", NVS_READWRITE, &h) != ESP_OK) return;
    char k[8];
    key(id, k);
    if (V[id - 1] == T[id - 1].def) nvs_erase_key(h, k);
    else nvs_set_i32(h, k, V[id - 1]);
    nvs_commit(h);
    nvs_close(h);
}

int settings_set(int id, int32_t v)
{
    const setting_t *s = settings_info(id);
    if (!s) return -1;
    if (v < s->min || v > s->max) return -2;
    int32_t old = V[id - 1];
    V[id - 1] = v;
    if (apply(id) != 0) {
        V[id - 1] = old;
        apply(id);
        return -3;
    }
    store(id);
    return 0;
}

int settings_reset(int id)
{
    if (id == 0) {
        for (int i = 1; i <= SET_COUNT; i++) settings_reset(i);
        return 0;
    }
    const setting_t *s = settings_info(id);
    if (!s) return -1;
    return settings_set(id, s->def);
}

void settings_apply_all(void)
{
    for (int i = 1; i <= SET_COUNT; i++) apply(i);
}

void mesh_store(int slot, const uint8_t key[16])
{
    nvs_handle_t h;
    if (slot < 1 || slot > OPAL_MAX_MESHES || nvs_open("opal", NVS_READWRITE, &h) != ESP_OK) return;
    char k[8];
    snprintf(k, sizeof k, "mesh%d", slot);
    if (key) nvs_set_blob(h, k, key, 16);
    else nvs_erase_key(h, k);
    nvs_commit(h);
    nvs_close(h);
}

void mesh_restore(void)
{
    nvs_handle_t h;
    if (nvs_open("opal", NVS_READONLY, &h) != ESP_OK) return;
    for (int slot = 1; slot <= OPAL_MAX_MESHES; slot++) {
        uint8_t key[16];
        size_t n = sizeof key;
        char k[8];
        snprintf(k, sizeof k, "mesh%d", slot);
        if (nvs_get_blob(h, k, key, &n) != ESP_OK || n != 16) continue;
        opal_t *o = opal_esp_lock();
        opal_mesh_join(o, key, NULL);
        opal_esp_unlock();
    }
    nvs_close(h);
}
