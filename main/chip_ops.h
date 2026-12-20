/*
 * ESP32-S3-CC-Tool — Управление операциями с чипом (Dump/Flash/Verify/Lock/Erase)
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#pragma once

#include <string>
#include <cstdint>
#include <stddef.h>
#include "freertos/FreeRTOS.h"

// Инициализирует контроллер (создаёт мьютексы status_mutex и cc_bus_mutex)
void initChipOps();
void initFlasherController(); // Псевдоним для обратной совместимости

// Потокобезопасный захват/освобождение шины CC Debug для HTTP-обработчиков и задач
bool ccBusTryLock(TickType_t timeout = pdMS_TO_TICKS(500));
void ccBusUnlock();

/**
 * @brief Потокобезопасно формирует JSON текущего статуса с экранированием строк
 * @param dest_buf Целевой буфер
 * @param max_len Максимальный размер буфера
 */
void getStatusJSON(char* dest_buf, size_t max_len);
bool isSystemBusy();

// Атомарный захват и освобождение флага занятости системы (используется в т.ч. для OTA)
bool tryAcquireSystemBusy();
void releaseSystemBusy();

// Запуск фоновых задач на Core 1 (xTaskCreatePinnedToCore)
// Возвращает true при успешном запуске, false если система уже занята
bool startDumpTask();
bool startFlashTask(bool preserve_secondary_mac = true);
bool startVerifyTask();

// Синхронные операции с шиной
void actionLockChip(void (*onSuccess)());
bool actionEraseChip();
