/*
 * ESP32-S3-CC-Tool — Хранилище образов прошивки и дампа в PSRAM
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#include "image_store.h"

#include <algorithm>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "image_store";

namespace {

SemaphoreHandle_t s_store_mutex = nullptr;

// Два независимых буфера в 2 МБ QSPI PSRAM: для прошивки и для дампа
uint8_t *s_fw_buf = nullptr;
uint8_t *s_dump_buf = nullptr;

bool s_fw_valid = false;
size_t s_fw_size = 0;
FirmwareFormat s_fw_format = FirmwareFormat::AUTO;
bool s_fw_uploading = false;
FirmwareStreamDecoder s_decoder;

bool s_dump_valid = false;
size_t s_dump_size = 0;
size_t s_dump_capacity = 0;

class StoreLock {
    bool _locked = false;
public:
    explicit StoreLock(TickType_t timeout = pdMS_TO_TICKS(500)) {
        if (s_store_mutex) {
            _locked = (xSemaphoreTake(s_store_mutex, timeout) == pdTRUE);
        }
    }
    ~StoreLock() {
        if (_locked && s_store_mutex) {
            xSemaphoreGive(s_store_mutex);
        }
    }
    bool locked() const { return _locked; }
};

} // namespace

bool initImageStore(void) {
    if (!s_store_mutex) {
        s_store_mutex = xSemaphoreCreateMutex();
        if (!s_store_mutex) {
            ESP_LOGE(TAG, "Не удалось создать мьютекс PSRAM-хранилища");
            return false;
        }
    }

    if (!s_fw_buf) {
        s_fw_buf = static_cast<uint8_t *>(
            heap_caps_malloc(IMAGE_STORE_MAX_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (!s_dump_buf) {
        s_dump_buf = static_cast<uint8_t *>(
            heap_caps_malloc(IMAGE_STORE_MAX_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }

    if (!s_fw_buf || !s_dump_buf) {
        ESP_LOGE(TAG, "Не удалось выделить буферы 2x256 КБ в PSRAM (fw=%p, dump=%p)",
                 s_fw_buf, s_dump_buf);
        return false;
    }

    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "PSRAM-буферы инициализированы: FW=%u КБ, Dump=%u КБ (свободно PSRAM: %zu КБ)",
             static_cast<unsigned>(IMAGE_STORE_MAX_SIZE / 1024),
             static_cast<unsigned>(IMAGE_STORE_MAX_SIZE / 1024),
             free_psram / 1024);
    return true;
}

bool imageStoreUploadBegin(FirmwareFormat fmt) {
    StoreLock lock;
    if (!lock.locked() || !s_fw_buf) return false;

    s_fw_valid = false;
    s_fw_size = 0;
    s_fw_format = FirmwareFormat::AUTO;
    s_fw_uploading = true;
    s_decoder.begin(s_fw_buf, IMAGE_STORE_MAX_SIZE, fmt);
    return true;
}

bool imageStoreUploadWrite(const uint8_t *dram_data, size_t len) {
    StoreLock lock;
    if (!lock.locked() || !s_fw_uploading || !s_fw_buf) return false;
    return s_decoder.feed(dram_data, len);
}

bool imageStoreUploadFinish(void) {
    StoreLock lock;
    if (!lock.locked() || !s_fw_uploading || !s_fw_buf) return false;

    s_fw_uploading = false;
    if (!s_decoder.finish()) {
        s_fw_valid = false;
        s_fw_size = 0;
        s_fw_format = FirmwareFormat::AUTO;
        return false;
    }

    s_fw_size = s_decoder.imageSize();
    s_fw_format = s_decoder.detectedFormat();
    s_fw_valid = (s_fw_size > 0 && s_fw_size <= IMAGE_STORE_MAX_SIZE);
    return s_fw_valid;
}

void imageStoreUploadAbort(void) {
    StoreLock lock;
    if (!lock.locked()) return;

    s_fw_uploading = false;
    s_fw_valid = false;
    s_fw_size = 0;
    s_fw_format = FirmwareFormat::AUTO;
}

const char *imageStoreUploadLastError(void) {
    return s_decoder.lastError();
}

bool imageStoreHasFirmware(void) {
    StoreLock lock;
    if (!lock.locked()) return false;
    return s_fw_valid && !s_fw_uploading && s_fw_size > 0;
}

size_t imageStoreGetFirmwareSize(void) {
    StoreLock lock;
    if (!lock.locked() || !s_fw_valid) return 0;
    return s_fw_size;
}

const char *imageStoreGetFirmwareFormatStr(void) {
    StoreLock lock;
    if (!lock.locked() || !s_fw_valid) return "none";
    if (s_fw_format == FirmwareFormat::HEX) return "hex";
    if (s_fw_format == FirmwareFormat::BIN) return "bin";
    return "none";
}

size_t imageStoreReadFirmware(size_t offset, uint8_t *dram_dst, size_t len) {
    if (!dram_dst || len == 0) return 0;
    StoreLock lock;
    if (!lock.locked() || !s_fw_valid || !s_fw_buf || offset >= s_fw_size) return 0;

    size_t to_copy = std::min(len, s_fw_size - offset);
    std::memcpy(dram_dst, s_fw_buf + offset, to_copy);
    return to_copy;
}

bool imageStoreBeginDump(size_t expected_size) {
    if (expected_size == 0 || expected_size > IMAGE_STORE_MAX_SIZE) return false;
    StoreLock lock;
    if (!lock.locked() || !s_dump_buf) return false;

    s_dump_valid = false;
    s_dump_size = 0;
    s_dump_capacity = expected_size;
    return true;
}

bool imageStoreWriteDump(size_t offset, const uint8_t *dram_src, size_t len) {
    if (!dram_src) return false;
    if (len == 0) return true;
    StoreLock lock;
    if (!lock.locked() || !s_dump_buf || s_dump_capacity == 0) return false;
    if (offset > s_dump_capacity || len > (s_dump_capacity - offset)) return false;

    std::memcpy(s_dump_buf + offset, dram_src, len);
    return true;
}

bool imageStoreCommitDump(size_t final_size) {
    if (final_size == 0 || final_size > IMAGE_STORE_MAX_SIZE) return false;
    StoreLock lock;
    if (!lock.locked() || !s_dump_buf || final_size > s_dump_capacity) return false;

    s_dump_size = final_size;
    s_dump_valid = true;
    return true;
}

void imageStoreAbortDump(void) {
    StoreLock lock;
    if (!lock.locked()) return;

    s_dump_valid = false;
    s_dump_size = 0;
    s_dump_capacity = 0;
}

bool imageStoreHasDump(void) {
    StoreLock lock;
    if (!lock.locked()) return false;
    return s_dump_valid && s_dump_size > 0;
}

size_t imageStoreGetDumpSize(void) {
    StoreLock lock;
    if (!lock.locked() || !s_dump_valid) return 0;
    return s_dump_size;
}

size_t imageStoreReadDump(size_t offset, uint8_t *dram_dst, size_t len) {
    if (!dram_dst || len == 0) return 0;
    StoreLock lock;
    if (!lock.locked() || !s_dump_valid || !s_dump_buf || offset >= s_dump_size) return 0;

    size_t to_copy = std::min(len, s_dump_size - offset);
    std::memcpy(dram_dst, s_dump_buf + offset, to_copy);
    return to_copy;
}
