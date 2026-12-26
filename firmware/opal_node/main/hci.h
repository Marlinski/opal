#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "opal.h"

/* OPAL HCI, controller side (docs/hci.md). */

#define HCI_MAX_PACKET 1600
/* Data requests (UNITDATA.req, GROUP.req) the host may have in flight on USB: the USB-Serial-JTAG driver
 * drops bytes when its receive buffer is full, so the host waits for credits (FLOW.ind) instead.
 * 8 × 1460 framed bytes fit the 16 KB receive buffer with room for commands. */
#define HCI_DATA_CREDITS 8

void hci_init(void);
void out_lock(void); /* held while a packet, a console line or a log line is written */
void out_unlock(void);

bool hci_attached(void); /* a host sent ATTACH: events go to the HCI, not to the console */
size_t hci_cobs_dec(const uint8_t *in, size_t n, uint8_t *out, size_t cap);
/* Returns the data credits consumed since the last call (FLOW.ind); console task. */
void hci_flow_flush(void);
void hci_input(const uint8_t *packet, size_t n); /* one decoded packet from the host */

/* events, called from the OPAL callbacks */
void hci_unitdata_ind(const opal_addr_t *src, int rssi, uint16_t proto, const uint8_t *d, size_t len);
void hci_group_ind(const opal_addr_t *src, int rssi, int scope, uint16_t proto, const uint8_t *d, size_t len);
void hci_perf_rx(size_t len); /* a PERF test frame arrived: counted, not sent to the host */
extern volatile uint32_t g_perf_ok, g_perf_fail;
extern volatile uint32_t g_usb_rescues;
void hci_boot_ind(int reason); /* at startup: a host must attach and register again */
void hci_links_ind(const opal_addr_t *from, int scope, const opal_link_t *l, int n);
bool hci_confirm(uint32_t handle, bool ok); /* true if the host asked for this confirmation */
void hci_nbr_ind(const opal_nbr_info_t *n, uint8_t ev);
void hci_svc_ind(const opal_addr_t *src, const opal_svc_t *s, int n);
void hci_chan_ind(int st, uint8_t ch, const opal_addr_t *peer, uint32_t lease);
void hci_contact_ind(int idx, const char *name, const opal_addr_t *from);

/* provided by main.c */
const char *hci_node_name(void);
void hci_on_command(void); /* any packet from the host: proves a new firmware's USB link works */
