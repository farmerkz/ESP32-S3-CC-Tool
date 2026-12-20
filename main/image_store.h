/*
 * ESP32-S3-CC-Tool — Хранилище образов прошивки и дампа в PSRAM
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include "ihex_decoder.h"

// Максимальный размер Flash чипов CC2530/CC2531/CC254x — 256 КБ
static constexpr size_t IMAGE_STORE_MAX_SIZE       = 256 * 1024;
// Максимальный размер HTTP-тела при потоковой загрузке (.hex может быть ~3x больше .bin)
static constexpr size_t IMAGE_STORE_MAX_UPLOAD_LEN = 1024 * 1024;

// Выделяет два раздельных буфера по 256 КБ в QSPI PSRAM (под прошивку и дамп).
bool initImageStore(void);

// --- Потоковая загрузка прошивки (.bin / .hex) в PSRAM ---
bool imageStoreUploadBegin(FirmwareFormat fmt = FirmwareFormat::AUTO);
bool imageStoreUploadWrite(const uint8_t *dram_data, size_t len);
bool imageStoreUploadFinish(void);
void imageStoreUploadAbort(void);
const char *imageStoreUploadLastError(void);

// --- Чтение загруженной прошивки (копирование в DRAM для защиты от CACHE-126) ---
bool imageStoreHasFirmware(void);
size_t imageStoreGetFirmwareSize(void);
const char *imageStoreGetFirmwareFormatStr(void);
size_t imageStoreReadFirmware(size_t offset, uint8_t *dram_dst, size_t len);

// --- Буфер дампа Flash (256 КБ в PSRAM) ---
bool imageStoreBeginDump(size_t expected_size);
bool imageStoreWriteDump(size_t offset, const uint8_t *dram_src, size_t len);
bool imageStoreCommitDump(size_t final_size);
void imageStoreAbortDump(void);
bool imageStoreHasDump(void);
size_t imageStoreGetDumpSize(void);
size_t imageStoreReadDump(size_t offset, uint8_t *dram_dst, size_t len);
