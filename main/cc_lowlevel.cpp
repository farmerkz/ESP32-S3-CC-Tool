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

#include "cc_lowlevel.h"
#include "driver/gpio.h"    // Espressif's native GPIO driver
#include "esp_rom_sys.h"    // High-precision delay function esp_rom_delay_us
#include "esp_timer.h"      // Native header for high-resolution timers (esp_timer_get_time)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <cstring> // Needed for memcmp, memcpy, memset
#include "esp_log.h"

static constexpr uint32_t CC_DEBUG_TIMEOUT_US = 20000;

// На двухъядерном ESP32-S3 (240 МГц, Xtensa LX7) задачи шины CC Debug
// привязываются к Core 1, а сетевой стек (Wi-Fi/lwIP/HTTPD) работает на Core 0.
// Спинлок отключает локальные прерывания на Core 1 на время передачи 8-битного слова
// (~16-20 мкс << 300 мс INT_WDT), гарантируя стабильные фронты DC/DD без
// обращения к внешней PSRAM внутри критической секции (обход errata CACHE-126).
static portMUX_TYPE cc_spinlock = portMUX_INITIALIZER_UNLOCKED;

// Global class instance, as in the original Arduino version
CC_interface cc; // Create global instance


/**
 * Initial pin configuration and connectivity check with the chip
 */
uint16_t CC_interface::begin(uint8_t CC, uint8_t DD, uint8_t RESET)
{
    _CC_PIN = (gpio_num_t)CC;
    _DD_PIN = (gpio_num_t)DD;
    _RESET_PIN = (gpio_num_t)RESET;

    last_error = ESP_OK;
    dd_direction = false;
    last_erased_page_ = -1;
    detected_flash_bytes_ = 0;
    std::memset(secondary_mac, 0xFF, sizeof(secondary_mac));
    secondary_mac_valid = false;
    secondary_mac_is_set = false;

    // Reset the GPIOs to their default state to clear any alternate functions.
    gpio_reset_pin(_CC_PIN);
    gpio_reset_pin(_DD_PIN);
    gpio_reset_pin(_RESET_PIN);

    // Initially the ESP32 drives all three debug lines.
    gpio_set_direction(_CC_PIN, GPIO_MODE_OUTPUT);
    gpio_set_direction(_DD_PIN, GPIO_MODE_OUTPUT);
    gpio_set_direction(_RESET_PIN, GPIO_MODE_OUTPUT);

    gpio_set_level(_CC_PIN, 0);
    gpio_set_level(_DD_PIN, 1);
    gpio_set_level(_RESET_PIN, 1);

    // Flash loader program, assembled by hand (see CC_Loader in the header).
    loader = {
    {0x90, 0x00, 0x00},                     // MOV DPTR,#0x0000
    {0x7D, 0x08},                           // MOV R5,#count (set by write_code_memory)

    {
        0xE0, 0xFA, 0xA3,   // A=@DPTR; R2=A; DPTR++
        0xE0, 0xFB, 0xA3,   // A=@DPTR; R3=A; DPTR++
        0xE0, 0xFC, 0xA3,   // A=@DPTR; R4=A; DPTR++
        0xE0, 0xFE, 0xA3    // A=@DPTR; R6=A; DPTR++
    },
    {0xA8, 0x82, 0xA9, 0x83},               // R0=DPL; R1=DPH  (save buffer position)

    {0x90, 0x62, 0x70, 0x74, 0x02, 0xF0},   // DPTR=0x6270(FCTL); A=0x02; FCTL=A

    {0x90, 0x62, 0x73},                     // DPTR=0x6273 (FWDATA)
    {
        0xEA, 0xF0,   // A=R2; FWDATA=A
        0xEB, 0xF0,   // A=R3; FWDATA=A
        0xEC, 0xF0,   // A=R4; FWDATA=A
        0xEE, 0xF0    // A=R6; FWDATA=A
    },

    {0x90, 0x62, 0x70},                     // DPTR=0x6270 (FCTL)
    {0xE0, 0x20, 0xE6, 0xFC},               // A=@DPTR; JB ACC.6,-4  (wait for FULL=0)

    {0x88, 0x82, 0x89, 0x83},               // DPL=R0; DPH=R1  (restore buffer position)

    {0xDD, 0xD2},                           // DJNZ R5, loop_word  (offset -46)

    {0x90, 0x62, 0x70},                     // DPTR=0x6270 (FCTL)
    {0xE0, 0x20, 0xE7, 0xFC},               // A=@DPTR; JB ACC.7,-4  (wait for BUSY=0)

    {0xA5}                                  // TRAP
    };

    // Enter debug mode: CPU halted, PC = 0x0000.
    enable_cc_debug();

    uint16_t device_id_answer = get_chip_id();
    if (last_error != ESP_OK) {
        return 0;
    }

    RD_CONFIG();
    if (last_error != ESP_OK) {
        return 0;
    }

    uint8_t status_byte = get_status_byte();
    if (last_error != ESP_OK) {
        return 0;
    }

    uint8_t clock_result = clock_init();
    if (clock_result != 0) {
        last_error = (clock_result == 1) ? ESP_ERR_TIMEOUT : ESP_FAIL;
        return 0;
    }

    auto [chip, ver, flash, sram, usb] = cc.read_chip_info();
    if (chip != 0) {
        ESP_LOGW("DEBUG", "Chip Read Successfully");
    }

    uint8_t xdata_buf[8] = {0};
    uint16_t xdata_addr = 0x780C; // Primary IEEE MAC в Information Page (не стирается при CHIP_ERASE)
    read_xdata_memory(xdata_addr, 8, xdata_buf);

    if (last_error == ESP_OK) {
        ESP_LOGI("DEBUG", "Primary IEEE (MAC): %02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X",
          xdata_buf[7], xdata_buf[6], xdata_buf[5], xdata_buf[4], xdata_buf[3], xdata_buf[2], xdata_buf[1], xdata_buf[0]);
    }

    // Если отладчик не заблокирован (DBGLOCK == 1), читаем Secondary IEEE MAC (flash_size - 24)
    if ((status_byte & 0x04) == 0 && get_secondary_mac_address() > 0) {
        if (read_secondary_mac(secondary_mac) && secondary_mac_is_set) {
            ESP_LOGI("DEBUG", "Secondary IEEE (MAC): %02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X",
                     secondary_mac[7], secondary_mac[6], secondary_mac[5], secondary_mac[4],
                     secondary_mac[3], secondary_mac[2], secondary_mac[1], secondary_mac[0]);
        }
    }

    WR_CONFIG(0x22); // Configure safe XDATA access
    if (last_error != ESP_OK) {
        return 0;
    }

  return device_id_answer;
}

