/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "sdkconfig.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "dns_server.h"
#include "bridge_diag.h"

static const char *TAG = "NCM_configuration";
static httpd_handle_t s_web_server = NULL;
static EventGroupHandle_t *s_flags = NULL;
static int s_success_bit;

bool is_provisioned(void)
{
    wifi_config_t wifi_cfg;
    if (esp_wifi_get_config(WIFI_IF_STA, &wifi_cfg) != ESP_OK) {
        return false;
    }

    if (strlen((const char *) wifi_cfg.sta.ssid)) {
        return true;
    }

    return false;
}

/* Percent-decode a URL query value in place into dst. */
static void url_decode(const char *src, char *dst, size_t dst_len)
{
    size_t i = 0, j = 0;
    while (src[i] != '\0' && j + 1 < dst_len) {
        if (src[i] == '%' && isxdigit((unsigned char) src[i + 1]) &&
                isxdigit((unsigned char) src[i + 2])) {
            char hex[3] = { src[i + 1], src[i + 2], '\0' };
            dst[j++] = (char) strtol(hex, NULL, 16);
            i += 3;
        } else if (src[i] == '+') {
            dst[j++] = ' ';
            i++;
        } else {
            dst[j++] = src[i++];
        }
    }
    dst[j] = '\0';
}

static esp_err_t http_get_handler(httpd_req_t *req)
{
    const char page[] = "<h3>WARNING: Configuring Wi-Fi credentials on this page is not secure</h3>\n"
                        "<form action=\"/\" method=\"get\"><br><br>\n"
                        "SSID:  <input type=\"text\" id=\"ssid\" name=\"ssid\"><br><br>\n"
                        "Password:  <input type=\"text\" id=\"password\" name=\"password\"><br><br>\n"
                        "  <input type=\"submit\" value=\"Connect\">"
                        "</form>"
                        "<p><a href=\"/scan\">Scan for networks</a></p>"
                        "<p><a href=\"/ota\">Update firmware</a></p>"
                        "<p><a href=\"/diag\">Bridge diagnostics</a></p>";
    char  *buf = NULL;
    size_t buf_len;
    buf_len = httpd_req_get_url_query_len(req) + 1;
    if (buf_len > 1) {
        buf = malloc(buf_len);
        if (httpd_req_get_url_query_str(req, buf, buf_len) == ESP_OK) {
            ESP_LOGI(TAG, "Received configuration request");
            char param[128];
            char value[128];
            wifi_config_t wifi_cfg = {};

            if (httpd_query_key_value(buf, "ssid", param, sizeof(param)) == ESP_OK) {
                url_decode(param, value, sizeof(value));
                ESP_LOGI(TAG, "ssid=%s", value);
                strncpy((char *)wifi_cfg.sta.ssid, value, sizeof(wifi_cfg.sta.ssid));
            }
            if (httpd_query_key_value(buf, "password", param, sizeof(param)) == ESP_OK) {
                url_decode(param, value, sizeof(value));
                ESP_LOGI(TAG, "password length %d", (int) strlen(value));
                strncpy((char *)wifi_cfg.sta.password, value, sizeof(wifi_cfg.sta.password));
            }

            if (strlen((char *)wifi_cfg.sta.ssid) > 0 && strlen((char *)wifi_cfg.sta.password)) {
                httpd_resp_set_type(req, "text/html");
                esp_wifi_set_mode(WIFI_MODE_STA);
                if (esp_wifi_set_storage(WIFI_STORAGE_FLASH) == ESP_OK &&
                        esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg) == ESP_OK) {
                    const char wifi_configured[] = "<h1>Connecting...</h1>";
                    ESP_LOGI(TAG, "WiFi settings accepted!");
                    httpd_resp_send(req, wifi_configured, strlen(wifi_configured));
                } else {
                    const char wifi_config_failed[] = "<h1>Failed to configure WiFi settings</h1>";
                    ESP_LOGE(TAG, "Failed to set WiFi config to flash");
                    httpd_resp_send(req, wifi_config_failed, strlen(wifi_config_failed));
                }

                free(buf);
                if (s_flags) {
                    xEventGroupSetBits(*s_flags, s_success_bit);
                }
                return ESP_OK;
            }
        }
        free(buf);
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, page, sizeof(page));

    return ESP_OK;
}

static void html_escape(const char *in, char *out, size_t out_len)
{
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0' && j + 7 < out_len; i++) {
        switch (in[i]) {
        case '<':  memcpy(out + j, "&lt;", 4);   j += 4; break;
        case '>':  memcpy(out + j, "&gt;", 4);   j += 4; break;
        case '&':  memcpy(out + j, "&amp;", 5);  j += 5; break;
        case '"':  memcpy(out + j, "&quot;", 6); j += 6; break;
        case '\'': memcpy(out + j, "&#39;", 5);  j += 5; break;
        default:   out[j++] = in[i]; break;
        }
    }
    out[j] = '\0';
}

