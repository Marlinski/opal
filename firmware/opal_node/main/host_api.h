#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "opal.h"

bool api_active(void);
int api_cmd(int argc, char **argv); /* console command `j` */
const char *api_name(void);         /* the node's contact name, from main.c */

/* Always called, in either mode: keep the attribute cache current. */
void api_note_attr(const opal_addr_t *src, const opal_attr_t *at);
void api_note_nbr(const opal_nbr_info_t *n, int ev);

void api_ev_nbr(const opal_nbr_info_t *n, int ev);
void api_ev_rx(const opal_addr_t *src, const uint8_t *d, size_t len, int rssi);
void api_ev_ack(uint32_t h, bool ok);
void api_ev_group(const opal_addr_t *src, bool pub, const uint8_t *d, size_t len, int rssi);
void api_ev_attr(const opal_addr_t *src, const opal_attr_t *at);
void api_ev_chan(int st, uint8_t ch, const opal_addr_t *peer, uint32_t lease);
void api_ev_contact(int idx, const char *name, const opal_addr_t *from);
