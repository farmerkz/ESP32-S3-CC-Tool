/*
 * ESP32-CC-Tool - Web-based debugger/programmer for CC253x/CC254x
 * Copyright (C) 2026 <your name or handle>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "wifi_manager.h"
#include "default_env_config.h"
#include "sdkconfig.h"
#include "status_led.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *WIFI_TAG = "wifi_init";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
#define MAX_RETRY 3  // Number of connection attempts before falling back to AP mode

static EventGroupHandle_t s_wifi_event_group;
static int s_retry_num = 0;
static volatile bool s_ignore_disconnect = false;

bool isApMode = false;

// --- ВСТРОЕННЫЕ УЧЁТНЫЕ ДАННЫЕ WI-FI STA ПО УМОЛЧАНИЮ (из .env при сборке, неизменяемы) ---
static const char kDefaultWifiSsid[] = CC_DEFAULT_WIFI_SSID;
static const char kDefaultWifiPass[] = CC_DEFAULT_WIFI_PASS;

// --- НАСТРОЙКИ РЕЗЕРВНОЙ ТОЧКИ ДОСТУПА AP (из Kconfig / menuconfig) ---
static const char *ap_ssid     = CONFIG_CC_WIFI_AP_SSID;
static const char *ap_password = CONFIG_CC_WIFI_AP_PASS;

const char *get_default_wifi_ssid(void)
{
    return kDefaultWifiSsid;
}

// Handler for Wi-Fi and IP stack system events
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                                int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        // As soon as the STA driver starts, kick off the connection
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        // Подавляем ложные события разрыва во время программной остановки Wi-Fi между попытками
        if (s_ignore_disconnect) {
            return;
        }
        // Connection dropped or never came up
        if (s_retry_num < MAX_RETRY) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGI(WIFI_TAG, "Retrying to connect to the AP... (%d/%d)", s_retry_num, MAX_RETRY);
        } else {
            // Out of retries - signal the failure bit
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        // Success! The network handed us an IP address
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(WIFI_TAG, "Connected! IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

// Пытается подключиться в режиме STA к заданному SSID/паролю с таймаутом 10 с.
static bool try_connect_sta(const char *ssid, const char *pass, const char *source_label)
{
    if (!ssid || strlen(ssid) == 0) {
        return false;
    }

    ESP_LOGI(WIFI_TAG, "Connecting to %s Wi-Fi SSID: %s", source_label, ssid);

    wifi_config_t wifi_config = {};
    size_t ssid_len = std::min(strlen(ssid), sizeof(wifi_config.sta.ssid));
    size_t pass_len = pass ? std::min(strlen(pass), sizeof(wifi_config.sta.password)) : 0;
    memcpy(wifi_config.sta.ssid, ssid, ssid_len);
    if (pass_len > 0) {
        memcpy(wifi_config.sta.password, pass, pass_len);
    }
    wifi_config.sta.threshold.authmode = (pass_len == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    s_ignore_disconnect = false;
    s_retry_num = 0;
    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Ожидаем до 10 секунд либо успешного получения IP, либо исчерпания попыток
    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdFALSE, pdFALSE,
            pdMS_TO_TICKS(10000));

    if (bits & WIFI_CONNECTED_BIT) {
        isApMode = false;
        return true;
    }

    ESP_LOGW(WIFI_TAG, "Failed to connect to %s Wi-Fi (%s) or timeout reached.", source_label, ssid);
    s_ignore_disconnect = true;
    esp_wifi_stop();
    s_ignore_disconnect = false;
    return false;
}

void get_current_ip_str(char *ip_buf, size_t buf_len)
{
    esp_netif_ip_info_t ip_info;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey(isApMode ? "WIFI_AP_DEF" : "WIFI_STA_DEF");

    if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
        esp_ip4addr_ntoa(&ip_info.ip, ip_buf, buf_len);
    } else {
        strncpy(ip_buf, "0.0.0.0", buf_len);
    }
}

void init_wifi(void)
{
    // 1. Create the FreeRTOS event group
    s_wifi_event_group = xEventGroupCreate();

    // 2. Initialize the network interface (LwIP) and the default event loop
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // Create the default netif handles for both modes (needed in memory up front)
    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    (void)sta_netif;
    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();

    // Initialize Wi-Fi with the default configuration
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // 3. Register our event handler for Wi-Fi and IP events
    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, &instance_got_ip));

    // 4. Read saved credentials from NVS
    char nvs_ssid[33] = {0};
    char nvs_pass[65] = {0};
    bool has_nvs_credentials = false;
    nvs_handle_t wifi_nvs_handle;

    if (nvs_open("wifi-config", NVS_READONLY, &wifi_nvs_handle) == ESP_OK) {
        size_t size = sizeof(nvs_ssid);
        if (nvs_get_str(wifi_nvs_handle, "ssid", nvs_ssid, &size) == ESP_OK && strlen(nvs_ssid) > 0) {
            size = sizeof(nvs_pass);
            nvs_get_str(wifi_nvs_handle, "pass", nvs_pass, &size);
            has_nvs_credentials = true;
        }
        nvs_close(wifi_nvs_handle);
    }

    bool wifi_connected = false;

    // 5. STATION MODE (STA) — Приоритет 1: настройки из NVS (веб-меню)
    if (has_nvs_credentials) {
        wifi_connected = try_connect_sta(nvs_ssid, nvs_pass, "NVS");
    }

    // Приоритет 2: встроенные учётные данные по умолчанию из .env (если NVS не задан или не подключился)
    if (!wifi_connected && strlen(kDefaultWifiSsid) > 0) {
        if (has_nvs_credentials &&
            strcmp(nvs_ssid, kDefaultWifiSsid) == 0 &&
            strcmp(nvs_pass, kDefaultWifiPass) == 0) {
            ESP_LOGI(WIFI_TAG, "Default Wi-Fi credentials match NVS, skipping duplicate attempt.");
        } else {
            wifi_connected = try_connect_sta(kDefaultWifiSsid, kDefaultWifiPass, "default");
        }
    }

    // 6. ACCESS POINT MODE (AP) — Приоритет 3: резервная точка доступа
    if (!wifi_connected) {
        ESP_LOGI(WIFI_TAG, "Starting Fallback AP Mode...");

        s_ignore_disconnect = true;
        esp_wifi_stop();
        s_ignore_disconnect = false;

        wifi_config_t wifi_ap_config = {};
        snprintf((char *)wifi_ap_config.ap.ssid, sizeof(wifi_ap_config.ap.ssid), "%s", ap_ssid);
        snprintf((char *)wifi_ap_config.ap.password, sizeof(wifi_ap_config.ap.password), "%s", ap_password);
        wifi_ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
        wifi_ap_config.ap.max_connection = 4;

        if (strlen((char *)wifi_ap_config.ap.password) == 0) {
            wifi_ap_config.ap.authmode = WIFI_AUTH_OPEN;
        }

        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_ap_config));
        ESP_ERROR_CHECK(esp_wifi_start());

        esp_netif_ip_info_t ip_info;
        esp_netif_get_ip_info(ap_netif, &ip_info);
        ESP_LOGI(WIFI_TAG, "AP Started successfully. IP: " IPSTR, IP2STR(&ip_info.ip));

        isApMode = true;
        status_led_set(LED_WIFI_AP);
    }

    // 7. mDNS INITIALIZATION
    esp_err_t mdns_err = mdns_init();
    if (mdns_err == ESP_OK) {
        mdns_hostname_set(CONFIG_CC_MDNS_HOSTNAME);
        mdns_instance_name_set("ESP32-S3 CC253x/4x Flasher web console");
    } else {
        ESP_LOGW(WIFI_TAG, "mDNS init failed (%s) - device still reachable by IP.", esp_err_to_name(mdns_err));
    }
}
