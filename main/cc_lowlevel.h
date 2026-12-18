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

#pragma once

#include <stdint.h>
#include <stddef.h>
#include "sdkconfig.h"
#include "driver/gpio.h" // Нативный драйвер GPIO ESP-IDF

// Callback function pointer type for progress updates (0-100%)
typedef void (*callbackPtr)(uint8_t percent);

// Flash loader code (8051 assembly machine code injected into RAM)
// This small program moves data from RAM (0x0000) to the flash controller.
#pragma pack(push, 1) // Prevent the compiler from adding padding
struct CC_Loader {
    uint8_t mov_dptr[3];      // 90 00 00        MOV DPTR,#0x0000
    uint8_t mov_r5[2];        // 7D nn           MOV R5,#count

    // === loop_word (DJNZ target) ===
    uint8_t read_word[12];    // 4x (MOVX A,@DPTR; MOV Rx,A; INC DPTR) -> R2,R3,R4,R6
    uint8_t save_dptr[4];     // MOV R0,DPL; MOV R1,DPH  (save buffer position)

    uint8_t arm_write[6];     // MOV DPTR,#0x6270; MOV A,#0x02; MOVX @DPTR,A  (FCTL=WRITE)

    uint8_t set_fwdata[3];    // MOV DPTR,#0x6273  (FWDATA - fixed address)
    uint8_t push_bytes[8];    // 4x (MOV A,Rx; MOVX @DPTR,A) -> R2,R3,R4,R6

    uint8_t set_fctl_1[3];    // MOV DPTR,#0x6270
    uint8_t wait_full[4];     // MOVX A,@DPTR; JB ACC.6,-4

    uint8_t restore_dptr[4];  // MOV DPL,R0; MOV DPH,R1  (restore buffer position)

    uint8_t djnz_r5[2];       // DJNZ R5, loop_word

    uint8_t set_fctl_2[3];    // MOV DPTR,#0x6270
    uint8_t wait_busy[4];     // MOVX A,@DPTR; JB ACC.7,-4

    uint8_t trap[1];          // A5
};
// Total: 59 bytes
#pragma pack(pop)


class CC_interface
{
  public:

    struct ChipDetails {
    uint16_t number;     // Chip number (2530, 2541, etc.)
    uint8_t version;     // Revision (CHVER)
    uint16_t flash_size; // Flash size in KB (32, 64, 128, 256)
    uint8_t sram_size;   // SRAM size in KB (1, 2, 4, 8, etc.)
    bool has_usb;        // Hardware USB present
    };

    /**
     * Initialize the CC interface
     * @param CC Clock pin
     * @param DD Data pin
     * @param RESET Reset pin
     * @return Device ID (16-bit)
     */
    uint16_t begin(uint8_t CC, uint8_t DD, uint8_t RESET);

    // Set a callback function for progress updates (0-100%)
    void set_callback(callbackPtr callBack = nullptr);

    // Write the full 16-byte lock-bit page (page locks + DBGLOCK)
    uint8_t write_lock_page(const uint8_t lock_data[16]);
    uint8_t lock_chip_full(); // Convenience helper: locks every page + DBGLOCK=0

    // Perform a full chip erase (unlocks the chip)
    uint8_t erase_chip();

    // --- Memory Access ---
    uint8_t read_code_memory(uint32_t address, int len, uint8_t buffer[]);
    void read_xdata_memory(uint16_t address, uint16_t len, uint8_t buffer[]);
    void write_xdata_memory(uint16_t address, uint16_t len, uint8_t buffer[]);

    // --- Core Functions ---
    void set_pc(uint16_t address);
    uint8_t clock_init(); // Initialize the debug clock

    uint8_t erase_flash_page(uint8_t page_num);

    // Write firmware to flash (code memory)
    uint8_t write_code_memory(uint32_t address, int len, uint8_t buffer[]);

    // --- Low Level Operations ---
    uint8_t opcode(uint8_t opCode);
    uint8_t opcode(uint8_t opCode, uint8_t opCode1);
    uint8_t opcode(uint8_t opCode, uint8_t opCode1, uint8_t opCode2);
    uint8_t WR_CONFIG(uint8_t config);
    uint8_t RD_CONFIG();

    // --- Info & Detection ---
    uint16_t get_chip_id();
    ChipDetails read_chip_info();

    // --- Поддержка Secondary IEEE MAC (flash_size - 24, Вариант B) ---
    uint8_t secondary_mac[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    bool secondary_mac_valid = false;
    bool secondary_mac_is_set = false;
    static bool is_mac_erased(const uint8_t mac[8]);
    uint32_t get_secondary_mac_address() const;
    bool read_secondary_mac(uint8_t out_mac[8]);
    bool write_secondary_mac(const uint8_t mac[8]);

    // --- DEBUGGER FUNCTIONS ---
    void debug_halt();             // Halt the CPU
    void debug_resume();           // Resume execution
    void debug_step();             // Execute a single instruction
    uint8_t get_status_byte();     // Read the debug status register
    uint8_t read_sfr(uint8_t sfr_addr); // Read a Special Function Register
    void write_sfr(uint8_t sfr_addr, uint8_t value); // Write a Special Function Register
    uint16_t read_pc();            // Read the program counter
    void read_r0_r7(uint8_t* buffer);   // Read the current register bank (R0-R7)

    // Hardware breakpoints
    void set_hw_breakpoint(uint16_t address);
    void disable_hw_breakpoint();
    // -------------------------

    void cc_send_byte(uint8_t in_byte, bool release_dd);
    void enable_cc_debug();
    void reset_cc();
    uint8_t cc_receive_byte_raw();
    esp_err_t cc_receive_response(uint8_t *out, size_t len, uint32_t timeout_us);
    esp_err_t cc_wait_ready(uint32_t timeout_us);

    esp_err_t get_last_error() const;
    bool ok() const;

  private:
    bool dd_direction = false; // DD line direction (false=OUT, true=IN)
    int32_t last_erased_page_ = -1;  // -1 = nothing erased yet in the current session
    uint32_t detected_flash_bytes_ = 0; // Объём Flash обнаруженного чипа в байтах

    esp_err_t last_error = ESP_OK;

    // Pins default to GPIO_NUM_NC (Not Connected) until begin() is called
    gpio_num_t _CC_PIN = GPIO_NUM_NC;
    gpio_num_t _DD_PIN = GPIO_NUM_NC;
    gpio_num_t _RESET_PIN = GPIO_NUM_NC;

    CC_Loader loader; // Each instance owns its own loader object
    callbackPtr _callback = nullptr;
};

// Global instance, accessible from other modules (main.cpp, etc.)
extern CC_interface cc;
