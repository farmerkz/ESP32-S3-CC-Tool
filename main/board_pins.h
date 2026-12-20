/*
 * ESP32-S3-CC-Tool — Валидация безопасных пинов платы ESP32-S3-SuperMini
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#pragma once

#include "sdkconfig.h"

// Проверяет, относится ли GPIO к безопасным краевым (кастеллированным) контактам
// платы ESP32-S3-SuperMini.
// Исключены:
// - GPIO0 (кнопка BOOT, strapping), GPIO3 (JTAG strapping),
// - GPIO19/20 (нативный USB-C USB_SERIAL_JTAG),
// - GPIO26..32 (внутренние QSPI Flash/PSRAM на ESP32-S3FH4R2),
// - GPIO43/44 (UART0 ROM boot-логи),
// - GPIO45 (VDD_SPI strapping — подтяжка в 1 переводит флеш на 1.8 В -> кирпич!),
// - GPIO46 (ROM strapping), GPIO48 (WS2812 RGB LED).
constexpr bool is_safe_castellated_gpio(int pin)
{
    switch (pin) {
        case 1:
        case 2:
        case 4:
        case 5:
        case 6:
        case 7:
        case 8:
        case 9:
        case 10:
        case 11: // Внимание: GPIO11..13 используют ADC2 (недоступен при Wi-Fi), но безопасны как цифровые
        case 12:
        case 13:
            return true;
        default:
            return false;
    }
}

// Проверяет безопасные нижние контактные площадки ESP32-S3-SuperMini
// (доступны при пайке на плату или проводами, без strapping/Flash/USB/LED).
constexpr bool is_safe_extended_gpio(int pin)
{
    switch (pin) {
        case 14:
        case 15:
        case 16:
        case 17:
        case 18:
        case 21:
        case 33:
        case 34:
        case 35:
        case 36:
        case 37:
        case 38:
        case 39:
        case 40:
        case 41:
        case 42:
        case 47:
            return true;
        default:
            return false;
    }
}

// Общая проверка пригодности GPIO для линий CC Debug (DC, DD, RESET_N).
constexpr bool is_safe_cc_gpio(int pin)
{
    return is_safe_castellated_gpio(pin) || is_safe_extended_gpio(pin);
}

// Проверка тройки пинов: все безопасны и не пересекаются между собой.
constexpr bool are_valid_cc_pins(int dc, int dd, int rst)
{
    return is_safe_cc_gpio(dc) &&
           is_safe_cc_gpio(dd) &&
           is_safe_cc_gpio(rst) &&
           (dc != dd) && (dc != rst) && (dd != rst);
}

// Проверка конфигурации из menuconfig на этапе компиляции.
static_assert(
    are_valid_cc_pins(CONFIG_CC_PIN_DC, CONFIG_CC_PIN_DD, CONFIG_CC_PIN_RESET),
    "Недопустимые или совпадающие GPIO для CC Debug (DC/DD/RESET) в menuconfig! "
    "Запрещены: 0, 3, 19-20, 26-32, 43-46, 48."
);
