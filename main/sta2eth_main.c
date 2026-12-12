/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <string.h>
#include <stdio.h>
#include <esp_timer.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_private/wifi.h"
#include "esp_wifi_netif.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/gpio.h"
#include "provisioning.h"
#include "wired_iface.h"
#include "bridge_diag.h"
#include "board_temp.h"
#include "auth.h"

static const char *TAG = "example_sta2wired";

static EventGroupHandle_t s_event_flags;
static bool s_wifi_is_connected = false;
static uint8_t s_sta_mac[6];

/* Counters for /diag; cheap enough to leave in a release build. */
typedef struct {
    uint32_t wifi_rx, wifi_mgmt, wifi_bridged, wifi_bridge_fail;
    uint32_t wifi_arp, wifi_rx_err;
    uint32_t eth_rx, eth_fwd, eth_fwd_fail;
    uint32_t wifi_dhcp, eth_dhcp;
    uint16_t wifi_len, eth_len;
    uint16_t wifi_etype, eth_etype;
    uint8_t wifi_dst[6], wifi_src[6], eth_src[6];
} bridge_stats_t;

static bridge_stats_t s_stats;

/* True for a UDP frame on port 67 or 68. */
static bool frame_is_dhcp(const uint8_t *buf, uint16_t len)
{
    if (len < 42 || buf[12] != 0x08 || buf[13] != 0x00) {
        return false;
    }
    const uint8_t *ip = buf + 14;
    if ((ip[0] & 0xF0) != 0x40 || ip[9] != 0x11) {
        return false;
    }
    uint16_t ihl = (ip[0] & 0x0F) * 4;
    if (len < 14 + ihl + 4) {
        return false;
    }
    const uint8_t *udp = ip + ihl;
    return (udp[0] == 0 && udp[1] == 0x43 && udp[2] == 0 && udp[3] == 0x44) ||
           (udp[0] == 0 && udp[1] == 0x44 && udp[2] == 0 && udp[3] == 0x43);
}

const int CONNECTED_BIT = BIT0;
const int DISCONNECTED_BIT = BIT1;
const int RECONFIGURE_BIT = BIT2;
const int PROV_SUCCESS_BIT = BIT3;
const int PROV_FAIL_BIT = BIT4;

/**
 * WiFi -- Wired packet path
 */
/*
 * The board's own IPv4 address on the bridged LAN.
 *
 * It cannot come from DHCP: the board and the printer share one station MAC,
 * so a DHCP client here would take the printer's lease.  Instead the address
 * is static in shape but its network part is learned from the printer's DHCP
 * traffic, so the board follows the LAN when the subnet changes
 * (192.168.9.0/24 -> 192.168.20.0/24 moves it from .9.50 to .20.50).
 */
static uint8_t s_mgmt_addr[4];
static uint8_t s_printer_addr[4];
static bool s_printer_addr_valid;
static uint8_t s_net_mask[4] = { 255, 255, 255, 0 };
static uint8_t s_gateway[4];
static bool s_gateway_valid;

#ifdef CONFIG_EXAMPLE_MANAGEMENT_HOST
#define MGMT_HOST_DEFAULT CONFIG_EXAMPLE_MANAGEMENT_HOST
#else
#define MGMT_HOST_DEFAULT 50
#endif
static uint8_t s_mgmt_host = MGMT_HOST_DEFAULT;

#define BRIDGE_NVS_NS   "bridge"
#define BRIDGE_NVS_HOST "mgmt_host"

static void mgmt_host_load(void)
{
    nvs_handle_t h;
    uint8_t v;

    if (nvs_open(BRIDGE_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, BRIDGE_NVS_HOST, &v) == ESP_OK && v >= 1 && v <= 254) {
            s_mgmt_host = v;
        }
        nvs_close(h);
    }
}

static void mgmt_host_save(uint8_t v)
{
    nvs_handle_t h;

    if (nvs_open(BRIDGE_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, BRIDGE_NVS_HOST, v);
        nvs_commit(h);
        nvs_close(h);
    }
}

#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
static esp_netif_t *s_mgmt_netif;