esp_err_t CC_interface::get_last_error() const
{
    return last_error;
}

bool CC_interface::ok() const
{
    return last_error == ESP_OK;
}

// Registers the progress callback
void CC_interface::set_callback(callbackPtr callBack)
{
    _callback = callBack;
}

uint8_t CC_interface::opcode(uint8_t opCode)
{
    uint8_t result = 0;

    // DEBUG_INSTR_1B: command byte + one 8051 instruction byte.
    cc_send_byte(0x54, false);
    cc_send_byte(opCode, true);

    // DEBUG_INSTR returns the accumulator value after the instruction executes.
    last_error = cc_receive_response(&result, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "DEBUG_INSTR_1B failed: %s", esp_err_to_name(last_error));
    }

    return result;
}

uint8_t CC_interface::opcode(uint8_t opCode, uint8_t opCode1)
{
    uint8_t result = 0;

    // DEBUG_INSTR_2B: command byte + two 8051 instruction bytes.
    cc_send_byte(0x56, false);
    cc_send_byte(opCode, false);
    cc_send_byte(opCode1, true);

    // DEBUG_INSTR returns the accumulator value after the instruction executes.
    last_error = cc_receive_response(&result, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "DEBUG_INSTR_2B failed: %s", esp_err_to_name(last_error));
    }

    return result;
}

uint8_t CC_interface::opcode(uint8_t opCode, uint8_t opCode1, uint8_t opCode2)
{
    uint8_t result = 0;

    // DEBUG_INSTR_3B: command byte + three 8051 instruction bytes.
    cc_send_byte(0x57, false);
    cc_send_byte(opCode, false);
    cc_send_byte(opCode1, false);
    cc_send_byte(opCode2, true);

    // DEBUG_INSTR returns the accumulator value after the instruction executes.
    last_error = cc_receive_response(&result, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "DEBUG_INSTR_3B failed: %s", esp_err_to_name(last_error));
    }

    return result;
}

uint8_t CC_interface::write_lock_page(const uint8_t lock_data[16])
{
    auto [chip, ver, flashKB, sram, usb] = read_chip_info();
    if (chip == 0 || flashKB == 0) {
        last_error = ESP_FAIL;
        return 1;
    }

    uint32_t flash_bytes = (uint32_t)flashKB * 1024;
    uint32_t lock_page_addr = flash_bytes - 16;

    uint8_t buf[16];
    memcpy(buf, lock_data, 16);

    // Written through write_code_memory() rather than a hand-rolled step-by-step
    // opcode() sequence: the flash controller requires tight timing between the
    // FADDR/FCTL/FWDATA steps that the slow debug protocol cannot guarantee.
    // write_code_memory() uses a RAM loader that runs natively on the CPU
    // (via RESUME) - the same mechanism already proven on full firmware images.
    return write_code_memory(lock_page_addr, 16, buf);
}

uint8_t CC_interface::lock_chip_full()
{
    uint8_t lock_data[16] = {0};
    uint8_t result = write_lock_page(lock_data);

    if (result == 0) {
        // DBGLOCK has changed -> per the datasheet (SWRU191F 3.4.1) a reset is
        // required for the change to take effect. reset_cc() (not enable_cc_debug())
        // is deliberate: after locking, the chip should start running its own
        // firmware rather than re-enter debug mode, where almost every debug
        // command would be rejected anyway because DBGLOCK=0.
        reset_cc();
    }

    return result;
}

uint8_t CC_interface::erase_chip()
{
    uint8_t status = 0;

    // Reset local state before entering a fresh debug session.
    last_error = ESP_OK;
    dd_direction = false;
    last_erased_page_ = -1;
    detected_flash_bytes_ = 0;
    std::memset(secondary_mac, 0xFF, sizeof(secondary_mac));
    secondary_mac_valid = false;
    secondary_mac_is_set = false;

    gpio_set_direction(_DD_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(_DD_PIN, 1);

    gpio_set_direction(_CC_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(_CC_PIN, 0);

    gpio_set_direction(_RESET_PIN, GPIO_MODE_OUTPUT);
    gpio_set_level(_RESET_PIN, 1);

    // CHIP_ERASE must run on a fresh debug session.
    enable_cc_debug();
    vTaskDelay(pdMS_TO_TICKS(10));

    // CHIP_ERASE: command byte, no input bytes, response = debug status byte.
    cc_send_byte(0x10, true);

    last_error = cc_receive_response(&status, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "CHIP_ERASE command failed: %s", esp_err_to_name(last_error));
        return 1;
    }

    const int64_t start_ms = esp_timer_get_time() / 1000;

    while (true) {
        // READ_STATUS: bit 7 = CHIP_ERASE_BUSY.
        status = get_status_byte();

        if (last_error != ESP_OK) {
            ESP_LOGE("DEBUG", "READ_STATUS during erase failed: %s", esp_err_to_name(last_error));
            return 1;
        }

        if ((status & 0x80) == 0) {
            break;
        }

        if ((esp_timer_get_time() / 1000) - start_ms > 1000) {
            last_error = ESP_ERR_TIMEOUT;
            ESP_LOGE("DEBUG", "CHIP_ERASE timeout, last status: 0x%02X", status);
            return 1;
        }

        vTaskDelay(pdMS_TO_TICKS(10));
    }

    // Let the chip stabilize after the erase.
    vTaskDelay(pdMS_TO_TICKS(50));

    // Re-enter debug mode after the erase for subsequent debug commands.
    enable_cc_debug();

    last_error = ESP_OK;
    last_erased_page_ = -1;
    return 0;
}

uint8_t CC_interface::WR_CONFIG(uint8_t config)
{
    uint8_t result = 0;

    // WR_CONFIG: command byte + 1 config byte, response = debug status byte.
    cc_send_byte(0x18, false);
    cc_send_byte(config, true);

    last_error = cc_receive_response(&result, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "WR_CONFIG failed: %s", esp_err_to_name(last_error));
    }

    return result;
}

