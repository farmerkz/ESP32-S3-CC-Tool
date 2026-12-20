/*
 * ESP32-S3-CC-Tool — Реализация статусного RGB-светодиода WS2812 (GPIO48)
 * Использует espressif/led_strip (RMT v2) с синхронным тактированием от APB
 * (учёт errata ESP32-S3 RMT-176 и RMT-897).
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#include "status_led.h"
#include "sdkconfig.h"

#if CONFIG_CC_STATUS_LED_ENABLE

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "led_strip.h"

static const char *TAG = "status_led";
static led_strip_handle_t s_led_strip = nullptr;
static SemaphoreHandle_t s_led_mutex = nullptr;

// Масштабирует канал 0..255 с учётом заданной яркости, сохраняя ненулевой канал >= 1
static uint8_t scale_channel(uint8_t value, uint8_t brightness)
{
    if (value == 0) {
        return 0;
    }
    uint32_t scaled = ((uint32_t)value * (uint32_t)brightness) / 255U;
    return (scaled == 0U) ? 1U : (uint8_t)scaled;
}

void status_led_init(void)
{
    if (s_led_mutex == nullptr) {
        s_led_mutex = xSemaphoreCreateMutex();
    }

    led_strip_config_t strip_config = {};
    strip_config.strip_gpio_num = CONFIG_CC_STATUS_LED_GPIO;
    strip_config.max_leds = 1;
    strip_config.led_model = LED_MODEL_WS2812;
    strip_config.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    strip_config.flags.invert_out = false;

    led_strip_rmt_config_t rmt_config = {};
    // Синхронное тактирование от APB (80 МГц) вместо асинхронного источника —
    // обход кремниевой errata ESP32-S3 RMT-897; RMT-176 закрыт драйвером RMT v2.
    rmt_config.clk_src = RMT_CLK_SRC_APB;
    rmt_config.resolution_hz = 10 * 1000 * 1000; // 10 МГц (шаг 100 нс для WS2812)
    rmt_config.mem_block_symbols = 64;
    rmt_config.flags.with_dma = false;

    esp_err_t err = led_strip_new_rmt_device(&strip_config, &rmt_config, &s_led_strip);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Не удалось инициализировать WS2812 на GPIO%d: %s",
                 CONFIG_CC_STATUS_LED_GPIO, esp_err_to_name(err));
        s_led_strip = nullptr;
        return;
    }

    ESP_LOGI(TAG, "Статусный WS2812 LED инициализирован на GPIO%d (яркость %d/255)",
             CONFIG_CC_STATUS_LED_GPIO, CONFIG_CC_STATUS_LED_BRIGHTNESS);
    status_led_set(LED_BOOT);
}

void status_led_set(StatusLedState state)
{
    if (s_led_strip == nullptr) {
        return;
    }

    uint8_t r = 0, g = 0, b = 0;
    switch (state) {
        case LED_BOOT:      r = 255; g = 160; b = 0;   break; // Янтарный
        case LED_WIFI_AP:   r = 160; g = 0;   b = 255; break; // Фиолетовый
        case LED_NO_TARGET: r = 255; g = 0;   b = 0;   break; // Красный
        case LED_TARGET_OK: r = 0;   g = 255; b = 0;   break; // Зелёный
        case LED_BUSY:      r = 0;   g = 100; b = 255; break; // Синий
        case LED_ERROR:     r = 255; g = 0;   b = 0;   break; // Красный
    }

    const uint8_t br = (uint8_t)CONFIG_CC_STATUS_LED_BRIGHTNESS;
    r = scale_channel(r, br);
    g = scale_channel(g, br);
    b = scale_channel(b, br);

    if (s_led_mutex && xSemaphoreTake(s_led_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        led_strip_set_pixel(s_led_strip, 0, r, g, b);
        led_strip_refresh(s_led_strip);
        xSemaphoreGive(s_led_mutex);
    }
}

#else // !CONFIG_CC_STATUS_LED_ENABLE

void status_led_init(void) {}
void status_led_set(StatusLedState state) { (void)state; }

#endif