static void mgmt_apply(const uint8_t ip[4])
{
    if (!s_mgmt_netif || memcmp(ip, s_mgmt_addr, 4) == 0) {
        return;
    }

    esp_netif_ip_info_t info = { 0 };
    memcpy(&info.ip.addr, ip, 4);
    memcpy(&info.netmask.addr, s_net_mask, 4);
    if (s_gateway_valid) {
        memcpy(&info.gw.addr, s_gateway, 4);
    }

    esp_err_t err = esp_netif_set_ip_info(s_mgmt_netif, &info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not move management address: %s", esp_err_to_name(err));
        return;
    }
    memcpy(s_mgmt_addr, ip, 4);
    ESP_LOGI(TAG, "Management address now %u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}
#else
static void mgmt_apply(const uint8_t ip[4])
{
    (void) ip;
}
#endif

/*
 * Changing the address touches lwIP, and the printer's address is learned in
 * the Wi-Fi receive callback.  Do the change in its own task so the receive
 * path never blocks on the TCP/IP thread.
 */
static TaskHandle_t s_mgmt_task;
static uint8_t s_mgmt_pending_ip[4];
static portMUX_TYPE s_mgmt_mux = portMUX_INITIALIZER_UNLOCKED;

static void mgmt_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint8_t ip[4];
        taskENTER_CRITICAL(&s_mgmt_mux);
        memcpy(ip, s_mgmt_pending_ip, 4);
        taskEXIT_CRITICAL(&s_mgmt_mux);
        mgmt_apply(ip);
    }
}

static void mgmt_schedule(const uint8_t ip[4])
{
    if (!s_mgmt_task) {
        mgmt_apply(ip);
        return;
    }
    taskENTER_CRITICAL(&s_mgmt_mux);
    memcpy(s_mgmt_pending_ip, ip, 4);
    taskEXIT_CRITICAL(&s_mgmt_mux);
    xTaskNotifyGive(s_mgmt_task);
}

/* <printer network>.<host>, avoiding the printer and the gateway. */
static void mgmt_compute(uint8_t ip[4])
{
    for (int i = 0; i < 4; i++) {
        ip[i] = (s_printer_addr[i] & s_net_mask[i]) |
                (s_mgmt_host & (uint8_t) ~s_net_mask[i]);
    }
    if (memcmp(ip, s_printer_addr, 4) == 0) {
        ip[3]++;                    /* never take the printer's address */
    }
    if (s_gateway_valid && memcmp(ip, s_gateway, 4) == 0) {
        ip[3]++;
    }
}

/* Derive <printer network>.<host> and move the web UI there. */
static void mgmt_recompute(void)
{
    if (!s_printer_addr_valid) {
        return;
    }

    uint8_t ip[4];
    mgmt_compute(ip);
    if (ip[3] == 0 || ip[3] == 255) {
        return;
    }
    mgmt_schedule(ip);
}

/*
 * A printer address must be a usable host on this subnet.  Broadcast matters
 * here: a probe to 192.168.9.255 arrives with that destination, and taking it
 * would move the board's own address and the "follow the printer's subnet"
 * logic onto a broadcast address.
 */
static bool ip_is_host(const uint8_t a[4])
{
    if (a[0] == 0 || a[0] == 127 || a[0] >= 224) {
        return false;               /* unspecified, loopback, multicast */
    }

    bool host_bits = false;
    bool all_host_bits = true;
    for (int i = 0; i < 4; i++) {
        uint8_t host_mask = (uint8_t) ~s_net_mask[i];
        uint8_t bits = a[i] & host_mask;
        if (bits) {
            host_bits = true;
        }
        if (bits != host_mask) {
            all_host_bits = false;
        }
    }
    return host_bits && !all_host_bits;  /* not network, not broadcast */
}

/*
 * Learn the printer's address from any IPv4 frame, and its mask/gateway from
 * a DHCP reply.  Both directions are needed: the printer's own frames carry
 * it as source, frames addressed to it carry it as destination.
 */
static void learn_ipv4(const uint8_t *buf, uint16_t len, bool from_wired)
{
    if (len < 34 || buf[12] != 0x08 || buf[13] != 0x00) {
        return;
    }
    const uint8_t *ip = buf + 14;
    if ((ip[0] & 0xF0) != 0x40) {
        return;
    }
    uint16_t ihl = (ip[0] & 0x0F) * 4;
    if (ihl < 20 || len < 14 + ihl) {
        return;
    }

    const uint8_t *cand = from_wired ? ip + 12 : ip + 16;
    if (ip_is_host(cand)) {
        if (!s_printer_addr_valid || memcmp(cand, s_printer_addr, 4) != 0) {
            memcpy(s_printer_addr, cand, 4);
            s_printer_addr_valid = true;
            mgmt_recompute();
        }
    }

    /* DHCP server -> client (67 -> 68).  The reply carries the mask (1) and
     * the gateway (3), which is what makes the subnet self-configuring. */
    if (ip[9] != 17 || len < 14 + ihl + 8 + 240) {
        return;
    }
    const uint8_t *udp = ip + ihl;
    if (udp[0] != 0 || udp[1] != 0x43 || udp[2] != 0 || udp[3] != 0x44) {
        return;
    }
    const uint8_t *bootp = udp + 8;
    if (bootp[0] != 2) {
        return;                     /* BOOTREPLY only */
    }

    const uint8_t *yiaddr = bootp + 16;
    if (yiaddr[0] != 0 &&
            (!s_printer_addr_valid || memcmp(yiaddr, s_printer_addr, 4) != 0)) {
        memcpy(s_printer_addr, yiaddr, 4);
        s_printer_addr_valid = true;
    }

    const uint8_t *p = bootp + 240;
    const uint8_t *end = buf + len;
    uint8_t type = 0;
    while (p + 1 < end && p[0] != 0xFF) {
        uint8_t opt = p[0];
        uint8_t olen = p[1];
        if (p + 2 + olen > end) {
            break;
        }
        if (opt == 53 && olen == 1) {
            type = p[2];
        } else if (opt == 1 && olen == 4) {
            memcpy(s_net_mask, p + 2, 4);
        } else if (opt == 3 && olen >= 4) {
            memcpy(s_gateway, p + 2, 4);
            s_gateway_valid = true;
        }
        p += 2 + olen;
    }
    if (type == 2 || type == 5) {   /* OFFER or ACK */
        mgmt_recompute();
    }
}