uint8_t CC_interface::RD_CONFIG()
{
    uint8_t result = 0;

    // RD_CONFIG has no input bytes, response = current debug config byte.
    cc_send_byte(0x20, true);

    last_error = cc_receive_response(&result, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "RD_CONFIG failed: %s", esp_err_to_name(last_error));
    }

    return result;
}

uint8_t CC_interface::get_status_byte()
{
    uint8_t result = 0;

    // READ_STATUS has no input bytes, response = debug status byte.
    cc_send_byte(0x34, true);

    last_error = cc_receive_response(&result, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "READ_STATUS failed: %s", esp_err_to_name(last_error));
    }

    return result;
}

uint16_t CC_interface::get_chip_id()
{
    uint8_t buf[2] = {0};

    // GET_CHIP_ID has no input bytes, just the command byte and a 2-byte response.
    cc_send_byte(0x68, true);

    last_error = cc_receive_response(buf, 2, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "GET_CHIP_ID failed: %s", esp_err_to_name(last_error));
        return 0;
    }

    // Response order: CHIPID, CHVER. E.g. 0xA5 0x24 -> 0xA524.
    return ((uint16_t)buf[0] << 8) | buf[1];
}

uint8_t CC_interface::clock_init()
{
    // MOV CLKCONCMD, #0x00
    // Selects the 32 MHz XOSC and the maximum system clock frequency for debug mode.
    opcode(0x75, 0xC6, 0x00);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "CLKCONCMD write failed: %s", esp_err_to_name(last_error));
        return 2;
    }

    const int64_t start_ms = esp_timer_get_time() / 1000;

    while (true)
    {
        // MOV A, CLKCONSTA
        // DEBUG_INSTR returns ACC after the instruction executes.
        uint8_t status = opcode(0xE5, 0x9E);
        if (last_error != ESP_OK) {
            ESP_LOGE("DEBUG", "CLKCONSTA read failed: %s", esp_err_to_name(last_error));
            return 2;
        }

        // CLKCONSTA.OSC = bit 6.
        // 0 означает, что активен кварцевый генератор 32 МГц XOSC.
        if ((status & 0x40) == 0) {
            // Дополнительно проверяем бит OSCILLATOR_STABLE (бит 1 в READ_STATUS, SWRU191F Табл. 3-3)
            uint8_t dbg_status = get_status_byte();
            if (last_error == ESP_OK && (dbg_status & 0x02) == 0) {
                ESP_LOGW("DEBUG", "Предупреждение: OSCILLATOR_STABLE=0 после переключения XOSC (status=0x%02X)", dbg_status);
            }
            return 0;
        }

        if ((esp_timer_get_time() / 1000) - start_ms > 500) {
            ESP_LOGE("DEBUG", "Таймаут запуска 32 МГц XOSC (CLKCONSTA=0x%02X)", status);
            return 1;
        }

        // Give the XOSC time to stabilize without flooding the debug interface.
        esp_rom_delay_us(50);
    }
}

void CC_interface::read_xdata_memory(uint16_t address, uint16_t len, uint8_t buffer[])
{
    // 1. Set the starting address: MOV DPTR, #address (0x90, High, Low)
    opcode(0x90, (uint8_t)(address >> 8), (uint8_t)(address & 0xFF));

    for (uint16_t i = 0; i < len; i++) {
        opcode(0xE0);             // MOVX A, @DPTR (read a byte from memory into ACC)
        buffer[i] = opcode(0xA3); // INC DPTR (advance address, returns the byte just read)

        if (last_error != ESP_OK) {
            ESP_LOGE("DEBUG", "read_xdata failed at offset %d", i);
            return;
        }
    }
}

void CC_interface::write_xdata_memory(uint16_t address, uint16_t len, uint8_t buffer[])
{
    // 1. Set the starting address: MOV DPTR, #address (0x90, High, Low)
    opcode(0x90, (uint8_t)(address >> 8), (uint8_t)(address & 0xFF));

    for (uint16_t i = 0; i < len; i++) {
        opcode(0x74, buffer[i]); // MOV A, #value (load the byte into ACC)
        opcode(0xF0);             // MOVX @DPTR, A (write ACC to memory)
        opcode(0xA3);             // INC DPTR (advance address)

        if (last_error != ESP_OK) {
            ESP_LOGE("DEBUG", "write_xdata failed at offset %d", i);
            return;
        }
    }
}