static esp_err_t scan_get_handler(httpd_req_t *req)
{
    wifi_scan_config_t scan_cfg = { .show_hidden = false };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true /* block */);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
    }

    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    if (count > 32) {
        count = 32;
    }
    wifi_ap_record_t *recs = calloc(count ? count : 1, sizeof(wifi_ap_record_t));
    if (recs == NULL) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    if (count) {
        esp_wifi_scan_get_ap_records(&count, recs);
    }

    size_t cap = 1024 + (size_t)count * 320;
    char *html = malloc(cap);
    if (html == NULL) {
        free(recs);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    size_t n = snprintf(html, cap,
                        "<h3>Select your Wi-Fi network</h3>"
                        "<form action=\"/\" method=\"get\">");
    for (int i = 0; i < count; i++) {
        char ssid[160];
        html_escape((const char *) recs[i].ssid, ssid, sizeof(ssid));
        if (n >= cap) {
            break;
        }
        n += snprintf(html + n, cap - n,
                      "<div><label><input type=\"radio\" name=\"ssid\" value=\"%s\"> "
                      "%s (%d dBm)%s</label></div>",
                      ssid, ssid, recs[i].rssi,
                      recs[i].authmode == WIFI_AUTH_OPEN ? " open" : "");
    }
    if (n < cap) {
        n += snprintf(html + n, cap - n,
                      "<br>Password: <input type=\"text\" name=\"password\"><br><br>"
                      "<input type=\"submit\" value=\"Connect\">"
                      "</form>"
                      "<p><a href=\"/\">Back</a></p>");
    }
    if (n >= cap) {
        n = cap - 1;
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, html, n);
    free(html);
    free(recs);
    return ESP_OK;
}

static const httpd_uri_t root = {
    .uri = "/",
    .method = HTTP_GET,
    .handler = http_get_handler,
};

static const httpd_uri_t scan = {
    .uri = "/scan",
    .method = HTTP_GET,
    .handler = scan_get_handler,
};

static esp_err_t diag_get_handler(httpd_req_t *req)
{
    char buf[1024];
    int n = bridge_diag_json(buf, sizeof(buf));
    if (n < 0) {
        n = 0;
    }
    if ((size_t) n >= sizeof(buf)) {
        n = sizeof(buf) - 1;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static const httpd_uri_t diag = {
    .uri = "/diag",
    .method = HTTP_GET,
    .handler = diag_get_handler,
};

static const char ota_page[] =
    "<h3>Firmware update</h3>"
    "<p>Select a .bin built for this board.</p>"
    "<input type=\"file\" id=\"f\"><br><br>"
    "<button onclick=\"up()\">Upload</button>"
    "<pre id=\"s\"></pre>"
    "<script>"
    "function up(){var f=document.getElementById('f').files[0];"
    "if(!f){return;}var s=document.getElementById('s');"
    "s.textContent='Uploading '+f.size+' bytes...';"
    "fetch('/ota',{method:'POST',body:f}).then(function(r){return r.text();})"
    ".then(function(t){s.textContent=t;})"
    ".catch(function(e){s.textContent='Failed: '+e;});}"
    "</script>"
    "<p><a href=\"/\">Back</a></p>";

static esp_err_t ota_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, ota_page, sizeof(ota_page) - 1);
    return ESP_OK;
}

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    const esp_partition_t *update = esp_ota_get_next_update_partition(NULL);
    if (update == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition");
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "OTA: writing %d bytes to partition %s", req->content_len, update->label);

    esp_ota_handle_t ota = 0;
    if (esp_ota_begin(update, OTA_SIZE_UNKNOWN, &ota) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin failed");
        return ESP_FAIL;
    }

    char buf[1024];
    int remaining = req->content_len;
    while (remaining > 0) {
        int to_read = remaining < (int) sizeof(buf) ? remaining : (int) sizeof(buf);
        int r = httpd_req_recv(req, buf, to_read);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0 || esp_ota_write(ota, buf, r) != ESP_OK) {
            esp_ota_abort(ota);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write failed");
            return ESP_FAIL;
        }
        remaining -= r;
    }

    if (esp_ota_end(ota) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "image invalid");
        return ESP_FAIL;
    }
    if (esp_ota_set_boot_partition(update) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "set boot partition failed");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "OTA complete, rebooting");
    httpd_resp_sendstr(req, "Update OK, rebooting...");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

static const httpd_uri_t ota_get = {
    .uri = "/ota",
    .method = HTTP_GET,
    .handler = ota_get_handler,
};

static const httpd_uri_t ota_post = {
    .uri = "/ota",
    .method = HTTP_POST,
    .handler = ota_post_handler,
};

static void start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;
    config.stack_size = 8192;   /* OTA handler streams into a stack buffer */

    // Start the httpd server
    ESP_LOGI(TAG, "Starting server on port: '%d'", config.server_port);
    if (httpd_start(&s_web_server, &config) == ESP_OK) {
        // Set URI handlers
        ESP_LOGI(TAG, "Registering URI handlers");
        httpd_register_uri_handler(s_web_server, &root);
        httpd_register_uri_handler(s_web_server, &scan);
        httpd_register_uri_handler(s_web_server, &diag);
        httpd_register_uri_handler(s_web_server, &ota_get);
        httpd_register_uri_handler(s_web_server, &ota_post);
    }
}

esp_err_t start_provisioning(EventGroupHandle_t *flags, int success_bit, int fail_bit)
{
    start_webserver();
#if CONFIG_EXAMPLE_PROVISION_WIFI_AP
    // Answer "wifi.settings" with the address of the setup AP
    dns_server_config_t config = DNS_SERVER_CONFIG_SINGLE("wifi.settings" /* name */, "WIFI_AP_DEF" /* netif ID */);
#else
    // Start the DNS server that will reply to "wifi.settings" with "wired" network interface address
    dns_server_config_t config = DNS_SERVER_CONFIG_SINGLE("wifi.settings" /* name */, "wired" /* netif ID */);
#endif
    start_dns_server(&config);

    s_flags = flags;
    s_success_bit = success_bit;
    return ESP_OK;
}

esp_err_t start_management_server(EventGroupHandle_t *flags, int success_bit)
{
    /* Bridge mode: the web UI is reachable on the board's own LAN address, and
     * there is no setup AP for the captive-portal DNS name to point at. */
    start_webserver();
    s_flags = flags;
    s_success_bit = success_bit;
    return ESP_OK;
}