#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
/*
 * The bridged device and this board share one MAC, so a frame from the AP can
 * only be told apart by the address inside it.  Anything aimed at the board's
 * own address is handed to lwIP (the web server); everything else is bridged.
 */
static bool frame_is_for_us(const uint8_t *buf, uint16_t len)
{
    if (len < 34 || buf[12] != 0x08) {
        return false;
    }
    if (buf[13] == 0x06) {              /* ARP: only requests for our address */
        const uint8_t *arp = buf + 14;
        return len >= 42 && arp[6] == 0 && arp[7] == 1 &&
               memcmp(arp + 24, s_mgmt_addr, 4) == 0;
    }
    if (buf[13] == 0x00) {              /* IPv4 */
        return memcmp(buf + 14 + 16, s_mgmt_addr, 4) == 0;
    }
    return false;
}

static void start_management_netif(void)
{
    s_mgmt_netif = esp_netif_create_default_wifi_sta();
}

/*
 * Called from WIFI_EVENT_STA_START, where the lwIP netif exists: stopping the
 * DHCP client earlier fails with IF_NOT_READY, and the client would then start
 * on connect and take the printer's lease (both share the station MAC).
 */
static void apply_management_ip(void)
{
    esp_err_t err = esp_netif_dhcpc_stop(s_mgmt_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGE(TAG, "Failed to stop the DHCP client: %s", esp_err_to_name(err));
        return;
    }

    esp_netif_ip_info_t ip = { 0 };
    ip.ip.addr = esp_ip4addr_aton(CONFIG_EXAMPLE_MANAGEMENT_ADDR);
    ip.netmask.addr = esp_ip4addr_aton(CONFIG_EXAMPLE_MANAGEMENT_NETMASK);
    memcpy(s_mgmt_addr, &ip.ip.addr, sizeof(s_mgmt_addr));
    memcpy(s_net_mask, &ip.netmask.addr, sizeof(s_net_mask));
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_mgmt_netif, &ip));

    ESP_LOGI(TAG, "Management address %s/%s, http://%s/ota",
             CONFIG_EXAMPLE_MANAGEMENT_ADDR, CONFIG_EXAMPLE_MANAGEMENT_NETMASK,
             CONFIG_EXAMPLE_MANAGEMENT_ADDR);

    /* The Ethernet side may already have learned the printer's subnet while
     * Wi-Fi was starting, so move to the derived address right away. */
    mgmt_recompute();
}
#endif

static esp_err_t wired_recv_callback(void *buffer, uint16_t len, void *ctx)
{
    s_stats.eth_rx++;
    if (len >= 14) {
        s_stats.eth_len = len;
        s_stats.eth_etype = ((uint8_t *) buffer)[12] << 8 | ((uint8_t *) buffer)[13];
        memcpy(s_stats.eth_src, (uint8_t *) buffer + 6, 6);
    }
    if (frame_is_dhcp(buffer, len)) {
        s_stats.eth_dhcp++;
    }
    learn_ipv4(buffer, len, true);
    if (s_wifi_is_connected) {
        mac_spoof(FROM_WIRED, buffer, len, s_sta_mac);
        if (esp_wifi_internal_tx(ESP_IF_WIFI_STA, buffer, len) != ESP_OK) {
            s_stats.eth_fwd_fail++;
            ESP_LOGD(TAG, "Failed to send packet to WiFi!");
        } else {
            s_stats.eth_fwd++;
        }
    }
    return ESP_OK;
}

static void wifi_buff_free(void *buffer, void *ctx)
{
    esp_wifi_internal_free_rx_buffer(buffer);
}

