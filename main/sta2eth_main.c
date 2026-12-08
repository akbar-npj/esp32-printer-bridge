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

#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_private/wifi.h"
#include "esp_wifi_netif.h"
#include "esp_app_desc.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "provisioning.h"
#include "wired_iface.h"
#include "bridge_diag.h"

static const char *TAG = "example_sta2wired";

static EventGroupHandle_t s_event_flags;
static bool s_wifi_is_connected = false;
static uint8_t s_sta_mac[6];

/* Counters for /diag; cheap enough to leave in a release build. */
typedef struct {
    uint32_t wifi_rx, wifi_mgmt, wifi_bridged, wifi_bridge_fail;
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
#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
static esp_netif_t *s_mgmt_netif;
static uint8_t s_mgmt_addr[4];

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
    ESP_ERROR_CHECK(esp_netif_set_ip_info(s_mgmt_netif, &ip));

    ESP_LOGI(TAG, "Management address %s/%s, http://%s/ota",
             CONFIG_EXAMPLE_MANAGEMENT_ADDR, CONFIG_EXAMPLE_MANAGEMENT_NETMASK,
             CONFIG_EXAMPLE_MANAGEMENT_ADDR);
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
    if (netif && frame_is_for_us(buf, len)) {
        s_stats.wifi_mgmt++;
        /* lwIP takes ownership of the buffer from here. */
        return esp_netif_receive(netif, buffer, len, eb);
    }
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

int bridge_diag_json(char *buf, size_t cap)
{
    uint8_t nic[6], ap[6], own[6];
    bool nic_found, ap_found;
    char nic_s[18], ap_s[18], own_s[18], wdst[18], wsrc[18], esrc[18], sha[13];
    const esp_app_desc_t *app = esp_app_get_description();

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

    return snprintf(buf, cap,
                    "{\"version\":\"%s\",\"sha\":\"%s\",\"idf\":\"%s\","
                    "\"link\":%d,\"wifi_rx\":%lu,\"wifi_mgmt\":%lu,"
                    "\"wifi_bridged\":%lu,\"wifi_bridge_fail\":%lu,"
                    "\"eth_rx\":%lu,\"eth_fwd\":%lu,\"eth_fwd_fail\":%lu,"
                    "\"wifi_dhcp\":%lu,\"eth_dhcp\":%lu,"
                    "\"wifi_len\":%u,\"wifi_etype\":\"0x%04x\","
                    "\"eth_len\":%u,\"eth_etype\":\"0x%04x\","
                    "\"wifi_dst\":\"%s\",\"wifi_src\":\"%s\",\"eth_src\":\"%s\","
                    "\"nic\":\"%s\",\"nic_found\":%d,\"ap\":\"%s\",\"ap_found\":%d,"
                    "\"own\":\"%s\"}\n",
                    app->version, sha, app->idf_ver,
                    (int) wired_link_up(),
                    (unsigned long) s_stats.wifi_rx, (unsigned long) s_stats.wifi_mgmt,
                    (unsigned long) s_stats.wifi_bridged, (unsigned long) s_stats.wifi_bridge_fail,
                    (unsigned long) s_stats.eth_rx, (unsigned long) s_stats.eth_fwd,
                    (unsigned long) s_stats.eth_fwd_fail,
                    (unsigned long) s_stats.wifi_dhcp, (unsigned long) s_stats.eth_dhcp,
                    s_stats.wifi_len, s_stats.wifi_etype,
                    s_stats.eth_len, s_stats.eth_etype,
                    wdst, wsrc, esrc,
                    nic_s, (int) nic_found, ap_s, (int) ap_found, own_s);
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

/* Setup AP, used while there are no Wi-Fi credentials. */
static void start_provisioning_ap(void)
{
    esp_netif_create_default_wifi_ap();

    /* APSTA so the setup page can scan for networks while the AP is up. */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &s_ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Setup AP \"%s\" (password \"%s\"), open http://192.168.4.1",
             PROV_AP_SSID, PROV_AP_PASSWORD);
}
#endif

static esp_err_t connect_wifi(void)
{
#if CONFIG_EXAMPLE_MANAGEMENT_NETIF
    /* Must come first: its default WIFI_EVENT handlers have to run before ours,
     * so that ours can re-register the receive callback after them. */
    start_management_netif();
#endif
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL));
#if CONFIG_EXAMPLE_MANAGEMENT_AP
    /*
     * Keep the setup AP and its web server up while bridging, so the firmware
     * can be updated over Wi-Fi (http://192.168.4.1/ota) and the credentials
     * changed without unplugging the printer.  The AP has its own MAC and its
     * own 192.168.4.0/24, so it cannot collide with the bridged device.
     */
    esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &s_ap_config));
#else
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA) );
#endif
    ESP_ERROR_CHECK(esp_wifi_start() );

#if CONFIG_EXAMPLE_MANAGEMENT_AP
    ESP_LOGI(TAG, "Management AP \"%s\" (password \"%s\"), open http://192.168.4.1",
             PROV_AP_SSID, PROV_AP_PASSWORD);
#endif

    /*
     * The default (WIFI_PS_MIN_MODEM) sleeps between DTIM beacons and keeps the
     * receiver on for only CONFIG_ESP_WIFI_SLP_DEFAULT_WAIT_BROADCAST_DATA_TIME
     * (15 ms) after each one.  The wcn36xx AP used here does not hold group
     * traffic back to the DTIM, it transmits broadcast at whatever instant the
     * frame reaches the driver, so ARP requests from other hosts are missed and
     * the printer looks unreachable.  Unicast survives because the AP buffers
     * it and sets the TIM bit.  This board is mains powered, so keep the radio
     * awake and stop losing broadcast.
     */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    wifi_config_t wifi_cfg;
    if (esp_wifi_get_config(WIFI_IF_STA, &wifi_cfg) != ESP_OK) {
        // configuration not available, report error to restart provisioning
        return ESP_FAIL;
    }
    esp_wifi_connect();
    EventBits_t status = xEventGroupWaitBits(s_event_flags, CONNECTED_BIT, 0, 1, 10000 / portTICK_PERIOD_MS);
    if (status & CONNECTED_BIT) {
        ESP_LOGI(TAG, "WiFi station connected successfully");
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
    ESP_ERROR_CHECK(esp_netif_init());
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
        if (connect_wifi() != ESP_OK) {
            // if we cannot connect to WiFi we just try to re-provision
            xEventGroupSetBits(s_event_flags, RECONFIGURE_BIT);
        } else {
            // start the wired interface in the bridge mode
            wired_bridge_init(wired_recv_callback, wifi_buff_free);

#if CONFIG_EXAMPLE_MANAGEMENT_AP
            /* Web UI (OTA + credentials) stays reachable on the management AP.
             * Submitting credentials restarts the board into bridge mode. */
            start_provisioning(&s_event_flags, PROV_SUCCESS_BIT, PROV_FAIL_BIT);
#elif CONFIG_EXAMPLE_MANAGEMENT_NETIF
            /* Web UI is reachable at the board's own LAN address. */
            start_management_server(&s_event_flags, PROV_SUCCESS_BIT);
#endif

            /* No printer on the Ethernet port: offer setup/OTA mode instead
             * of bridging nothing. Unplugging the cable and power-cycling is
             * how the board is put back into setup mode for a firmware update. */
            bool link = false;
            for (int i = 0; i < 30; i++) {
                if (wired_link_up()) {
                    link = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (!link) {
                ESP_LOGW(TAG, "No Ethernet link, restarting into setup/OTA mode");
                s_reconfigure_requested = RECONFIGURE_REQUEST;
                esp_restart();
            }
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
