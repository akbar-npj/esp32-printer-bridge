#include "auth.h"

#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "bridge_auth";

#define AUTH_NVS_NS   "bridge"
#define AUTH_NVS_USER "web_user"
#define AUTH_NVS_PASS "web_pass"

#ifdef CONFIG_EXAMPLE_WEB_USER
#define AUTH_USER_DEFAULT CONFIG_EXAMPLE_WEB_USER
#else
#define AUTH_USER_DEFAULT "admin"
#endif
#ifdef CONFIG_EXAMPLE_WEB_PASSWORD
#define AUTH_PASS_DEFAULT CONFIG_EXAMPLE_WEB_PASSWORD
#else
#define AUTH_PASS_DEFAULT "printbridge"
#endif

static char s_user[32] = AUTH_USER_DEFAULT;
static char s_pass[64] = AUTH_PASS_DEFAULT;

void auth_load(void)
{
    nvs_handle_t h;

    if (nvs_open(AUTH_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }

    size_t len = sizeof(s_user);
    if (nvs_get_str(h, AUTH_NVS_USER, s_user, &len) != ESP_OK || s_user[0] == '\0') {
        snprintf(s_user, sizeof(s_user), "%s", AUTH_USER_DEFAULT);
    }
    len = sizeof(s_pass);
    if (nvs_get_str(h, AUTH_NVS_PASS, s_pass, &len) != ESP_OK || s_pass[0] == '\0') {
        snprintf(s_pass, sizeof(s_pass), "%s", AUTH_PASS_DEFAULT);
    }
    nvs_close(h);

    ESP_LOGI(TAG, "Web login: user \"%s\"", s_user);
}

bool auth_set(const char *user, const char *pass)
{
    if (pass == NULL || strlen(pass) < 8 || strlen(pass) >= sizeof(s_pass)) {
        return false;
    }
    if (user != NULL && user[0] != '\0' && strlen(user) < sizeof(s_user)) {
        snprintf(s_user, sizeof(s_user), "%s", user);
    }
    snprintf(s_pass, sizeof(s_pass), "%s", pass);

    nvs_handle_t h;
    if (nvs_open(AUTH_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, AUTH_NVS_USER, s_user);
        nvs_set_str(h, AUTH_NVS_PASS, s_pass);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Web credentials updated");
    return true;
}

static int b64_value(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static bool b64_decode(const char *in, char *out, size_t cap)
{
    size_t j = 0;
    int val = 0, bits = 0;

    for (const char *p = in; *p != '\0' && *p != '='; p++) {
        int d = b64_value(*p);
        if (d < 0) {
            return false;
        }
        val = ((val << 6) | d) & 0xFFF;   /* keep only the pending bits */
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (j + 1 >= cap) {
                return false;
            }
            out[j++] = (char) ((val >> bits) & 0xFF);
        }
    }
    out[j] = '\0';
    return true;
}

bool auth_check(httpd_req_t *req)
{
#if CONFIG_EXAMPLE_WEB_AUTH
    char header[160];
    char decoded[128];
    char expected[128];

    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) != ESP_OK) {
        return false;
    }
    if (strncmp(header, "Basic ", 6) != 0) {
        return false;
    }
    if (!b64_decode(header + 6, decoded, sizeof(decoded))) {
        return false;
    }
    snprintf(expected, sizeof(expected), "%s:%s", s_user, s_pass);
    return strcmp(decoded, expected) == 0;
#else
    (void) req;
    return true;
#endif
}

void auth_require(httpd_req_t *req)
{
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"Printer Bridge\"");
    /* Do not reuse a socket whose request body we did not consume. */
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, NULL, 0);
}