static esp_err_t bridge_rx(esp_netif_t *netif, void *buffer, uint16_t len, void *eb)
{
    uint8_t *buf = buffer;

    s_stats.wifi_rx++;
    if (len >= 14) {
        s_stats.wifi_len = len;
        s_stats.wifi_etype = buf[12] << 8 | buf[13];
        memcpy(s_stats.wifi_dst, buf, 6);
        memcpy(s_stats.wifi_src, buf + 6, 6);
    }
    if (frame_is_dhcp(buf, len)) {
        s_stats.wifi_dhcp++;
    }
#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
    bool for_us = netif && frame_is_for_us(buf, len);
    if (!for_us) {
        learn_ipv4(buf, len, false);
    }
    if (for_us) {
        s_stats.wifi_mgmt++;
        if (len >= 42 && buf[12] == 0x08 && buf[13] == 0x06) {
            s_stats.wifi_arp++;
        }
        /* lwIP takes ownership of the buffer from here. */
        esp_err_t rx = esp_netif_receive(netif, buffer, len, eb);
        if (rx != ESP_OK) {
            s_stats.wifi_rx_err++;
        }
        return rx;
    }
#else
    learn_ipv4(buf, len, false);
#endif
    mac_spoof(TO_WIRED, buffer, len, s_sta_mac);
    if (wired_send(buffer, len, eb) != ESP_OK) {
        s_stats.wifi_bridge_fail++;
        esp_wifi_internal_free_rx_buffer(eb);
        ESP_LOGD(TAG, "Failed to send packet to USB!");
        return ESP_FAIL;
    }
    s_stats.wifi_bridged++;
    return ESP_OK;
}

#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
/* Signature of the receive hook the Wi-Fi netif glue calls. */
static esp_err_t wifi_receive(esp_netif_t *netif, void *buffer, size_t len, void *eb)
{
    return bridge_rx(netif, buffer, (uint16_t) len, eb);
}
#else
static esp_err_t wifi_receive(void *buffer, uint16_t len, void *eb)
{
    return bridge_rx(NULL, buffer, len, eb);
}
#endif

