/*
 * OPAL platform port.
 *
 * The protocol core is plain C with no dependency on a particular chip or OS.
 * Everything it needs from the platform goes through this table, so the same
 * core runs on an ESP32 (port/esp) and in the host simulator (tests/host).
 *
 * Rules:
 *  - The core is not thread-safe: the caller serialises every call into it.
 *  - tx() is asynchronous. For every call that returns 0, the platform must
 *    later call opal_tx_done() with the same tag, from outside the core
 *    (never from within a port function).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct opal_port {
    void *ctx;

    /* Monotonic milliseconds. May wrap; the core compares with wrap-safe arithmetic. */
    uint32_t (*now_ms)(void *ctx);

    /* Cryptographically secure random bytes. */
    void (*random)(void *ctx, void *buf, size_t len);

    /* Queue one frame for transmission with CSMA/CA. dst ff:ff:ff:ff:ff:ff is broadcast.
     * Unicast frames are acknowledged by the receiver's hardware; opal_tx_done()
     * reports whether the ACK came back. Returns 0 if queued. */
    int (*tx)(void *ctx, const uint8_t dst[6], const uint8_t *frame, size_t len, uint32_t tag);

    /* Retune the radio. */
    int (*set_channel)(void *ctx, uint8_t channel);

    /* Set the radio's own MAC address (frames to it are received and acknowledged). */
    int (*set_address)(void *ctx, const uint8_t addr[6]);

    /* Small persistent key-value store. load() returns the number of bytes read, or <0 if absent. */
    int (*load)(void *ctx, const char *key, void *buf, size_t len);
    int (*store)(void *ctx, const char *key, const void *buf, size_t len);
} opal_port_t;

#ifdef __cplusplus
}
#endif
