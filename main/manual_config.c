/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdbool.h>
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
#include "auth.h"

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

static const char dashboard_page[] =
    "<!doctype html><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Printer Bridge</title>"
    "<style>"
    "body{font-family:system-ui,-apple-system,sans-serif;margin:0;padding:16px;"
    "background:#111;color:#eee}"
    "h1{font-size:20px;margin:0 0 14px}"
    ".g{display:grid;grid-template-columns:repeat(auto-fit,minmax(230px,1fr));gap:12px}"
    ".c{background:#1b1b1e;border:1px solid #333;border-radius:10px;padding:12px 14px}"
    ".c h2{font-size:12px;letter-spacing:.09em;text-transform:uppercase;color:#8ab4f8;margin:0 0 8px}"
    ".r{display:flex;justify-content:space-between;gap:12px;padding:3px 0;font-size:14px}"
    ".k{color:#9aa0a6}.v{font-variant-numeric:tabular-nums;text-align:right}"
    ".ok{color:#6ee7a8}.bad{color:#ff7b72}"
    "a{color:#8ab4f8}"
    "details{margin-top:16px;background:#1b1b1e;border:1px solid #333;border-radius:10px;padding:10px 14px}"
    "summary{cursor:pointer}"
    "input{background:#000;color:#eee;border:1px solid #444;border-radius:6px;padding:6px;margin:4px 0}"
    "button{background:#2563eb;color:#fff;border:0;border-radius:6px;padding:7px 14px;cursor:pointer}"
    "</style>"
    "<h1>Printer Bridge</h1>"
    "<div class='g'>"
    "<div class='c'><h2>Wi-Fi</h2><div id='w'></div></div>"
    "<div class='c'><h2>Printer</h2><div id='p'></div></div>"
    "<div class='c'><h2>Board</h2><div id='b'></div></div>"
    "</div>"
    "<p><a href='/ota'>Firmware update</a></p>"
    "<details><summary>Change Wi-Fi</summary>"
    "<form action='/' method='get'>"
    "SSID <input name='ssid' size='18'> "
    "Password <input name='password' type='password' size='18'> "
    "<button>Connect</button></form>"
    "<p><a href='/scan'>Scan for networks</a></p></details>"
    "<details><summary>Management address</summary>"
    "<form action='/' method='get'>Host octet <input name='host' id='h' size='3'> "
    "<button>Save</button></form>"
    "<p class='k'>The network part follows the printer's DHCP lease.</p></details>"
    "<details><summary>Web password</summary>"
    "<form action='/password' method='post'>"
    "User <input name='user' size='10'> "
    "Password <input name='pass' type='password' size='16'> "
    "Repeat <input name='pass2' type='password' size='16'> "
    "<button>Save</button></form>"
    "<p class='k'>At least 8 characters. Basic auth over HTTP, not encrypted.</p></details>"
    "<script>"
    "var q=function(i){return document.getElementById(i)};"
    "function row(k,v,c){var d=document.createElement('div');d.className='r';"
    "var a=document.createElement('span');a.className='k';a.textContent=k;"
    "var b=document.createElement('span');b.className='v '+(c||'');b.textContent=v;"
    "d.appendChild(a);d.appendChild(b);return d}"
    "function fill(e,r){e.replaceChildren.apply(e,r)}"
    "function fmt(s){if(s<60)return s+' s';if(s<3600)return Math.floor(s/60)+'m '+(s%60)+'s';"
    "return Math.floor(s/3600)+'h '+Math.floor((s%3600)/60)+'m'}"
    "function tick(){fetch('/api/status',{cache:'no-store'}).then(function(r){return r.json()}).then(function(j){"
    "fill(q('w'),[row('State',j.wifi?'connected':'down',j.wifi?'ok':'bad'),"
    "row('SSID',j.ssid||'-'),row('RSSI',j.wifi?j.rssi+' dBm':'-'),"
    "row('Channel',j.wifi?j.channel:'-'),row('LAN address',j.mgmt_ip)]);"
    "fill(q('p'),[row('Link',j.link?'up':'down',j.link?'ok':'bad'),"
    "row('Address',j.printer_ip||'-'),row('MAC',j.nic_found?j.nic:'-')]);"
    "fill(q('b'),[row('Uptime',fmt(j.uptime)),"
    "row('Temperature',j.temp_c===null?'n/a':j.temp_c+' °C',j.temp_c===null?'':'ok'),"
    "row('Firmware',j.version),row('Build',String(j.sha).slice(0,8)),"
    "row('Free heap',Math.round(j.free_heap/1024)+' KB')]);"
    "q('h').value=j.host;"
    "}).catch(function(){})}"
    "tick();setInterval(tick,2000);"
    "</script>";