static void mac_str(char *out, const uint8_t *mac)
{
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void ip_str(char *out, size_t cap, const uint8_t ip[4])
{
    snprintf(out, cap, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

/* Minimal JSON string escaping, enough for an SSID. */
static void json_escape(char *out, size_t cap, const char *in)
{
    size_t j = 0;

    for (size_t i = 0; in[i] != '\0' && j + 7 < cap; i++) {
        unsigned char c = (unsigned char) in[i];
        if (c == '"' || c == '\\') {
            out[j++] = '\\';
            out[j++] = (char) c;
        } else if (c < 0x20) {
            j += snprintf(out + j, cap - j, "\\u%04x", c);
        } else {
            out[j++] = (char) c;
        }
    }
    out[j] = '\0';
}

int bridge_diag_json(char *buf, size_t cap)
{
    uint8_t nic[6], ap[6], own[6];
    bool nic_found, ap_found;
    char nic_s[18], ap_s[18], own_s[18], wdst[18], wsrc[18], esrc[18], sha[13];
    char mgmt_s[16], printer_s[16], ssid[96], temp_s[16];
    char lwip_s[16], mask_s[16], gw_s[16];
    const esp_app_desc_t *app = esp_app_get_description();

    snprintf(lwip_s, sizeof(lwip_s), "-");
    snprintf(mask_s, sizeof(mask_s), "-");
    snprintf(gw_s, sizeof(gw_s), "-");
#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
    esp_netif_ip_info_t ipi;
    if (s_mgmt_netif && esp_netif_get_ip_info(s_mgmt_netif, &ipi) == ESP_OK) {
        ip_str(lwip_s, sizeof(lwip_s), (const uint8_t *) &ipi.ip.addr);
        ip_str(mask_s, sizeof(mask_s), (const uint8_t *) &ipi.netmask.addr);
        ip_str(gw_s, sizeof(gw_s), (const uint8_t *) &ipi.gw.addr);
    }
#endif

    for (int i = 0; i < 6; i++) {
        snprintf(sha + 2 * i, 3, "%02x", app->app_elf_sha256[i]);
    }

    mac_spoof_state(nic, &nic_found, ap, &ap_found, own);
    mac_str(nic_s, nic);
    mac_str(ap_s, ap);
    mac_str(own_s, own);
    mac_str(wdst, s_stats.wifi_dst);
    mac_str(wsrc, s_stats.wifi_src);
    mac_str(esrc, s_stats.eth_src);

    ip_str(mgmt_s, sizeof(mgmt_s), s_mgmt_addr);
    if (s_printer_addr_valid) {
        ip_str(printer_s, sizeof(printer_s), s_printer_addr);
    } else {
        snprintf(printer_s, sizeof(printer_s), "-");
    }

    wifi_ap_record_t ap_info;
    bool wifi_up = esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK;
    if (wifi_up) {
        json_escape(ssid, sizeof(ssid), (const char *) ap_info.ssid);
    } else {
        snprintf(ssid, sizeof(ssid), "-");
    }

    float celsius;
    if (board_temp_read_c(&celsius)) {
        snprintf(temp_s, sizeof(temp_s), "%.1f", celsius);
    } else {
        snprintf(temp_s, sizeof(temp_s), "null");
    }

    return snprintf(buf, cap,
                    "{\"version\":\"%s\",\"sha\":\"%s\",\"idf\":\"%s\","
                    "\"uptime\":%lu,\"temp_c\":%s,\"wifi\":%d,"
                    "\"ssid\":\"%s\",\"rssi\":%d,\"channel\":%d,"
                    "\"mgmt_ip\":\"%s\",\"host\":%u,"
                    "\"lwip_ip\":\"%s\",\"lwip_mask\":\"%s\",\"lwip_gw\":\"%s\","
                    "\"printer_ip\":\"%s\",\"printer_known\":%d,"
                    "\"link\":%d,\"free_heap\":%lu,"
                    "\"wifi_rx\":%lu,\"wifi_mgmt\":%lu,"
                    "\"wifi_arp\":%lu,\"wifi_rx_err\":%lu,"
                    "\"wifi_bridged\":%lu,\"wifi_bridge_fail\":%lu,"
                    "\"eth_rx\":%lu,\"eth_fwd\":%lu,\"eth_fwd_fail\":%lu,"
                    "\"wifi_dhcp\":%lu,\"eth_dhcp\":%lu,"
                    "\"wifi_len\":%u,\"wifi_etype\":\"0x%04x\","
                    "\"eth_len\":%u,\"eth_etype\":\"0x%04x\","
                    "\"wifi_dst\":\"%s\",\"wifi_src\":\"%s\",\"eth_src\":\"%s\","
                    "\"nic\":\"%s\",\"nic_found\":%d,\"ap\":\"%s\",\"ap_found\":%d,"
                    "\"own\":\"%s\"}\n",
                    app->version, sha, app->idf_ver,
                    (unsigned long) (esp_timer_get_time() / 1000000ULL),
                    temp_s,
                    (int) wifi_up,
                    ssid,
                    wifi_up ? ap_info.rssi : 0,
                    wifi_up ? ap_info.primary : 0,
                    mgmt_s, (unsigned) s_mgmt_host,
                    lwip_s, mask_s, gw_s,
                    printer_s, (int) s_printer_addr_valid,
                    (int) wired_link_up(),
                    (unsigned long) esp_get_free_heap_size(),
                    (unsigned long) s_stats.wifi_rx, (unsigned long) s_stats.wifi_mgmt,
                    (unsigned long) s_stats.wifi_arp, (unsigned long) s_stats.wifi_rx_err,
                    (unsigned long) s_stats.wifi_bridged, (unsigned long) s_stats.wifi_bridge_fail,
                    (unsigned long) s_stats.eth_rx, (unsigned long) s_stats.eth_fwd,
                    (unsigned long) s_stats.eth_fwd_fail,
                    (unsigned long) s_stats.wifi_dhcp, (unsigned long) s_stats.eth_dhcp,
                    s_stats.wifi_len, s_stats.wifi_etype,
                    s_stats.eth_len, s_stats.eth_etype,
                    wdst, wsrc, esrc,
                    nic_s, (int) nic_found, ap_s, (int) ap_found, own_s);
}

uint8_t bridge_mgmt_host(void)
{
    return s_mgmt_host;
}

void bridge_mgmt_ip(char *out, size_t cap)
{
    ip_str(out, cap, s_mgmt_addr);
}

void bridge_mgmt_target(char *out, size_t cap)
{
    if (!s_printer_addr_valid) {
        ip_str(out, cap, s_mgmt_addr);
        return;
    }
    uint8_t ip[4];
    mgmt_compute(ip);
    ip_str(out, cap, ip);
}

bool bridge_set_mgmt_host(uint8_t host)
{
    if (host < 1 || host > 254) {
        return false;
    }
    s_mgmt_host = host;
    mgmt_host_save(host);
    mgmt_recompute();
    return true;
}

/*
 * Tell the AP that this station dozes.
 *
 * esp_wifi_set_ps() before connecting only stores the mode: there is no
 * association, so no frame can carry the PM bit and the AP never learns the
 * station sleeps.  It then transmits group-addressed frames (ARP, DHCP, mDNS)
 * the instant they reach the driver instead of holding them for the DTIM, and
 * a sleeping station misses them -- the printer becomes unreachable as soon
 * as a client's ARP entry expires, even though unicast works.
 *
 * Called after every association: a new one resets the AP's view of this
 * station.  The NONE step first makes it a real transition even when the mode
 * is already MIN_MODEM, which is what the driver keys the PM=1 null frame on.
 */
static void announce_power_save(void)
{
#if CONFIG_EXAMPLE_WIFI_MODEM_SLEEP
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
#else
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
#endif
}

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
        apply_management_ip();
#endif
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "Wi-Fi STA disconnected");
        s_wifi_is_connected = false;
        esp_wifi_internal_reg_rxcb(ESP_IF_WIFI_STA, NULL);
        esp_wifi_connect();

        xEventGroupClearBits(s_event_flags, CONNECTED_BIT);
        xEventGroupSetBits(s_event_flags, DISCONNECTED_BIT);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "Wi-Fi STA connected");
#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
        /*
         * The default Wi-Fi netif hooks esp_netif_receive on every connect.
         * This handler is registered after the netif's, so it runs later and
         * can take the receive path back: wifi_sta_receive() then calls us and
         * we hand only our own traffic to lwIP.  Without this the bridge sees
         * no frames at all (the netif keeps every one of them).
         */
        esp_err_t err = esp_wifi_register_if_rxcb(esp_netif_get_io_driver(s_mgmt_netif),
                                                 wifi_receive, s_mgmt_netif);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register the bridge receive callback: %s",
                     esp_err_to_name(err));
        }
