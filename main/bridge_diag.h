#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Renders a one-line JSON snapshot of the bridge counters into buf.
 * Returns the number of characters written (like snprintf). */
int bridge_diag_json(char *buf, size_t cap);

/* Last octet of the board's own LAN address (persisted in NVS). */
uint8_t bridge_mgmt_host(void);
bool bridge_set_mgmt_host(uint8_t host);

/* Current management address as dotted quad. */
void bridge_mgmt_ip(char *out, size_t cap);

/* Address the board will move to (current address before a lease is seen). */
void bridge_mgmt_target(char *out, size_t cap);
