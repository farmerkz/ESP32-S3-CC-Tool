/*
 * ESP32-S3-CC-Tool — Операции чтения, прошивки, верификации и блокировки CC253x/CC254x
 * Адаптировано для двухъядерного ESP32-S3: фоновые задачи привязаны к Core 1,
 * доступ к шине защищён cc_bus_mutex, реализовано сохранение Secondary IEEE MAC (Вариант B).
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#include "chip_ops.h"
#include "cc_lowlevel.h"
#include "image_store.h"
#include "status_led.h"

#include <algorithm>
#include <stdio.h>
#include <string>
#include <cstring>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "chip_ops";

// --- КОНФИГУРАЦИЯ ---
static constexpr uint32_t CHUNK_SIZE = 1024;
static constexpr BaseType_t CC_TASK_CORE = 1; // Выделяем Core 1 под шину CC Debug

// --- ВНУТРЕННИЕ ПРИМИТИВЫ СИНХРОНИЗАЦИИ И СОСТОЯНИЯ ---
static SemaphoreHandle_t status_mutex = nullptr;
static SemaphoreHandle_t cc_bus_mutex = nullptr;
static bool isBusy = false;
static int globalPercent = 0;
static std::string globalStatusMsg = "System ready.";

// Состояние сохранённого Secondary IEEE MAC для последующей верификации
static bool g_preserved_sec_mac_active = false;
static uint32_t g_preserved_sec_mac_addr = 0;
static uint8_t g_preserved_sec_mac[8] = {0};

// --- ВСПОМОГАТЕЛЬНЫЕ КЛАССЫ И ФУНКЦИИ ---

// RAII-обёртка для автоматического освобождения шины CC Debug
class BusLockGuard {
    bool _locked = false;
public:
    explicit BusLockGuard(TickType_t timeout = pdMS_TO_TICKS(2000)) {
        _locked = ccBusTryLock(timeout);
    }
    ~BusLockGuard() {
        if (_locked) ccBusUnlock();
    }
    bool locked() const { return _locked; }
};

static std::string addrStr(uint32_t addr) {
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%04X", (unsigned int)addr);
    return std::string(buf);
}

static void updateStatus(const std::string& msg, int pct = -1) {
    if (status_mutex && xSemaphoreTake(status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        globalStatusMsg = msg;
        if (pct >= 0) globalPercent = pct;
        xSemaphoreGive(status_mutex);
    }
}

static void setBusyState(bool busy) {
    if (status_mutex && xSemaphoreTake(status_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        isBusy = busy;
        xSemaphoreGive(status_mutex);
    } else {
        isBusy = busy;
    }
}

// Атомарная проверка и захват флага занятости (исключает TOCTOU-гонку)
static bool tryAcquireBusy() {
    if (!status_mutex) return false;
    bool acquired = false;
    if (xSemaphoreTake(status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (!isBusy) {
            isBusy = true;
            acquired = true;
        }
        xSemaphoreGive(status_mutex);
    }
    return acquired;
}

static void setPreservedSecMacState(bool active, uint32_t addr, const uint8_t mac[8]) {
    if (status_mutex && xSemaphoreTake(status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        g_preserved_sec_mac_active = active;
        g_preserved_sec_mac_addr = addr;
        if (active && mac != nullptr) {
            std::memcpy(g_preserved_sec_mac, mac, 8);
        } else {
            std::memset(g_preserved_sec_mac, 0xFF, 8);
        }
        xSemaphoreGive(status_mutex);
    }
}

static void getPreservedSecMacState(bool& active, uint32_t& addr, uint8_t mac[8]) {
    active = false;
    addr = 0;
    if (status_mutex && xSemaphoreTake(status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        active = g_preserved_sec_mac_active;
        addr = g_preserved_sec_mac_addr;
        if (active) {
            std::memcpy(mac, g_preserved_sec_mac, 8);
        }
        xSemaphoreGive(status_mutex);
    }
}

static std::string escapeJsonString(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char hex[7];
                    snprintf(hex, sizeof(hex), "\\u%04x", c);
                    out += hex;
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    return out;
}

static void reportMismatch(uint32_t baseAddr, const uint8_t* expected, const uint8_t* actual, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (expected[i] != actual[i]) {
            char buf[128];
            snprintf(buf, sizeof(buf), "Error: Mismatch @ %s (Exp:%02X Act:%02X)",
                     addrStr(baseAddr + (uint32_t)i).c_str(), expected[i], actual[i]);
            updateStatus(buf);
            return;
        }
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "Error: Verify Fail @ %s", addrStr(baseAddr).c_str());
    updateStatus(buf);
}

// Сравнивает блок Flash с образом, учитывая сохранённый Secondary IEEE MAC в [sec_addr, sec_addr + 8)
static bool verifyChunkAgainstFile(uint32_t baseAddr,
                                   const uint8_t* fileBuf,
                                   const uint8_t* chipBuf,
                                   size_t len,
                                   bool secActive,
                                   uint32_t secAddr,
                                   const uint8_t secMac[8])
{
    if (!secActive || secAddr == 0 ||
        (baseAddr + len) <= secAddr ||
        baseAddr >= (secAddr + 8UL)) {
        if (std::memcmp(fileBuf, chipBuf, len) != 0) {
            reportMismatch(baseAddr, fileBuf, chipBuf, len);
            return false;
        }
        return true;
    }

    uint8_t expectedBuf[CHUNK_SIZE];
    std::memcpy(expectedBuf, fileBuf, len);

    for (size_t i = 0; i < len; i++) {
        uint32_t addr = baseAddr + (uint32_t)i;
        if (addr >= secAddr && addr < (secAddr + 8UL) && expectedBuf[i] == 0xFF) {
            expectedBuf[i] = secMac[addr - secAddr];
        }
    }

    if (std::memcmp(expectedBuf, chipBuf, len) != 0) {
        reportMismatch(baseAddr, expectedBuf, chipBuf, len);
        return false;
    }
    return true;
}

// --- РЕАЛИЗАЦИЯ ФОНОВЫХ ЗАДАЧ (CORE 1) ---

static void task_Dump(void * parameter) {
    (void)parameter;
    bool ok = false;

    {
        BusLockGuard busLock;
        if (!busLock.locked()) {
            updateStatus("Error: CC Debug bus busy", 0);
            status_led_set(LED_ERROR);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        status_led_set(LED_BUSY);
        updateStatus("BUSY: Init Debug-Mode...", 0);
        cc.enable_cc_debug();
        if (cc.clock_init() != 0) {
            updateStatus("Error: Chip not responding");
            status_led_set(LED_NO_TARGET);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        updateStatus("BUSY: Detecting Chip...", 0);
        auto [chip, ver, flash, sram, usb] = cc.read_chip_info();
        if (chip == 0 || flash == 0) {
            updateStatus("Error: Chip not identified");
            status_led_set(LED_NO_TARGET);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }
        uint32_t size = (uint32_t)flash * 1024UL;
        if (size == 0 || size > IMAGE_STORE_MAX_SIZE) {
            updateStatus("Error: Unsupported Flash size (" + std::to_string(size) + " bytes)");
            status_led_set(LED_ERROR);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        if (!imageStoreBeginDump(size)) {
            updateStatus("Error: PSRAM Dump Buffer Fail");
            status_led_set(LED_ERROR);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        uint8_t buffer[CHUNK_SIZE];
        uint32_t addr = 0;

        // Фаза 1: чтение Flash в буфер PSRAM
        updateStatus("BUSY: [1/2] Reading Flash...", 0);
        vTaskDelay(pdMS_TO_TICKS(500));

        while (addr < size) {
            uint32_t remaining = size - addr;
            uint16_t len = (remaining < CHUNK_SIZE) ? (uint16_t)remaining : (uint16_t)CHUNK_SIZE;

            uint8_t res = cc.read_code_memory(addr, len, buffer);
            if (res != 0) {
                imageStoreAbortDump();
                updateStatus("Error: Read failed @ " + addrStr(addr) + " (" + esp_err_to_name(cc.get_last_error()) + ")");
                status_led_set(LED_ERROR);
                setBusyState(false);
                vTaskDelete(NULL);
                return;
            }

            if (!imageStoreWriteDump(addr, buffer, len)) {
                imageStoreAbortDump();
                updateStatus("Error: PSRAM Dump Write Fail");
                status_led_set(LED_ERROR);
                setBusyState(false);
                vTaskDelete(NULL);
                return;
            }

            addr += len;
            if (addr % 2048 == 0) {
                updateStatus("BUSY: [1/2] Reading @ " + addrStr(addr), (int)((addr * 50ULL) / size));
            }
            vTaskDelay(pdMS_TO_TICKS(1));
        }

        if (!imageStoreCommitDump(size)) {
            imageStoreAbortDump();
            updateStatus("Error: PSRAM Dump Commit Fail");
            status_led_set(LED_ERROR);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        // Фаза 2: контрольная сверка дампа из PSRAM
        updateStatus("BUSY: [2/2] Verifying...", 50);
        vTaskDelay(pdMS_TO_TICKS(500));

        addr = 0;
        uint8_t fileBuf[CHUNK_SIZE];
        bool mismatch = false;

        while (addr < size) {
            uint32_t remaining = size - addr;
            uint16_t len = (remaining < CHUNK_SIZE) ? (uint16_t)remaining : (uint16_t)CHUNK_SIZE;

            uint8_t res = cc.read_code_memory(addr, len, buffer);
            if (res != 0) {
                mismatch = true;
                updateStatus("Error: Read failed @ " + addrStr(addr) + " (" + esp_err_to_name(cc.get_last_error()) + ")");
                break;
            }

            size_t readLen = imageStoreReadDump(addr, fileBuf, len);
            if (readLen != len) {
                mismatch = true;
                updateStatus("Error: PSRAM Dump Read Fail");
                break;
            }

            if (std::memcmp(buffer, fileBuf, readLen) != 0) {
                mismatch = true;
                reportMismatch(addr, fileBuf, buffer, readLen);
                break;
            }

            addr += (uint32_t)readLen;
            if (addr % 2048 == 0) {
                updateStatus("BUSY: [2/2] Verifying @ " + addrStr(addr), 50 + (int)((addr * 50ULL) / size));
            }
            vTaskDelay(pdMS_TO_TICKS(1));
        }

        if (!mismatch) {
            updateStatus("DUMP_READY", 100);
            ok = true;
        } else {
            imageStoreAbortDump();
        }
    }

    status_led_set(ok ? LED_TARGET_OK : LED_ERROR);
    setBusyState(false);
    vTaskDelete(NULL);
}

static void task_Flash(void * parameter) {
    const bool preserve_secondary_mac = (reinterpret_cast<uintptr_t>(parameter) != 0);
    setPreservedSecMacState(false, 0, nullptr);

    bool error = false;

    {
        BusLockGuard busLock;
        if (!busLock.locked()) {
            updateStatus("Error: CC Debug bus busy", 0);
            status_led_set(LED_ERROR);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        status_led_set(LED_BUSY);
        updateStatus("BUSY: Init Debug-Mode...", 0);
        cc.enable_cc_debug();

        if (cc.clock_init() != 0) {
            updateStatus("Error: Clock init failed (" + std::string(esp_err_to_name(cc.get_last_error())) + ")");
            status_led_set(LED_NO_TARGET);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        updateStatus("BUSY: Preparing...", 0);

        if (!imageStoreHasFirmware()) {
            updateStatus("Error: Firmware not uploaded!");
            status_led_set(LED_ERROR);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        size_t fileSize = imageStoreGetFirmwareSize();
        uint32_t addr = 0;
        uint8_t buffer[CHUNK_SIZE];

        uint32_t sec_addr = 0;
        uint8_t saved_sec_mac[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        bool has_saved_sec_mac = false;
        bool image_defines_sec_mac = false;

        {
            auto [chip, ver, flashKB, sram, usb] = cc.read_chip_info();

            if (chip == 0 || flashKB == 0) {
                error = true;
                updateStatus("Error: Chip not identified");
            } else if (fileSize == 0) {
                error = true;
                updateStatus("Error: Empty firmware image");
            } else if (fileSize > (size_t)flashKB * 1024UL) {
                error = true;
                updateStatus("Error: File too large for detected chip (" +
                             std::to_string(fileSize) + " > " +
                             std::to_string(flashKB * 1024UL) + " bytes)");
            }

            // Вариант B: до CHIP_ERASE считываем Secondary IEEE MAC (flash_size - 24), если чип не заблокирован
            if (!error && preserve_secondary_mac) {
                sec_addr = cc.get_secondary_mac_address();
                uint8_t dbg_status = cc.get_status_byte();
                if (sec_addr > 0 && cc.ok() && (dbg_status & 0x04) == 0) {
                    if (cc.read_secondary_mac(saved_sec_mac) && !CC_interface::is_mac_erased(saved_sec_mac)) {
                        has_saved_sec_mac = true;
                        ESP_LOGI(TAG, "Сохранён Secondary IEEE MAC @ 0x%05lX перед CHIP_ERASE",
                                 (unsigned long)sec_addr);
                    }
                }
            }

            if (!error) {
                updateStatus("BUSY: Erasing Chip...");
                if (cc.erase_chip() != 0) {
                    error = true;
                    updateStatus("Error: Erase Fail!");
                }
            }

            if (!error) {
                // Фаза 1: запись прошивки из PSRAM-буфера во Flash (через DRAM-чанк buffer)
                updateStatus("BUSY: [1/2] Writing...", 0);
                vTaskDelay(pdMS_TO_TICKS(500));

                while (addr < fileSize) {
                    size_t toRead = std::min<size_t>(CHUNK_SIZE, fileSize - addr);
                    size_t len = imageStoreReadFirmware(addr, buffer, toRead);
                    if (len == 0) break;

                    // Проверяем, задаёт ли сама прошивка не-0xFF байты в области Secondary IEEE MAC
                    if (has_saved_sec_mac && sec_addr > 0 &&
                        (addr + len) > sec_addr && addr < (sec_addr + 8UL)) {
                        for (size_t i = 0; i < len; i++) {
                            uint32_t cur = addr + (uint32_t)i;
                            if (cur >= sec_addr && cur < (sec_addr + 8UL) && buffer[i] != 0xFF) {
                                image_defines_sec_mac = true;
                            }
                        }
                    }

                    if (cc.write_code_memory(addr, (int)len, buffer) != 0) {
                        error = true;
                        updateStatus("Error: Write Fail @ " + addrStr(addr));
                        break;
                    }
                    addr += (uint32_t)len;
                    if (addr % 2048 == 0) {
                        updateStatus("BUSY: [1/2] Writing @ " + addrStr(addr), (int)((addr * 50ULL) / fileSize));
                    }
                    vTaskDelay(pdMS_TO_TICKS(1));
                }
            }

            // Восстанавливаем Secondary IEEE MAC, если он был задан и не перезаписан самим образом
            if (!error && preserve_secondary_mac && has_saved_sec_mac) {
                if (!image_defines_sec_mac) {
                    updateStatus("BUSY: Restoring Secondary MAC...", 50);
                    if (cc.write_secondary_mac(saved_sec_mac)) {
                        setPreservedSecMacState(true, sec_addr, saved_sec_mac);
                        cc.read_secondary_mac(nullptr);
                        ESP_LOGI(TAG, "Secondary IEEE MAC успешно восстановлен по адресу 0x%05lX",
                                 (unsigned long)sec_addr);
                    } else {
                        error = true;
                        updateStatus("Error: Secondary MAC restore failed");
                    }
                } else {
                    ESP_LOGW(TAG, "Прошивка содержит собственный Secondary IEEE MAC; сохранённый адрес не перезаписан");
                }
            }

            if (!error) {
                // Фаза 2: верификация с учётом восстановленного Secondary IEEE MAC
                updateStatus("BUSY: [2/2] Verifying...", 50);
                vTaskDelay(pdMS_TO_TICKS(500));

                addr = 0;
                uint8_t chipBuf[CHUNK_SIZE];

                bool secActive = false;
                uint32_t verifySecAddr = 0;
                uint8_t verifySecMac[8] = {0};
                getPreservedSecMacState(secActive, verifySecAddr, verifySecMac);

                while (addr < fileSize) {
                    size_t toRead = std::min<size_t>(CHUNK_SIZE, fileSize - addr);
                    size_t len = imageStoreReadFirmware(addr, buffer, toRead);
                    if (len == 0) break;

                    uint8_t res = cc.read_code_memory(addr, (int)len, chipBuf);
                    if (res != 0) {
                        error = true;
                        updateStatus("Error: Read failed during verify @ " + addrStr(addr) + " (" + std::string(esp_err_to_name(cc.get_last_error())) + ")");
                        break;
                    }

                    if (!verifyChunkAgainstFile(addr, buffer, chipBuf, len,
                                                secActive, verifySecAddr, verifySecMac)) {
                        error = true;
                        break;
                    }

                    addr += (uint32_t)len;
                    if (addr % 2048 == 0) {
                        updateStatus("BUSY: [2/2] Checking @ " + addrStr(addr), 50 + (int)((addr * 50ULL) / fileSize));
                    }
                    vTaskDelay(pdMS_TO_TICKS(1));
                }

                // Если файл прошивки закончился до области Secondary MAC, сверяем её отдельно
                if (!error && secActive && verifySecAddr > 0 && fileSize < (size_t)(verifySecAddr + 8UL)) {
                    uint8_t actualSec[8] = {0};
                    if (cc.read_code_memory(verifySecAddr, 8, actualSec) != 0) {
                        error = true;
                        updateStatus("Error: Secondary MAC verify read failed");
                    } else if (std::memcmp(actualSec, verifySecMac, 8) != 0) {
                        error = true;
                        reportMismatch(verifySecAddr, verifySecMac, actualSec, 8);
                    }
                }
            }
        }

        if (!error) {
            cc.reset_cc();
            updateStatus("Success: Flash & Verify OK!", 100);
        }
    }

    status_led_set(error ? LED_ERROR : LED_TARGET_OK);
    setBusyState(false);
    vTaskDelete(NULL);
}

static void task_Verify(void * parameter) {
    (void)parameter;
    bool mismatch = false;

    {
        BusLockGuard busLock;
        if (!busLock.locked()) {
            updateStatus("Error: CC Debug bus busy", 0);
            status_led_set(LED_ERROR);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        status_led_set(LED_BUSY);
        updateStatus("BUSY: Init Debug-Mode...", 0);
        cc.enable_cc_debug();
        if (cc.clock_init() != 0) {
            updateStatus("Error: Chip not responding");
            status_led_set(LED_NO_TARGET);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        updateStatus("BUSY: Start Verify...", 0);

        if (!imageStoreHasFirmware()) {
            updateStatus("Error: Firmware not uploaded!");
            status_led_set(LED_ERROR);
            setBusyState(false);
            vTaskDelete(NULL);
            return;
        }

        size_t fileSize = imageStoreGetFirmwareSize();
        uint32_t addr = 0;
        uint8_t fileBuf[CHUNK_SIZE];
        uint8_t chipBuf[CHUNK_SIZE];

        bool secActive = false;
        uint32_t verifySecAddr = 0;
        uint8_t verifySecMac[8] = {0};
        getPreservedSecMacState(secActive, verifySecAddr, verifySecMac);

        if (fileSize == 0) {
            mismatch = true;
            updateStatus("Error: Empty firmware image");
        }

        while (!mismatch && addr < fileSize) {
            size_t toRead = std::min<size_t>(CHUNK_SIZE, fileSize - addr);
            size_t len = imageStoreReadFirmware(addr, fileBuf, toRead);
            if (len == 0) break;

            uint8_t res = cc.read_code_memory(addr, (int)len, chipBuf);
            if (res != 0) {
                mismatch = true;
                updateStatus("Error: Read failed @ " + addrStr(addr) + " (" + std::string(esp_err_to_name(cc.get_last_error())) + ")");
                break;
            }

            if (!verifyChunkAgainstFile(addr, fileBuf, chipBuf, len,
                                        secActive, verifySecAddr, verifySecMac)) {
                mismatch = true;
                break;
            }

            addr += (uint32_t)len;
            if (addr % 2048 == 0) {
                updateStatus("BUSY: Checking @ " + addrStr(addr), (int)((addr * 100ULL) / fileSize));
            }
            vTaskDelay(pdMS_TO_TICKS(1));
        }

        if (!mismatch && secActive && verifySecAddr > 0 && fileSize < (size_t)(verifySecAddr + 8UL)) {
            uint8_t actualSec[8] = {0};
            if (cc.read_code_memory(verifySecAddr, 8, actualSec) != 0) {
                mismatch = true;
                updateStatus("Error: Secondary MAC verify read failed");
            } else if (std::memcmp(actualSec, verifySecMac, 8) != 0) {
                mismatch = true;
                reportMismatch(verifySecAddr, verifySecMac, actualSec, 8);
            }
        }

        if (!mismatch) {
            updateStatus("Success: Chip identical!", 100);
        }
    }

    status_led_set(mismatch ? LED_ERROR : LED_TARGET_OK);
    setBusyState(false);
    vTaskDelete(NULL);
}

// --- ПУБЛИЧНЫЙ ИНТЕРФЕЙС ---

void initChipOps() {
    if (status_mutex == nullptr) {
        status_mutex = xSemaphoreCreateMutex();
    }
    if (cc_bus_mutex == nullptr) {
        cc_bus_mutex = xSemaphoreCreateMutex();
    }
    setBusyState(false);
    setPreservedSecMacState(false, 0, nullptr);
    updateStatus("System ready.", 0);
}

void initFlasherController() {
    initChipOps();
}

bool ccBusTryLock(TickType_t timeout) {
    if (cc_bus_mutex == nullptr) {
        return false;
    }
    return xSemaphoreTake(cc_bus_mutex, timeout) == pdTRUE;
}

void ccBusUnlock() {
    if (cc_bus_mutex != nullptr) {
        xSemaphoreGive(cc_bus_mutex);
    }
}

void getStatusJSON(char* dest_buf, size_t max_len) {
    if (dest_buf == nullptr || max_len == 0) return;

    std::string msgCopy;
    int pctCopy = 0;

    if (status_mutex && xSemaphoreTake(status_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        msgCopy = globalStatusMsg;
        pctCopy = globalPercent;
        xSemaphoreGive(status_mutex);
    } else {
        msgCopy = "Busy/Timeout";
        pctCopy = 0;
    }

    std::string escaped = escapeJsonString(msgCopy);
    snprintf(dest_buf, max_len, "{\"msg\":\"%s\",\"pct\":%d}", escaped.c_str(), pctCopy);
}

bool isSystemBusy() {
    if (!status_mutex) return isBusy;
    bool busy = false;
    if (xSemaphoreTake(status_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        busy = isBusy;
        xSemaphoreGive(status_mutex);
    } else {
        busy = true;
    }
    return busy;
}

bool tryAcquireSystemBusy() {
    return tryAcquireBusy();
}

void releaseSystemBusy() {
    setBusyState(false);
}

bool startDumpTask() {
    if (!tryAcquireBusy()) return false;
    BaseType_t res = xTaskCreatePinnedToCore(task_Dump, "Dump", 8192, NULL, 10, NULL, CC_TASK_CORE);
    if (res != pdPASS) {
        setBusyState(false);
        return false;
    }
    return true;
}

bool startFlashTask(bool preserve_secondary_mac) {
    if (!tryAcquireBusy()) return false;
    void* arg = reinterpret_cast<void*>(static_cast<uintptr_t>(preserve_secondary_mac ? 1 : 0));
    BaseType_t res = xTaskCreatePinnedToCore(task_Flash, "Flash", 8192, arg, 10, NULL, CC_TASK_CORE);
    if (res != pdPASS) {
        setBusyState(false);
        return false;
    }
    return true;
}

bool startVerifyTask() {
    if (!tryAcquireBusy()) return false;
    BaseType_t res = xTaskCreatePinnedToCore(task_Verify, "Verify", 8192, NULL, 10, NULL, CC_TASK_CORE);
    if (res != pdPASS) {
        setBusyState(false);
        return false;
    }
    return true;
}

void actionLockChip(void (*onSuccess)()) {
    if (!tryAcquireBusy()) return;

    bool ok = false;
    {
        BusLockGuard busLock;
        if (!busLock.locked()) {
            updateStatus("Error: CC Debug bus busy", 0);
            status_led_set(LED_ERROR);
            setBusyState(false);
            return;
        }

        status_led_set(LED_BUSY);
        updateStatus("BUSY: Setting Lock-Bits...", 0);

        cc.enable_cc_debug();
        cc.clock_init();

        uint8_t result = cc.lock_chip_full();
        if (result == 0) {
            updateStatus("Success: Chip Locked (Read Protected)!", 100);
            if (onSuccess) onSuccess();
            ok = true;
        } else {
            updateStatus("Error: Lock-Bits write failed (" +
                         std::string(esp_err_to_name(cc.get_last_error())) + ")");
        }
    }

    status_led_set(ok ? LED_TARGET_OK : LED_ERROR);
    setBusyState(false);
}

bool actionEraseChip() {
    if (!tryAcquireBusy()) return false;

    uint8_t result = 1;
    {
        BusLockGuard busLock;
        if (!busLock.locked()) {
            updateStatus("Error: CC Debug bus busy", 0);
            status_led_set(LED_ERROR);
            setBusyState(false);
            return false;
        }

        status_led_set(LED_BUSY);
        updateStatus("BUSY: Starting Chip Erase...", 0);
        setPreservedSecMacState(false, 0, nullptr);

        result = cc.erase_chip();
        if (result == 0) {
            cc.reset_cc();
            updateStatus("Success: Chip erased & unlocked!", 100);
        } else {
            updateStatus("Error: Erase failed (Timeout)!", 0);
        }
    }

    status_led_set(result == 0 ? LED_TARGET_OK : LED_ERROR);
    setBusyState(false);
    return (result == 0);
}