static esp_err_t http_get_handler(httpd_req_t *req)
{
    if (!auth_check(req)) {
        auth_require(req);
        return ESP_FAIL;
    }

    char *buf = NULL;
    size_t buf_len = httpd_req_get_url_query_len(req) + 1;

    if (buf_len > 1) {
        buf = malloc(buf_len);
        if (buf && httpd_req_get_url_query_str(req, buf, buf_len) == ESP_OK) {
            char param[128];

            /* Management host octet (the network part is learned). */
            if (httpd_query_key_value(buf, "host", param, sizeof(param)) == ESP_OK) {
                int host = atoi(param);
                bool ok = bridge_set_mgmt_host((uint8_t) host);
                free(buf);
                if (!ok) {
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "host must be 1..254");
                    return ESP_FAIL;
                }

                /* Do not redirect to "/": the browser would use the old
                 * address, which no longer answers.  Show the new one. */
                char ip[16];
                char page[192];
                bridge_mgmt_target(ip, sizeof(ip));
                snprintf(page, sizeof(page),
                         "<h3>Saved</h3><p>The board is now at <b>%s</b>.</p>"
                         "<p><a href='http://%s/'>Open the dashboard</a></p>", ip, ip);
                httpd_resp_set_type(req, "text/html");
                httpd_resp_sendstr(req, page);
                return ESP_OK;
            }

            /* Wi-Fi credentials. */
            char value[128];
            wifi_config_t wifi_cfg = {};
            bool have_ssid = false, have_pass = false;

            if (httpd_query_key_value(buf, "ssid", param, sizeof(param)) == ESP_OK) {
                url_decode(param, value, sizeof(value));
                ESP_LOGI(TAG, "ssid=%s", value);
                strncpy((char *) wifi_cfg.sta.ssid, value, sizeof(wifi_cfg.sta.ssid));
                have_ssid = strlen(value) > 0;
            }
            if (httpd_query_key_value(buf, "password", param, sizeof(param)) == ESP_OK) {
                url_decode(param, value, sizeof(value));
                ESP_LOGI(TAG, "password length %d", (int) strlen(value));
                strncpy((char *) wifi_cfg.sta.password, value, sizeof(wifi_cfg.sta.password));
                have_pass = strlen(value) > 0;
            }

            if (have_ssid && have_pass) {
                httpd_resp_set_type(req, "text/html");
                esp_wifi_set_mode(WIFI_MODE_STA);
                if (esp_wifi_set_storage(WIFI_STORAGE_FLASH) == ESP_OK &&
                        esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg) == ESP_OK) {
                    ESP_LOGI(TAG, "WiFi settings accepted!");
                    httpd_resp_sendstr(req, "<h1>Connecting...</h1>");
                } else {
                    ESP_LOGE(TAG, "Failed to set WiFi config to flash");
                    httpd_resp_sendstr(req, "<h1>Failed to configure WiFi settings</h1>");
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
    httpd_resp_send(req, dashboard_page, sizeof(dashboard_page) - 1);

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
    if (!auth_check(req)) {
        auth_require(req);
        return ESP_FAIL;
    }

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
    if (!auth_check(req)) {
        auth_require(req);
        return ESP_FAIL;
    }

    char buf[2048];
    int n = bridge_diag_json(buf, sizeof(buf));
    if (n < 0) {
        n = 0;
    }
    if ((size_t) n >= sizeof(buf)) {
        n = sizeof(buf) - 1;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, n);
}

static const httpd_uri_t diag = {
    .uri = "/diag",
    .method = HTTP_GET,
    .handler = diag_get_handler,
};

/* Same payload as /diag; the dashboard polls this. */
static const httpd_uri_t api_status = {
    .uri = "/api/status",
    .method = HTTP_GET,
    .handler = diag_get_handler,
};

static const char ota_page[] =
    "<!doctype html><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Firmware update</title>"
    "<style>"
    "body{font-family:system-ui,-apple-system,sans-serif;margin:0;padding:16px;background:#111;color:#eee}"
    "h1{font-size:20px}progress{width:100%;height:18px}"
    "button{background:#2563eb;color:#fff;border:0;border-radius:6px;padding:8px 16px;cursor:pointer}"
    "pre{white-space:pre-wrap}a{color:#8ab4f8}"
    "</style>"
    "<h1>Firmware update</h1>"
    "<p>Select a .bin built for this board.</p>"
    "<input type='file' id='f'><p><button onclick='up()'>Upload</button></p>"
    "<progress id='p' max='100' value='0'></progress><pre id='s'></pre>"
    "<p><a href='/'>Back</a></p>"
    "<script>"
    "function up(){var f=document.getElementById('f').files[0];if(!f)return;"
    "var p=document.getElementById('p'),s=document.getElementById('s');"
    "var x=new XMLHttpRequest();x.open('POST','/ota');"
    "x.upload.onprogress=function(e){if(e.lengthComputable)p.value=e.loaded/e.total*100};"
    "x.onload=function(){s.textContent=x.responseText};"
    "x.onerror=function(){s.textContent='Upload failed'};"
    "p.value=0;s.textContent='Uploading '+Math.round(f.size/1024)+' KB...';x.send(f)}"
    "</script>";

static esp_err_t ota_get_handler(httpd_req_t *req)
{
    if (!auth_check(req)) {
        auth_require(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, ota_page, sizeof(ota_page) - 1);
    return ESP_OK;
}

static esp_err_t ota_post_handler(httpd_req_t *req)
{
    if (!auth_check(req)) {
        auth_require(req);
        return ESP_FAIL;
    }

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

/* Change the web password.  Body: user=&pass=&pass2= */
static esp_err_t password_post_handler(httpd_req_t *req)
{
    if (!auth_check(req)) {
        auth_require(req);
        return ESP_FAIL;
    }

    char body[256];
    int total = 0;
    while (total < req->content_len && total < (int) sizeof(body) - 1) {
        int r = httpd_req_recv(req, body + total, req->content_len - total);
        if (r <= 0) {
            break;
        }
        total += r;
    }
    body[total] = '\0';

    char param[128];
    char user[32] = "";
    char pass[64] = "";
    char pass2[64] = "";

    if (httpd_query_key_value(body, "user", param, sizeof(param)) == ESP_OK) {
        url_decode(param, user, sizeof(user));
    }
    if (httpd_query_key_value(body, "pass", param, sizeof(param)) == ESP_OK) {
        url_decode(param, pass, sizeof(pass));
    }
    if (httpd_query_key_value(body, "pass2", param, sizeof(param)) == ESP_OK) {
        url_decode(param, pass2, sizeof(pass2));
    }

    if (pass[0] == '\0' || (pass2[0] != '\0' && strcmp(pass, pass2) != 0)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "passwords do not match");
        return ESP_FAIL;
    }
    if (!auth_set(user, pass)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "password must be 8..63 characters");
        return ESP_FAIL;
    }

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static const httpd_uri_t password_post = {
    .uri = "/password",
    .method = HTTP_POST,
    .handler = password_post_handler,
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
        httpd_register_uri_handler(s_web_server, &api_status);
        httpd_register_uri_handler(s_web_server, &ota_get);
        httpd_register_uri_handler(s_web_server, &ota_post);
        httpd_register_uri_handler(s_web_server, &password_post);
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
