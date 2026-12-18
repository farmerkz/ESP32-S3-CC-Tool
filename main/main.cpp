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

// --- STANDARD INCLUDES ---
#include <cstdio>
#include <cstdint>

// --- ESP-IDF FRAMEWORK ---
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "nvs_flash.h"

// --- PROJECT MODULES ---
#include "board_pins.h"
#include "status_led.h"
#include "image_store.h"
#include "wifi_manager.h"
#include "web_server.h"
#include "cc_lowlevel.h"
#include "chip_ops.h"

static const char *TAG = "main";

// --- АППАРАТНАЯ КОНФИГУРАЦИЯ (ESP32-S3-SuperMini) ---
// Значения по умолчанию задаются в menuconfig (Kconfig.projbuild) и могут
// переопределяться в NVS через /api/save_pins.
uint8_t PIN_CC_CLK  = CONFIG_CC_PIN_DC;
uint8_t PIN_CC_DATA = CONFIG_CC_PIN_DD;
uint8_t PIN_CC_RST  = CONFIG_CC_PIN_RESET;

// Загружает пины из NVS ("pins-config") и проверяет их безопасность для ESP32-S3-SuperMini.
static void load_pin_config(void)
{
    nvs_handle_t pins_nvs_handle;
    if (nvs_open("pins-config", NVS_READONLY, &pins_nvs_handle) != ESP_OK) {
        return;
    }

    uint8_t clk  = PIN_CC_CLK;
    uint8_t data = PIN_CC_DATA;
    uint8_t rst  = PIN_CC_RST;

    nvs_get_u8(pins_nvs_handle, "clk",  &clk);
    nvs_get_u8(pins_nvs_handle, "data", &data);
    nvs_get_u8(pins_nvs_handle, "rst",  &rst);
    nvs_close(pins_nvs_handle);

    if (!are_valid_cc_pins(clk, data, rst)) {
        ESP_LOGW(TAG, "В NVS обнаружены небезопасные пины (%d/%d/%d) — возврат к настройкам Kconfig (%d/%d/%d)",
                 clk, data, rst, PIN_CC_CLK, PIN_CC_DATA, PIN_CC_RST);
        return;
    }

    PIN_CC_CLK  = clk;
    PIN_CC_DATA = data;
    PIN_CC_RST  = rst;

    ESP_LOGI(TAG, "Загружена конфигурация пинов из NVS: DC=%d, DD=%d, RESET=%d",
             PIN_CC_CLK, PIN_CC_DATA, PIN_CC_RST);
}

// Проверяет, запущена ли текущая прошивка из OTA-слота в состоянии ожидания подтверждения (Rollback)
static bool is_ota_pending_verify(const esp_partition_t **out_running = nullptr)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (out_running) {
        *out_running = running;
    }
    if (!running) {
        return false;
    }
    esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        return (ota_state == ESP_OTA_IMG_PENDING_VERIFY);
    }
    return false;
}

// ESP-IDF entry point
extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "Запуск ESP32-S3 CC-Tool (чистый ESP-IDF)...");

    // 1. Статусный WS2812 LED и примитивы синхронизации контроллера
    status_led_init();
    initChipOps();

    // 2. NVS (Wi-Fi и пользовательские пины)
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 3. Инициализация буферов прошивки и дампа в PSRAM (2 x 256 КБ)
    if (!initImageStore()) {
        ESP_LOGE(TAG, "Ошибка инициализации буферов PSRAM! Остановка загрузки.");
        status_led_set(LED_ERROR);
        if (is_ota_pending_verify()) {
            ESP_LOGE(TAG, "OTA-прошивка не прошла самопроверку PSRAM — откат на предыдущий слот!");
            esp_ota_mark_app_invalid_rollback_and_reboot();
        }
        return;
    }

    // 4. Загрузка пинов из NVS (или Kconfig по умолчанию)
    load_pin_config();

    // 5. Запуск Wi-Fi (STA -> таймаут -> Fallback AP + mDNS на Core 0)
    init_wifi();

    // 6. Инициализация шины CC Debug и проверка целевого чипа
    uint16_t id = 0;
    if (ccBusTryLock(pdMS_TO_TICKS(2000))) {
        id = cc.begin(PIN_CC_CLK, PIN_CC_DATA, PIN_CC_RST);
        ccBusUnlock();
    }

    if (id == 0x0000 || id == 0xFFFF || !cc.ok()) {
        ESP_LOGW(TAG, "Целевой чип CC253x/CC254x не обнаружен (ID: 0x%04X)", id);
        status_led_set(LED_NO_TARGET);
    } else {
        ESP_LOGI(TAG, "Целевой чип подключён. Chip ID: 0x%04X", id);
        status_led_set(LED_TARGET_OK);
    }

    // 7. Запуск HTTP веб-сервера (Core 0)
    httpd_handle_t server = start_webserver();

    if (server != NULL) {
        ESP_LOGI(TAG, "Веб-сервер успешно запущен!");
        const esp_partition_t *running = nullptr;
        if (is_ota_pending_verify(&running)) {
            esp_err_t ota_err = esp_ota_mark_app_valid_cancel_rollback();
            if (ota_err == ESP_OK) {
                ESP_LOGI(TAG, "OTA-прошивка подтверждена (слот: %s), откат отменён",
                         running ? running->label : "unknown");
            } else {
                ESP_LOGW(TAG, "Не удалось подтвердить OTA-слот: %s", esp_err_to_name(ota_err));
            }
        }
    } else {
        ESP_LOGE(TAG, "Не удалось запустить HTTP веб-сервер!");
        status_led_set(LED_ERROR);
        if (is_ota_pending_verify()) {
            ESP_LOGE(TAG, "OTA-прошивка не запустила веб-сервер — откат на предыдущий слот!");
            esp_ota_mark_app_invalid_rollback_and_reboot();
        }
    }
}
