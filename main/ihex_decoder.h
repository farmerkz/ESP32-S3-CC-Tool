/*
 * ESP32-S3-CC-Tool — Потоковый декодер прошивок (.bin и Intel HEX)
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#pragma once

#include <cstddef>
#include <cstdint>

enum class FirmwareFormat : uint8_t {
    AUTO = 0,
    BIN  = 1,
    HEX  = 2,
};

// Потоковый декодер плоских бинарных образов (.bin) и Intel HEX (.hex)
// напрямую в предварительно выделенный целевой буфер (например, в PSRAM).
class FirmwareStreamDecoder {
public:
    FirmwareStreamDecoder() = default;

    // Сбрасывает состояние и подготавливает декодер к приёму нового образа.
    void begin(uint8_t *dst_buf, size_t max_size, FirmwareFormat forced_format = FirmwareFormat::AUTO);

    // Подаёт очередную порцию входных байтов из сетевого потока.
    bool feed(const uint8_t *data, size_t len);

    // Завершает разбор и проверяет целостность образа (наличие данных и EOF для HEX).
    bool finish();

    size_t imageSize() const;
    FirmwareFormat detectedFormat() const { return _resolved_format; }
    const char *lastError() const { return _error; }

private:
    bool feedAutoByte(uint8_t b);
    bool flushProbeAsBin();
    bool feedBin(const uint8_t *data, size_t len);
    bool feedHexByte(uint8_t b);
    bool parseHexLine();
    void setError(const char *msg);

    uint8_t *_dst_buf = nullptr;
    size_t _max_size = 0;

    FirmwareFormat _resolved_format = FirmwareFormat::AUTO;
    bool _has_error = false;
    char _error[128] = {0};

    // Буфер автоопределения формата (поддержка UTF-8 BOM и ведущих пробелов)
    uint8_t _probe_buf[64] = {0};
    size_t _probe_len = 0;
    uint8_t _bom_state = 0; // 0=начало, 1=0xEF, 2=0xEF 0xBB, 3=BOM распознан или проверен

    // Состояние BIN
    size_t _bin_size = 0;

    // Состояние HEX
    char _line_buf[600] = {0};
    size_t _line_len = 0;
    size_t _line_no = 0;
    uint32_t _ext_addr = 0;
    size_t _hex_max_addr = 0;
    bool _eof_seen = false;
    bool _has_data = false;
};