uint8_t CC_interface::read_code_memory(uint32_t address, int len, uint8_t buffer[])
{
    static constexpr uint32_t MAX_FLASH_BYTES = 256UL * 1024UL;

    if (buffer == nullptr || len < 0) {
        last_error = ESP_ERR_INVALID_ARG;
        return 2;
    }

    if (len == 0) {
        last_error = ESP_OK;
        return 0;
    }

    if (address >= MAX_FLASH_BYTES ||
        (uint32_t)len > (MAX_FLASH_BYTES - address)) {
        last_error = ESP_ERR_INVALID_ARG;
        return 2;
    }

    // Save the MEMCTR state so it can be restored at the end.
    uint8_t saved_memctr = opcode(0xE5, 0xC7); // MOV A, MEMCTR
    if (last_error != ESP_OK) return 1;

    uint8_t current_bank = 0xFF;  // currently selected bank of the upper (XDATA) window
    bool in_high_window = false;  // whether the previous byte was read through the 0x8000+ window
    uint8_t last_percent = 255;

    for (int i = 0; i < len; i++) {
        uint32_t physical_addr = address + i;

        if (physical_addr < 0x8000) {
            // Lower 32KB -- direct CODE access, MEMCTR is irrelevant here.
            uint16_t code_addr = (uint16_t)physical_addr;

            if (i == 0 || in_high_window) {
                // First byte, or we just switched back from the upper window -- reload DPTR.
                opcode(0x90, (code_addr >> 8) & 0xFF, code_addr & 0xFF); // MOV DPTR
                if (last_error != ESP_OK) return 1;
            } else {
                opcode(0xA3); // INC DPTR
                if (last_error != ESP_OK) return 1;
            }

            opcode(0xE4); // CLR A
            if (last_error != ESP_OK) return 1;

            buffer[i] = opcode(0x93); // MOVC A, @A+DPTR
            if (last_error != ESP_OK) return 1;

            in_high_window = false;
        }
        else {
            // >= 0x8000: bank switched via MEMCTR.XBANK, read via MOVX.
            uint8_t bank = (uint8_t)(physical_addr >> 15);
            uint16_t virtual_addr = 0x8000 | (uint16_t)(physical_addr & 0x7FFF);

            bool need_new_dptr = (i == 0) || !in_high_window || (bank != current_bank);

            if (bank != current_bank) {
                opcode(0x75, 0xC7, bank); // MOV MEMCTR,#bank
                if (last_error != ESP_OK) return 1;
                current_bank = bank;
            }

            if (need_new_dptr) {
                opcode(0x90, (virtual_addr >> 8) & 0xFF, virtual_addr & 0xFF); // MOV DPTR
                if (last_error != ESP_OK) return 1;
            } else {
                opcode(0xA3); // INC DPTR
                if (last_error != ESP_OK) return 1;
            }

            buffer[i] = opcode(0xE0); // MOVX A, @DPTR (MOVC would read the wrong window here!)
            if (last_error != ESP_OK) return 1;

            in_high_window = true;
        }

        if (_callback != nullptr) {
            uint8_t percent = ((i + 1) * 100) / len;
            if (percent != last_percent) {
                _callback(percent);
                last_percent = percent;
            }
        }

        if ((i & 0x7FF) == 0x7FF) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }

    opcode(0x75, 0xC7, saved_memctr); // MOV MEMCTR, #saved_memctr
    if (last_error != ESP_OK) return 1;

    last_error = ESP_OK;
    return 0;
}

