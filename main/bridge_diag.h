#pragma once

#include <stddef.h>

/* Renders a one-line JSON snapshot of the bridge counters into buf.
 * Returns the number of characters written (like snprintf). */
int bridge_diag_json(char *buf, size_t cap);