#else
        esp_wifi_internal_reg_rxcb(ESP_IF_WIFI_STA, wifi_receive);
#endif
        s_wifi_is_connected = true;
        xEventGroupClearBits(s_event_flags, DISCONNECTED_BIT);
        xEventGroupSetBits(s_event_flags, CONNECTED_BIT);

        /* Now that there is a link, the PM bit can reach the AP. */
        announce_power_save();
    }
}

#if CONFIG_EXAMPLE_PROVISION_WIFI_AP
#define PROV_AP_SSID     "printer-bridge"
#define PROV_AP_PASSWORD "printbridge"

static wifi_config_t s_ap_config = {
    .ap = {
        .ssid = PROV_AP_SSID,
        .ssid_len = sizeof(PROV_AP_SSID) - 1,
        .password = PROV_AP_PASSWORD,
        .channel = 1,
        .max_connection = 2,
        .authmode = WIFI_AUTH_WPA2_PSK,
    },
};

static bool s_ap_netif_ready;   /* the default AP netif has been created */
static bool s_ap_running;       /* the setup AP is currently up */

/* Setup AP, used while there are no Wi-Fi credentials. */
static void start_provisioning_ap(void)
{
    esp_netif_create_default_wifi_ap();

    /* APSTA so the setup page can scan for networks while the AP is up. */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &s_ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    s_ap_netif_ready = true;
    s_ap_running = true;
    ESP_LOGI(TAG, "Setup AP \"%s\" (password \"%s\"), open http://192.168.4.1",
             PROV_AP_SSID, PROV_AP_PASSWORD);
}

/*
 * Bridge mode: raise the setup AP on top of the running station.  The station
 * keeps its configuration and its reconnect loop, so the board still joins the
 * router the moment it becomes reachable again.  Used only when the uplink is
 * missing; the AP is a fallback, never the normal state.
 */
static void start_setup_ap(void)
{
    if (s_ap_running) {
        return;
    }
    if (!s_ap_netif_ready) {
        esp_netif_create_default_wifi_ap();
        s_ap_netif_ready = true;
    }
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not start the setup AP: %s", esp_err_to_name(err));
        return;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &s_ap_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not configure the setup AP: %s", esp_err_to_name(err));
        return;
    }
    /*
     * The mode change restarts the driver.  Kick the station explicitly so the
     * retry loop keeps running while the AP is up: the board must rejoin the
     * router on its own the moment it reappears, without a reboot.
     */
    esp_wifi_connect();
    s_ap_running = true;
    ESP_LOGW(TAG, "No uplink: setup AP \"%s\" (password \"%s\") up at http://192.168.4.1",
             PROV_AP_SSID, PROV_AP_PASSWORD);
}

/* Drop the setup AP once the station is associated again. */
static void stop_setup_ap(void)
{
    if (!s_ap_running) {
        return;
    }
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not stop the setup AP: %s", esp_err_to_name(err));
        return;
    }
    s_ap_running = false;
    ESP_LOGI(TAG, "Uplink is back, setup AP stopped");
}

/*
 * The setup AP mirrors the uplink: up while the station cannot associate, down
 * as soon as it can.  A grace period keeps a normal roam or a router reboot
 * from flapping the AP.  The station keeps retrying on its own
 * (WIFI_EVENT_STA_DISCONNECTED -> esp_wifi_connect), so this task only has to
 * watch the association state; it never touches the printer link.
 */
#define AP_GRACE_MS 20000
#define AP_POLL_MS   5000