uint8_t CC_interface::erase_flash_page(uint8_t page_num)
{
    // FADDRH[7:1] = page number (2KB per page), FADDRL is not used for erase.
    opcode(0x90, 0x62, 0x72);               // MOV DPTR,#0x6272 (FADDRH)
    if (last_error != ESP_OK) return 1;
    opcode(0x74, (uint8_t)(page_num << 1)); // MOV A,#(page<<1)
    if (last_error != ESP_OK) return 1;
    opcode(0xF0);                            // MOVX @DPTR,A
    if (last_error != ESP_OK) return 1;

    // Trigger the erase: FCTL.ERASE = 1 (bit 0)
    opcode(0x90, 0x62, 0x70);               // MOV DPTR,#0x6270 (FCTL)
    if (last_error != ESP_OK) return 1;
    opcode(0x74, 0x01);                      // MOV A,#0x01 (ERASE)
    if (last_error != ESP_OK) return 1;
    opcode(0xF0);                            // MOVX @DPTR,A
    if (last_error != ESP_OK) return 1;

    // Wait for BUSY -> 0. A page erase takes noticeably longer than a word write.
    static constexpr uint32_t ERASE_TIMEOUT_MS = 500;
    const int64_t start_ms = esp_timer_get_time() / 1000;

    while (true) {
        opcode(0x90, 0x62, 0x70);           // MOV DPTR,#0x6270 (FCTL)
        if (last_error != ESP_OK) return 1;
        uint8_t fctl = opcode(0xE0);         // MOVX A,@DPTR
        if (last_error != ESP_OK) return 1;

        if ((fctl & 0x80) == 0) break;       // BUSY dropped to 0 -> erase complete

        if ((esp_timer_get_time() / 1000) - start_ms > ERASE_TIMEOUT_MS) {
            last_error = ESP_ERR_TIMEOUT;
            return 1;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    // Also wait for the ERASE bit itself (bit 0) to clear in hardware.
    // Otherwise a subsequent WRITE would be silently ignored by the controller.
    while (true) {
        opcode(0x90, 0x62, 0x70);
        if (last_error != ESP_OK) return 1;
        uint8_t fctl = opcode(0xE0);
        if (last_error != ESP_OK) return 1;

        if ((fctl & 0x01) == 0) break;  // ERASE cleared -> the controller is truly ready

        if ((esp_timer_get_time() / 1000) - start_ms > ERASE_TIMEOUT_MS) {
            last_error = ESP_ERR_TIMEOUT;
            return 1;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    last_error = ESP_OK;
    return 0;
}

uint8_t CC_interface::write_code_memory(uint32_t address, int len, uint8_t buffer[])
{
    static constexpr int CHUNK_BYTES = 64;
    static constexpr uint32_t MAX_FLASH_BYTES = 256UL * 1024UL;
    static constexpr uint32_t LOADER_TIMEOUT_MS = 500;

    if (buffer == nullptr || len < 0) {
        last_error = ESP_ERR_INVALID_ARG;
        return 2;
    }

    if (len == 0) {
        if (_callback != nullptr) _callback(100);
        last_error = ESP_OK;
        return 0;
    }

    // The flash controller writes 32-bit words, so the start address must be 4-byte aligned.
    if ((address & 0x03) != 0) {
        last_error = ESP_ERR_INVALID_ARG;
        return 2;
    }

    // Guard against writing past the end of flash.
    if (address >= MAX_FLASH_BYTES ||
        (uint32_t)len > (MAX_FLASH_BYTES - address)) {
        last_error = ESP_ERR_INVALID_ARG;
        return 2;
    }

    // Erase every page touched by this write range.
    static constexpr uint32_t FLASH_PAGE_SIZE = 2048;
    const uint32_t first_page = address / FLASH_PAGE_SIZE;
    const uint32_t last_page  = (address + (uint32_t)len - 1) / FLASH_PAGE_SIZE;

    for (uint32_t pg = first_page; pg <= last_page; pg++) {
        if ((int32_t)pg == last_erased_page_) {
            continue; // this page was already erased by an earlier chunk in this write session
        }
        if (erase_flash_page((uint8_t)pg) != 0) {
            return 1;
        }
        last_erased_page_ = (int32_t)pg;
    }

    // Save the current MEMCTR state so it can be restored afterwards.
    uint8_t saved_memctr = opcode(0xE5, 0xC7); // MOV A, MEMCTR
    if (last_error != ESP_OK) return 1;

    const int total_len = len;
    int position = 0;
    uint32_t word_address = address / 4;

    while (position < total_len) {
        const int remaining = total_len - position;
        const int current_chunk_len = (remaining > CHUNK_BYTES) ? CHUNK_BYTES : remaining;

        uint8_t chunk_buf[CHUNK_BYTES];
        int aligned_chunk_len = current_chunk_len;

        // Flash is written in 4-byte words. Pad the tail of the last chunk with 0xFF.
        while ((aligned_chunk_len % 4) != 0) {
            aligned_chunk_len++;
        }

        std::memcpy(chunk_buf, &buffer[position], current_chunk_len);

        if (aligned_chunk_len > current_chunk_len) {
            std::memset(&chunk_buf[current_chunk_len],
                        0xFF,
                        aligned_chunk_len - current_chunk_len);
        }

        // The loader writes aligned_chunk_len / 4 flash words.
        loader.mov_r5[1] = aligned_chunk_len / 4;

        // Payload data goes to SRAM at 0x0000, the loader code to SRAM at 0x0100.
        write_xdata_memory(0x0000, aligned_chunk_len, chunk_buf);
        if (last_error != ESP_OK) return 1;

        write_xdata_memory(0x0100, sizeof(CC_Loader), (uint8_t *)&loader);
        if (last_error != ESP_OK) return 1;

        // FADDRH/FADDRL are XREG 0x6272/0x6271, only reachable via MOVX:
        opcode(0x90, 0x62, 0x72);                    // MOV DPTR,#0x6272 (FADDRH)
        if (last_error != ESP_OK) return 1;
        opcode(0x74, (word_address >> 8) & 0xFF);    // MOV A,#high
        if (last_error != ESP_OK) return 1;
        opcode(0xF0);                                 // MOVX @DPTR,A
        if (last_error != ESP_OK) return 1;

        opcode(0x90, 0x62, 0x71);                    // MOV DPTR,#0x6271 (FADDRL)
        if (last_error != ESP_OK) return 1;
        opcode(0x74, word_address & 0xFF);           // MOV A,#low
        if (last_error != ESP_OK) return 1;
        opcode(0xF0);                                 // MOVX @DPTR,A
        if (last_error != ESP_OK) return 1;


        // Enable XMAP (bit 3) while preserving the other memory-config bits.
        opcode(0x75, 0xC7, saved_memctr | 0x08); // MOV MEMCTR, #(saved_memctr | 0x08)
        if (last_error != ESP_OK) return 1;

        // Jump to 0x8100: with XMAP enabled, our SRAM loader at 0x0100
        // is mapped into CODE space at 0x8000 + 0x0100 = 0x8100.
        set_pc(0x8100); 
        if (last_error != ESP_OK) return 1;

        uint8_t resume_status = 0;

        // RESUME returns a response byte that must be read to keep the protocol in sync.
        cc_send_byte(0x4C, true);
        last_error = cc_receive_response(&resume_status, 1, CC_DEBUG_TIMEOUT_US);
        if (last_error != ESP_OK) return 1;

        const int64_t start_ms = esp_timer_get_time() / 1000;

        while (true) {
            const uint8_t status = get_status_byte();

            if (last_error != ESP_OK) {
                return 1;
            }

            // CPU_HALTED = bit 5. The loader hits TRAP and the CPU halts.
            if (status & 0x20) {
                break;
            }

            if ((esp_timer_get_time() / 1000) - start_ms > LOADER_TIMEOUT_MS) {
                last_error = ESP_ERR_TIMEOUT;

                // If the CPU never halted, debug instructions may no longer work,
                // so force the chip back into debug mode via a hardware reset.
                enable_cc_debug();

                if (_callback != nullptr) _callback(0);
                return 1;
            }

            esp_rom_delay_us(50);
        }

        position += current_chunk_len;
        word_address += loader.mov_r5[1];

        if (_callback != nullptr) {
            uint8_t percent = (position * 100) / total_len;
            if (percent > 100) percent = 100;
            _callback(percent);
        }

        // Уступаем CPU FreeRTOS каждые 2 КБ (32 чанка), чтобы не срабатывал TASK_WDT.
        if ((position & 0x7FF) == 0) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }

    // Restore the original memory mapping that was in effect before this call.
    opcode(0x75, 0xC7, saved_memctr); // MOV MEMCTR, #saved_memctr
    if (last_error != ESP_OK) return 1;

    opcode(0x00); // NOP: settle the CPU state after changing MEMCTR.
    if (last_error != ESP_OK) return 1;

    if (_callback != nullptr) _callback(100);

    last_error = ESP_OK;
    return 0;
}

void CC_interface::set_pc(uint16_t address)
{
  opcode(0x02, address >> 8, address); // LJMP
}

uint8_t CC_interface::read_sfr(uint8_t sfr_addr)
{
    // MOV A, direct -> two-byte instruction
    uint8_t data = opcode(0xE5, sfr_addr);

    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "read_sfr failed at addr 0x%02X", sfr_addr);
        return 0;
    }

    return data;
}

void CC_interface::write_sfr(uint8_t sfr_addr, uint8_t value)
{
    // MOV direct, #data -> three-byte instruction
    opcode(0x75, sfr_addr, value);

    // last_error was already updated inside opcode()
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "write_sfr failed at addr 0x%02X", sfr_addr);
    }
}

