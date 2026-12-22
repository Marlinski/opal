/*
 * Build-time configuration of the core.
 *
 * On ESP-IDF the values come from Kconfig (components/opal/Kconfig, `idf.py menuconfig`,
 * or a preset in firmware/opal_node/CMakePresets.json). On the host they come from
 * CMake options (tests/host/CMakeLists.txt) as -D definitions. Anything left
 * undefined gets the default below.
 */
#pragma once

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#ifdef CONFIG_OPAL_SOCIAL_CHANNEL
#define OPAL_CFG_SOCIAL_CHANNEL CONFIG_OPAL_SOCIAL_CHANNEL
#define OPAL_CFG_IMIN_MS CONFIG_OPAL_IMIN_MS
#define OPAL_CFG_IMAX_MS CONFIG_OPAL_IMAX_MS
#define OPAL_CFG_K CONFIG_OPAL_TRICKLE_K
#define OPAL_CFG_DELTA CONFIG_OPAL_TRICKLE_DELTA
#endif
#ifdef CONFIG_OPAL_EPOCH_S
#define OPAL_CFG_EPOCH_S CONFIG_OPAL_EPOCH_S
#endif
#endif

/* Kconfig leaves a disabled bool undefined: map "undefined" to 0 on ESP, to the default elsewhere. */
#ifdef ESP_PLATFORM
#ifdef CONFIG_OPAL_PRIVACY
#define OPAL_FEATURE_PRIVACY 1
#else
#define OPAL_FEATURE_PRIVACY 0
#endif
#ifdef CONFIG_OPAL_RENDEZVOUS
#define OPAL_FEATURE_RENDEZVOUS 1
#else
#define OPAL_FEATURE_RENDEZVOUS 0
#endif
#ifdef CONFIG_OPAL_SEEN_FILTER
#define OPAL_FEATURE_SEEN_FILTER 1
#else
#define OPAL_FEATURE_SEEN_FILTER 0
#endif
#endif

#ifndef OPAL_FEATURE_PRIVACY
#define OPAL_FEATURE_PRIVACY 1 /* rotating identities and contact recognition */
#endif
#ifndef OPAL_FEATURE_RENDEZVOUS
#define OPAL_FEATURE_RENDEZVOUS 1 /* pairwise channel rendezvous (CRS) */
#endif
#ifndef OPAL_FEATURE_SEEN_FILTER
#define OPAL_FEATURE_SEEN_FILTER 1 /* Bloom filter of heard neighbours in beacons */
#endif
#ifndef OPAL_CFG_SOCIAL_CHANNEL
#define OPAL_CFG_SOCIAL_CHANNEL 6
#endif
#ifndef OPAL_CFG_IMIN_MS
#define OPAL_CFG_IMIN_MS 100
#endif
#ifndef OPAL_CFG_IMAX_MS
#define OPAL_CFG_IMAX_MS 1000
#endif
#ifndef OPAL_CFG_K
#define OPAL_CFG_K 2
#endif
#ifndef OPAL_CFG_DELTA
#define OPAL_CFG_DELTA 1
#endif
#ifndef OPAL_CFG_EPOCH_S
#define OPAL_CFG_EPOCH_S 900
#endif
