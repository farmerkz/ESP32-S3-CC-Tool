/*
 * ESP32-S3-CC-Tool — Драйвер статусного RGB-светодиода WS2812 (GPIO48)
 * Индикация состояний выполнена по конвенции TI CC-Debugger (SWRU197H).
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#pragma once

enum StatusLedState {
    LED_BOOT = 0,   // Жёлтый/янтарный: загрузка и инициализация системы
    LED_WIFI_AP,    // Фиолетовый: активна точка доступа (Fallback AP)
    LED_NO_TARGET,  // Красный: целевой чип CC253x/CC254x не обнаружен или ошибка шины
    LED_TARGET_OK,  // Зелёный: целевой чип обнаружен и готов к работе
    LED_BUSY,       // Синий: идёт чтение, прошивка, стирание или верификация
    LED_ERROR       // Красный: ошибка операции
};

// Инициализирует RMT v2 и WS2812 (если включено в Kconfig).
void status_led_init(void);

// Устанавливает текущее состояние статусного светодиода (потокобезопасно).
void status_led_set(StatusLedState state);