static void ap_policy_task(void *arg)
{
    int down_ms = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(AP_POLL_MS));
        if (s_wifi_is_connected) {
            down_ms = 0;
            stop_setup_ap();
        } else {
            down_ms += AP_POLL_MS;
            if (down_ms >= AP_GRACE_MS) {
                start_setup_ap();
            }
        }
    }
}
#endif

static esp_err_t connect_wifi(bool with_ap)
{
#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
    /* Must come first: its default WIFI_EVENT handlers have to run before ours,
     * so that ours can re-register the receive callback after them. */
    start_management_netif();
#endif
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));

#if CONFIG_EXAMPLE_MANAGEMENT_AP
    with_ap = true;             /* this build wants the setup AP always up */
#endif
#if !CONFIG_EXAMPLE_PROVISION_WIFI_AP
    with_ap = false;            /* no AP support compiled in */
#endif

#if CONFIG_EXAMPLE_PROVISION_WIFI_AP
    if (with_ap) {
        /*
         * Keep the setup AP and its web server up alongside the uplink, so
         * the firmware can be updated (http://192.168.4.1/ota) and the
         * credentials changed without unplugging the printer.  The AP has its
         * own MAC and its own 192.168.4.0/24, so it cannot collide with the
         * bridged device.
         */
        esp_netif_create_default_wifi_ap();
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &s_ap_config));
        s_ap_netif_ready = true;
        s_ap_running = true;
    } else
#endif
    {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }
    ESP_ERROR_CHECK(esp_wifi_start());

#if CONFIG_EXAMPLE_PROVISION_WIFI_AP
    if (with_ap) {
        ESP_LOGI(TAG, "Setup AP \"%s\" (password \"%s\"), open http://192.168.4.1",
                 PROV_AP_SSID, PROV_AP_PASSWORD);
    }
#endif

    /*
     * Modem sleep: wake for each DTIM, take whatever the AP buffered, sleep in
     * between.  That is what keeps the board at ~35 mA instead of ~105 mA, and
     * the die about 17 C cooler.
     *
     * It needs an AP that holds group-addressed traffic until the DTIM.  The
     * wcn36xx AP used here sent broadcast the instant the frame reached the
     * driver, so a sleeping station missed ARP and the printer looked
     * unreachable.  With the AP-side group-key fix applied, single broadcast
     * frames (ARP, DHCP) are delivered, provided the station waits long enough
     * for the AP's buffered burst - see
     * CONFIG_ESP_WIFI_SLP_DEFAULT_WAIT_BROADCAST_DATA_TIME in
     * sdkconfig.defaults.  Broadcast bursts are still occasionally dropped;
     * docs/BEHAVIOUR.md has the measurements.
     */
#if CONFIG_EXAMPLE_WIFI_MODEM_SLEEP
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
#else
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
#endif

    wifi_config_t wifi_cfg;
    if (esp_wifi_get_config(WIFI_IF_STA, &wifi_cfg) != ESP_OK) {
        // configuration not available, report error to restart provisioning
        return ESP_FAIL;
    }
    esp_wifi_connect();
    EventBits_t status = xEventGroupWaitBits(s_event_flags, CONNECTED_BIT, 0, 1, 10000 / portTICK_PERIOD_MS);
    if (status & CONNECTED_BIT) {
        ESP_LOGI(TAG, "WiFi station connected successfully");
        announce_power_save();
        return ESP_OK;
    }
    ESP_LOGE(TAG, "WiFi station connected failed");
    return ESP_ERR_TIMEOUT;
}

/**
 * GPIO button functionality
 */
#if CONFIG_EXAMPLE_RECONFIGURE_BUTTON_ENABLED
#define GPIO_INPUT          CONFIG_EXAMPLE_RECONFIGURE_BUTTON
#define GPIO_LONG_PUSH_US   2000000  /* push for 2 seconds to reconfigure */

static void IRAM_ATTR gpio_isr_handler(void *arg)
{
    static int64_t last_pushed = -1;
    if (gpio_get_level(GPIO_INPUT) == 0) {
        last_pushed = esp_timer_get_time();
    } else {
        uint64_t now = esp_timer_get_time();
        if (last_pushed != -1 && now - last_pushed > GPIO_LONG_PUSH_US) {
            BaseType_t high_task_wakeup;
            xEventGroupSetBitsFromISR(s_event_flags, RECONFIGURE_BIT, &high_task_wakeup);
            if (high_task_wakeup) {
                portYIELD_FROM_ISR();
            }
        }
        last_pushed = -1;
    }
}

static void gpio_init(void)
{
    gpio_config_t io_conf = { .intr_type = GPIO_INTR_ANYEDGE,
                              .pin_bit_mask = (1ULL << GPIO_INPUT),
                              .mode = GPIO_MODE_INPUT,
                              .pull_up_en = 1
                            };
    gpio_config(&io_conf);
    gpio_install_isr_service(0);
    //hook isr handler for specific gpio pin
    gpio_isr_handler_add(GPIO_INPUT, gpio_isr_handler, NULL);
}
#endif

