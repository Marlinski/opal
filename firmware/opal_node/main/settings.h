/* Runtime settings: tunable over the HCI (CONFIG.GET / CONFIG.SET / CONFIG.RESET), kept in NVS across
 * reboots. Build options (Kconfig) give the defaults; the features (privacy, rendezvous, seen filter)
 * remain build options, since they decide which code is compiled in. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum {
    SET_TX_POWER = 1,  /* dBm, 2..20, live */
    SET_PHY_RATE,      /* 0 = automatic, else 1 + an index in the port's rate table (3 = 6 Mb/s OFDM), live */
    SET_SOCIAL_CHANNEL,/* 1..13, every node must agree, after a reboot */
    SET_IMIN_MS,       /* Trickle, live */
    SET_IMAX_MS,
    SET_TRICKLE_K,
    SET_TRICKLE_DELTA,
    SET_EPOCH_S,       /* privacy epoch, every node must agree, live */
    SET_NBR_REPORT,    /* who gets our link table when they ask: 0 nobody, 1 mesh members and contacts, 2 all */
    SET_LINK_REPORT_S, /* period of link reports in the beacons to our meshes, 0 = off (default) */
    SET_TX_WINDOW,     /* unicast frames handed to the radio driver at once, 1..8, live */
    SET_COUNT = SET_TX_WINDOW
};

#define SET_F_REBOOT 0x01 /* takes effect after a reboot */

typedef struct {
    uint8_t id;
    uint8_t flags;
    const char *name;
    int32_t min, max, def;
} setting_t;

void settings_load(void);                 /* at boot, before the core starts */
const setting_t *settings_info(int id);   /* NULL if unknown */
int32_t settings_get(int id);
/* Stores and applies a value. 0, -1 unknown id, -2 out of range, -3 could not be applied. */
int settings_set(int id, int32_t v);
int settings_reset(int id);               /* id 0: all */
void settings_apply_all(void);            /* after the core has started */

/* Mesh keys, kept across reboots and joined again at boot. */
void mesh_store(int slot, const uint8_t key[16]); /* key NULL: forget */
void mesh_restore(void);                           /* after the core has started */