CC_interface::ChipDetails CC_interface::read_chip_info()
{
    ChipDetails details = {0, 0, 0, 0, false}; // Start from all zeros
    uint8_t id_buf[2] = {0};
    uint8_t info_buf[2] = {0};

    // 1. Read CHIPID and CHVER (from address 0x6249)
    read_xdata_memory(0x6249, 2, id_buf);   // the function already reads the response
    if (last_error != ESP_OK) {              // just check the result
        ESP_LOGE("DEBUG", "Failed to read CHIPID: %s", esp_err_to_name(last_error));
        return details;
    }

    details.version = id_buf[0]; // CHVER
    uint8_t chip_id = id_buf[1]; // CHIPID

    switch (chip_id) {
        case 0xA5: details.number = 2530; break;
        case 0xB5: details.number = 2531; break;
        case 0x95: details.number = 2533; break;
        case 0x8D: details.number = 2540; break;
        case 0x41: details.number = 2541; break;
        default:   details.number = 0;    break;
    }

    // No point reading the info registers if the chip wasn't recognized.
    if (details.number == 0) {
        ESP_LOGW("DEBUG", "Unknown CHIPID: 0x%02X", chip_id);
        return details;
    }

    // 2. Read CHIPINFO0 (0x6276) and CHIPINFO1 (0x6277) - 2 bytes together
    read_xdata_memory(0x6276, 2, info_buf); // same pattern as above
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "Failed to read CHIPINFO registers: %s", esp_err_to_name(last_error));
        return details;
    }

    // --- Parse CHIPINFO0 (info_buf[0]) ---
    // Bits 6:4 hold FLASHSIZE (shift right 4, mask with 0b111)
    uint8_t flash_bits = (info_buf[0] >> 4) & 0x07;

    // Bit 3 indicates USB support (mask 0b1000)
    details.has_usb = (info_buf[0] & (1 << 3)) != 0;

    switch (flash_bits) {
        case 1: details.flash_size = 32;  break;
        case 2: details.flash_size = 64;  break;
        case 3:
            // Exception noted in the datasheet table (Chip Information Byte 0)
            details.flash_size = (details.number == 2533) ? 96 : 128;
            break;
        case 4: details.flash_size = 256; break;
        default: details.flash_size = 0;  break; // Unknown size
    }

    // --- Parse CHIPINFO1 (info_buf[1]) ---
    // Bits 2:0 hold SRAMSIZE (mask 0b111)
    uint8_t sram_bits = info_buf[1] & 0x07;
    // Per the datasheet: "Add 1 to the number to get the number of KB available"
    details.sram_size = sram_bits + 1;
    detected_flash_bytes_ = (uint32_t)details.flash_size * 1024UL;

    // Print a summary to the console
    ESP_LOGI("DEBUG", "--------------------------------------------------");
    ESP_LOGI("DEBUG", "Detected: CC%04d (CHVER: 0x%02X)", details.number, details.version);
    ESP_LOGI("DEBUG", "Flash size: %d KB", details.flash_size);
    ESP_LOGI("DEBUG", "SRAM size:  %d KB", details.sram_size);
    ESP_LOGI("DEBUG", "USB Support: %s", details.has_usb ? "YES" : "NO");
    ESP_LOGI("DEBUG", "--------------------------------------------------");

    return details;
}

// Atomic bit-banging (interrupts disabled)
/**
 * Transmit a single byte over the bus (bit-banging).
 * The most significant bit (MSB) is sent first, per the TI debug interface spec.
 */
void CC_interface::cc_send_byte(uint8_t in_byte, bool release_dd)
{
    // ESP_LOGI("DEBUG", "Send Byte: 0x%02X", in_byte);

    // DD must be an output while the ESP32 is sending command/input bytes.
    if (dd_direction != false)
    {
        gpio_set_direction(_DD_PIN, GPIO_MODE_OUTPUT);
        dd_direction = false; // false = DD output
    }

    taskENTER_CRITICAL(&cc_spinlock);
    // The debug interface transfers bytes MSB-first.
    // Data is set up before the rising edge; the chip samples it on the falling edge.
    for (uint8_t i = 0; i < 8; i++)
    {
        gpio_set_level(_DD_PIN, (in_byte & 0x80) ? 1 : 0);
        in_byte <<= 1;

        gpio_set_level(_CC_PIN, 1);
        esp_rom_delay_us(CONFIG_CC_DEBUG_HALF_CYCLE_US);

        gpio_set_level(_CC_PIN, 0);
        esp_rom_delay_us(CONFIG_CC_DEBUG_HALF_CYCLE_US);
    }
    taskEXIT_CRITICAL(&cc_spinlock);

    // After the last input byte, DD must be released, since the response
    // phase is driven by the chip from this point on.
    if (release_dd)
    {
        gpio_set_direction(_DD_PIN, GPIO_MODE_INPUT);
        dd_direction = true; // true = DD input
    }
}

// Atomic bit-banging (interrupts disabled)
/**
 * Receive a single byte from the bus (bit-banging).
 * Reads the data the chip drives on the DD line during clocking.
 */
uint8_t CC_interface::cc_receive_byte_raw()
{
    uint8_t out_byte = 0;

    // The raw read does not perform a ready-wait.
    // It is only used after cc_wait_ready(), or to read subsequent bytes
    // of the same response sequence.
    if (dd_direction != true) {
        gpio_set_direction(_DD_PIN, GPIO_MODE_INPUT);
        dd_direction = true;
        esp_rom_delay_us(CONFIG_CC_DEBUG_HALF_CYCLE_US);
    }

    taskENTER_CRITICAL(&cc_spinlock);
    // The debug interface transfers bytes MSB-first.
    // The chip drives a bit on the rising edge; the ESP32 samples the stable
    // level right before the falling edge.
    for (uint8_t i = 0; i < 8; i++) {
        gpio_set_level(_CC_PIN, 1);
        esp_rom_delay_us(CONFIG_CC_DEBUG_HALF_CYCLE_US);

        out_byte <<= 1;
        if (gpio_get_level(_DD_PIN)) {
            out_byte |= 0x01;
        }

        gpio_set_level(_CC_PIN, 0);
        esp_rom_delay_us(CONFIG_CC_DEBUG_HALF_CYCLE_US);
    }
    taskEXIT_CRITICAL(&cc_spinlock);

    // ESP_LOGI("DEBUG", "Receive Byte: 0x%02X", out_byte);
    return out_byte;
}