/**
 * Application
 */
void app_main(void)
{
    static __NOINIT_ATTR uint32_t s_reconfigure_requested;
    static const uint32_t RECONFIGURE_REQUEST = 0x1C55AA;

    /* Check reset reason and decide if we should re-provision */
    bool do_provision = false;
    esp_reset_reason_t reason = esp_reset_reason();
    ESP_LOGD(TAG, "After restart! %d", reason);
    if (reason != ESP_RST_SW) {
        s_reconfigure_requested = 0;
    } else if (s_reconfigure_requested == RECONFIGURE_REQUEST) {
        do_provision = true;
    }

    /* Initialize NVS and WiFi */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    mgmt_host_load();
    auth_load();
    ESP_ERROR_CHECK(esp_netif_init());
    xTaskCreate(mgmt_task, "mgmt_ip", 3072, NULL, 4, &s_mgmt_task);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // init the flags and event loop
    s_event_flags = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Init the re-provisioning button (long-press with initiate provisioning restart) */
#if CONFIG_EXAMPLE_RECONFIGURE_BUTTON_ENABLED
    gpio_init();
#endif
    esp_read_mac(s_sta_mac, ESP_MAC_WIFI_STA);

    /* Start the application in configuration mode (to perform provisioning)
     * or in a bridge mode (already provisioned) */
    if (do_provision || !is_provisioned()) {
        ESP_LOGI(TAG, "Starting provisioning");
        // needed to complete provisioning with getting a valid IP event
        esp_netif_create_default_wifi_sta();

#if CONFIG_EXAMPLE_PROVISION_WIFI_AP
        start_provisioning_ap();
#else
        // starts the wired interface with virtual network used to configure/provision the example
        wired_netif_init();
#endif
        start_provisioning(&s_event_flags, PROV_SUCCESS_BIT, PROV_FAIL_BIT);
    } else {
        ESP_LOGI(TAG, "Starting USB-WiFi bridge");

        wired_bridge_init(wired_recv_callback, wifi_buff_free);

        /*
         * The uplink comes first, always: a provisioned board joins the router
         * whether or not the printer is powered.  A missing Ethernet link is
         * not a reason to hide on the setup AP - the printer may be switched on
         * minutes later and must find the bridge already waiting for it.
         */
        if (connect_wifi(false) != ESP_OK) {
            /*
             * Do not reboot into provisioning: that would stop the station
             * from ever retrying the router.  Stay in bridge mode, keep the
             * retry loop, and let ap_policy_task raise the setup AP so the
             * credentials can be fixed from a phone.  As soon as the station
             * associates, the AP is taken down again.
             */
            ESP_LOGW(TAG, "No uplink yet, staying in bridge mode and retrying");
        }

#if CONFIG_EXAMPLE_MANAGEMENT_AP
        /* Web UI (OTA + credentials) stays reachable on the management AP.
         * Submitting credentials restarts the board into bridge mode. */
        start_provisioning(&s_event_flags, PROV_SUCCESS_BIT, PROV_FAIL_BIT);
#elif CONFIG_EXAMPLE_MANAGEMENT_NETIF
        /* Web UI is reachable at the board's own LAN address, and on the setup
         * AP at 192.168.4.1 while that fallback is up. */
        start_management_server(&s_event_flags, PROV_SUCCESS_BIT);
#endif

#if CONFIG_EXAMPLE_PROVISION_WIFI_AP && !CONFIG_EXAMPLE_MANAGEMENT_AP
        xTaskCreate(ap_policy_task, "ap_policy", 3072, NULL, 3, NULL);
#endif

        /* The printer may be switched on long after the board.  Stay in
         * bridge mode and wait for the link: the PHY stays up and bridging
         * starts on ETHERNET_EVENT_CONNECTED.  Restarting into setup mode
         * here (as the upstream example does) would leave a late printer
         * with no DHCP lease and no route. */
        if (!wired_link_up()) {
            ESP_LOGI(TAG, "No Ethernet link yet, waiting for the printer");
        }
    }

    EventBits_t bits = xEventGroupWaitBits(s_event_flags, RECONFIGURE_BIT | PROV_SUCCESS_BIT | PROV_FAIL_BIT, pdTRUE, pdFALSE, portMAX_DELAY);
    if (bits & RECONFIGURE_BIT || bits & PROV_FAIL_BIT) {
        // retry provisioning if it previously failed or if requested by the button press
        s_reconfigure_requested = RECONFIGURE_REQUEST;
    } else {
        // provisioning successfully finished, restart to the bridge mode
        s_reconfigure_requested = 0;
    }

    vTaskDelay(pdMS_TO_TICKS(1000));    // to let httpd handle the closure
    esp_restart();
}
