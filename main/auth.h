#pragma once

#include <stdbool.h>

#include "esp_http_server.h"

/*
 * HTTP Basic authentication for the web server.
 *
 * The password lives in NVS ("bridge"/"web_pass") and falls back to the
 * Kconfig default on a fresh device.  Basic auth is not encryption: the
 * credentials are base64 over plain HTTP, which is the same exposure as the
 * Wi-Fi form.  It keeps casual users off the OTA endpoint; it is not a
 * substitute for HTTPS.
 */
void auth_load(void);

/* Returns true when the request carries valid credentials (or auth is off). */
bool auth_check(httpd_req_t *req);

/* Sends 401 + WWW-Authenticate. */
void auth_require(httpd_req_t *req);

/* Persists new credentials.  Empty user keeps the current one. */
bool auth_set(const char *user, const char *pass);