esp_err_t CC_interface::cc_receive_response(uint8_t *out, size_t len, uint32_t timeout_us)
{
    if (out == nullptr || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    // The ready-wait is performed once per response sequence.
    // This matters for commands with 2+ output bytes, e.g. GET_CHIP_ID.
    esp_err_t err = cc_wait_ready(timeout_us);
    if (err != ESP_OK) {
        return err;
    }

    for (size_t i = 0; i < len; i++) {
        out[i] = cc_receive_byte_raw();
    }

    return ESP_OK;
}

esp_err_t CC_interface::cc_wait_ready(uint32_t timeout_us)
{
    if (dd_direction != true) {
        gpio_set_direction(_DD_PIN, GPIO_MODE_INPUT);
        dd_direction = true;
    }

    // After the last input byte, the chip needs a short delay to switch
    // DD to an output on its side.
    esp_rom_delay_us(10);

    const int64_t deadline = esp_timer_get_time() + timeout_us;

    // Per SWRU191F: DD = 1 means "not ready", DD = 0 means "ready".
    while (gpio_get_level(_DD_PIN)) {
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGE("DEBUG", "Debug response timeout: DD stayed high");
            return ESP_ERR_TIMEOUT;
        }

        taskENTER_CRITICAL(&cc_spinlock);
        // If the response isn't ready yet, exactly 8 clock pulses must be
        // issued before checking the DD level again.
        for (uint8_t i = 0; i < 8; i++) {
            gpio_set_level(_CC_PIN, 1);
            esp_rom_delay_us(CONFIG_CC_DEBUG_HALF_CYCLE_US);
            gpio_set_level(_CC_PIN, 0);
            esp_rom_delay_us(CONFIG_CC_DEBUG_HALF_CYCLE_US);
        }
        taskEXIT_CRITICAL(&cc_spinlock);
    }

    return ESP_OK;
}

/**
 * Enter debug mode.
 * The TI spec requires two clock pulses on CC while RESET_N is held low.
 */
void CC_interface::enable_cc_debug()
{
    // Make sure the clock line starts low.
    gpio_set_level(_CC_PIN, 0);
    // Удерживаем RESET_N в LOW (по умолчанию 2 мс под RC 2.7 кОм + 1 нФ, SWRU197H)
    gpio_set_level(_RESET_PIN, 0);
    esp_rom_delay_us(CONFIG_CC_RESET_PULSE_MS * 1000);

    // Make sure DD is an output.
    if (dd_direction != false)
    {
        gpio_set_direction(_DD_PIN, GPIO_MODE_OUTPUT);
        dd_direction = false;
    }

    // Hold DD low during the reset sequence.
    // Entering debug mode is triggered by two falling edges on CC while RESET is low.
    gpio_set_level(_DD_PIN, 0);
    esp_rom_delay_us(10);

    // Generate exactly two pulses on the clock line (CC).
    for (int i = 0; i < 2; i++) 
    {
        gpio_set_level(_CC_PIN, 1); 
        esp_rom_delay_us(20);
        gpio_set_level(_CC_PIN, 0);  
        esp_rom_delay_us(20);
    }

    // После отпускания RESET_N чип входит в режим отладки (CPU остановлен, PC = 0x0000)
    gpio_set_level(_RESET_PIN, 1);
    esp_rom_delay_us(CONFIG_CC_RESET_PULSE_MS * 1000);
}

/**
 * Аппаратный сброс целевого чипа через линию RESET_N.
 */
void CC_interface::reset_cc()
{
    // Удерживаем RESET_N в LOW достаточное время с учётом RC-цепи на плате цели
    gpio_set_level(_RESET_PIN, 0);
    esp_rom_delay_us(CONFIG_CC_RESET_PULSE_MS * 1000);

    // Отпускаем RESET_N и ждём стабилизации логики/генератора
    gpio_set_level(_RESET_PIN, 1);
    esp_rom_delay_us(CONFIG_CC_RESET_PULSE_MS * 1000);
}

/**
 * Halt the target CPU (enter halt mode).
 * Per the TI spec, entering debug mode already halts the CPU automatically.
 */
void CC_interface::debug_halt()
{
    uint8_t status = 0;

    // HALT (0x44): no input bytes, response = debug status byte
    // (same response shape as RESUME/CHIP_ERASE).
    cc_send_byte(0x44, true);
    last_error = cc_receive_response(&status, 1, CC_DEBUG_TIMEOUT_US);

    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "HALT command failed: %s", esp_err_to_name(last_error));
    }
}
/**
 * Resume program execution on the CC2530.
 * Takes the chip out of halt mode, with a timeout guard.
 */
void CC_interface::debug_resume()
{
    uint8_t status = 0;

    // RESUME (0x4C): no input bytes, response = debug status byte.
    cc_send_byte(0x4C, true);
    last_error = cc_receive_response(&status, 1, CC_DEBUG_TIMEOUT_US);

    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "RESUME command failed: %s", esp_err_to_name(last_error));
    }
}

/**
 * Single-step execution.
 * Makes the 8051 core execute exactly one instruction.
 */
void CC_interface::debug_step()
{
    uint8_t result = 0;

    // STEP_INSTR (0x58): no input bytes. The CPU executes the next instruction
    // at PC and halts again immediately. Response = accumulator value after execution.
    cc_send_byte(0x58, true);
    last_error = cc_receive_response(&result, 1, CC_DEBUG_TIMEOUT_US);

    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "STEP_INSTR command failed: %s", esp_err_to_name(last_error));
    }
}

void CC_interface::set_hw_breakpoint(uint16_t address)
{
    uint8_t status = 0;

    // SET_HW_BRKPNT (0x38): 3 input bytes, format per SWRU191F 3.3.3.
    // Byte 1: [7:6 unused][5:4 breakpoint number][3 enable][2:0 address bits 18:16]
    // Byte 2: address bits 15:8
    // Byte 3: address bits 7:0
    //
    // Breakpoint #0, enable=1. Bits 18:16 (bank) are always 0 -
    // this function currently only supports addresses within the common
    // area (bank 0, 0x0000-0x7FFF).
    const uint8_t breakpoint_number = 0;
    const uint8_t enable = 1;
    const uint8_t byte1 = (breakpoint_number << 4) | (enable << 3); // bank bits = 0

    cc_send_byte(0x38, false);
    cc_send_byte(byte1, false);
    cc_send_byte((address >> 8) & 0xFF, false); // bits 15:8
    cc_send_byte(address & 0xFF, true);          // bits 7:0, last byte -> release DD

    last_error = cc_receive_response(&status, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "SET_HW_BRKPNT failed: %s", esp_err_to_name(last_error));
    }
}

void CC_interface::disable_hw_breakpoint()
{
    uint8_t status = 0;

    // Same SET_HW_BRKPNT (0x38), with enable=0 (bit 3 = 0).
    // The breakpoint number and address are irrelevant when disabling.
    const uint8_t breakpoint_number = 0;
    const uint8_t byte1 = (breakpoint_number << 4); // enable = 0

    cc_send_byte(0x38, false);
    cc_send_byte(byte1, false);
    cc_send_byte(0x00, false);
    cc_send_byte(0x00, true);

    last_error = cc_receive_response(&status, 1, CC_DEBUG_TIMEOUT_US);
    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "SET_HW_BRKPNT (disable) failed: %s", esp_err_to_name(last_error));
    }
}

uint16_t CC_interface::read_pc()
{
    uint8_t pc_bytes[2] = {0, 0};

    // GET_PC (0x28): no input bytes, returns 2 bytes - the 16-bit program counter.
    // Replaces an earlier LCALL+stack+SP/ACC/R0-restore workaround with a
    // dedicated debug command that touches no CPU register.
    cc_send_byte(0x28, true);
    last_error = cc_receive_response(pc_bytes, 2, CC_DEBUG_TIMEOUT_US);

    if (last_error != ESP_OK) {
        ESP_LOGE("DEBUG", "GET_PC failed: %s", esp_err_to_name(last_error));
        return 0;
    }

    // Byte order: MSB first (confirmed by test: writing PC via LJMP and
    // reading it back with GET_PC round-trips correctly).
    return ((uint16_t)pc_bytes[0] << 8) | pc_bytes[1];
}

// Reads R0-R7 from the currently active register bank.
void CC_interface::read_r0_r7(uint8_t* buffer) {
    // 1. Save the original ACC, since reading memory below will overwrite it.
    uint8_t orig_acc = read_sfr(0xE0);

    // 2. Read PSW (Program Status Word), located at SFR address 0xD0.
    uint8_t psw = read_sfr(0xD0);

    // 3. Compute the active register bank (bits 3 and 4 of PSW).
    uint8_t bank = (psw >> 3) & 0x03;

    // 4. Find the bank's base direct address in internal RAM.
    uint8_t start_addr = bank * 8;

    // 5. Read the registers one byte at a time via the debug channel.
    // MOV A,direct (0xE5) - direct read of R0-R7 from the DATA space (0x00-0x1F).
    // The value is returned immediately by DEBUG_INSTR_2B.
    for (uint8_t i = 0; i < 8; i++) {
        buffer[i] = opcode(0xE5, start_addr + i);
    }

    // 6. Restore the original ACC.
    opcode(0x75, 0xE0, orig_acc); // MOV ACC, #orig_acc
}

// ==========================================
//  ПОДДЕРЖКА SECONDARY IEEE MAC (flash_size - 24)
// ==========================================

bool CC_interface::is_mac_erased(const uint8_t mac[8])
{
    if (mac == nullptr) {
        return true;
    }
    for (int i = 0; i < 8; i++) {
        if (mac[i] != 0xFF) {
            return false;
        }
    }
    return true;
}

uint32_t CC_interface::get_secondary_mac_address() const
{
    // Secondary IEEE MAC располагается в последних 8 байтах перед 16-байтным блоком Lock Bits
    // на верхней странице Flash (flash_size - 24, выровнен по 4 байта для контроллера Flash).
    if (detected_flash_bytes_ < 2048UL) {
        return 0;
    }
    return detected_flash_bytes_ - 24UL;
}

bool CC_interface::read_secondary_mac(uint8_t out_mac[8])
{
    uint32_t addr = get_secondary_mac_address();
    if (addr == 0) {
        secondary_mac_valid = false;
        secondary_mac_is_set = false;
        return false;
    }

    uint8_t buf[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (read_code_memory(addr, 8, buf) != 0) {
        secondary_mac_valid = false;
        secondary_mac_is_set = false;
        return false;
    }

    std::memcpy(secondary_mac, buf, 8);
    secondary_mac_valid = true;
    secondary_mac_is_set = !is_mac_erased(buf);
    if (out_mac != nullptr) {
        std::memcpy(out_mac, buf, 8);
    }
    return true;
}

bool CC_interface::write_secondary_mac(const uint8_t mac[8])
{
    uint32_t addr = get_secondary_mac_address();
    if (addr == 0 || mac == nullptr) {
        last_error = ESP_ERR_INVALID_ARG;
        return false;
    }

    uint8_t buf[8];
    std::memcpy(buf, mac, 8);
    if (write_code_memory(addr, 8, buf) != 0) {
        return false;
    }

    std::memcpy(secondary_mac, buf, 8);
    secondary_mac_valid = true;
    secondary_mac_is_set = !is_mac_erased(buf);
    return true;
}
