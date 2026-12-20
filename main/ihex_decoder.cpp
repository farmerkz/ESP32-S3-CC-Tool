/*
 * ESP32-S3-CC-Tool — Потоковый декодер прошивок (.bin и Intel HEX)
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#include "ihex_decoder.h"

#include <cstdio>
#include <cstring>

namespace {

int hexNibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    return -1;
}

bool parseHexByte(const char *p, uint8_t &out) {
    int hi = hexNibble(p[0]);
    int lo = hexNibble(p[1]);
    if (hi < 0 || lo < 0) return false;
    out = static_cast<uint8_t>((hi << 4) | lo);
    return true;
}

} // namespace

void FirmwareStreamDecoder::setError(const char *msg) {
    if (_has_error) return;
    _has_error = true;
    snprintf(_error, sizeof(_error), "%s", msg ? msg : "Unknown decode error");
}

void FirmwareStreamDecoder::begin(uint8_t *dst_buf, size_t max_size, FirmwareFormat forced_format) {
    _dst_buf = dst_buf;
    _max_size = max_size;
    _resolved_format = forced_format;
    _has_error = false;
    _error[0] = '\0';

    _probe_len = 0;
    _bom_state = 0;
    _bin_size = 0;

    _line_len = 0;
    _line_no = 0;
    _ext_addr = 0;
    _hex_max_addr = 0;
    _eof_seen = false;
    _has_data = false;

    if (!_dst_buf || _max_size == 0) {
        setError("Target PSRAM buffer is not initialized");
        return;
    }

    if (_resolved_format == FirmwareFormat::HEX) {
        // Незанятые области Flash при прошивке из HEX должны содержать 0xFF
        std::memset(_dst_buf, 0xFF, _max_size);
    }
}

bool FirmwareStreamDecoder::flushProbeAsBin() {
    _resolved_format = FirmwareFormat::BIN;
    if (_probe_len == 0) return true;
    return feedBin(_probe_buf, _probe_len);
}

bool FirmwareStreamDecoder::feedAutoByte(uint8_t b) {
    // 1. Проверяем возможный UTF-8 BOM (EF BB BF) в самом начале файла
    if (_probe_len == 0 && _bom_state == 0 && b == 0xEF) {
        _probe_buf[_probe_len++] = b;
        _bom_state = 1;
        return true;
    }
    if (_bom_state == 1) {
        if (b == 0xBB) {
            _probe_buf[_probe_len++] = b;
            _bom_state = 2;
            return true;
        }
        // Это не BOM, а сырой бинарный файл, начинающийся с 0xEF
        _bom_state = 3;
        if (!flushProbeAsBin()) return false;
        return feedBin(&b, 1);
    }
    if (_bom_state == 2) {
        if (b == 0xBF) {
            _probe_buf[_probe_len++] = b;
            _bom_state = 3;
            return true;
        }
        _bom_state = 3;
        if (!flushProbeAsBin()) return false;
        return feedBin(&b, 1);
    }

    _bom_state = 3;

    // 2. Пропускаем ведущие пробелы и переводы строк перед первым ':'
    if (b == ' ' || b == '\t' || b == '\r' || b == '\n') {
        if (_probe_len < sizeof(_probe_buf)) {
            _probe_buf[_probe_len++] = b;
            return true;
        }
        // Более 64 пробелов подряд: сбрасываем как BIN
        if (!flushProbeAsBin()) return false;
        return feedBin(&b, 1);
    }

    // 3. Если первый значимый байт ':' — это Intel HEX
    if (b == ':') {
        _resolved_format = FirmwareFormat::HEX;
        std::memset(_dst_buf, 0xFF, _max_size);
        return feedHexByte(b);
    }

    // 4. Иначе это плоский .bin (сохраняем все буферизованные байты без потерь)
    if (!flushProbeAsBin()) return false;
    return feedBin(&b, 1);
}

bool FirmwareStreamDecoder::feedBin(const uint8_t *data, size_t len) {
    if (len == 0) return true;
    if (len > _max_size || _bin_size > (_max_size - len)) {
        setError("BIN firmware exceeds 256 KB buffer");
        return false;
    }
    std::memcpy(_dst_buf + _bin_size, data, len);
    _bin_size += len;
    return true;
}

bool FirmwareStreamDecoder::parseHexLine() {
    // Обрезаем пробелы/табы с обоих концов строки
    size_t start = 0;
    while (start < _line_len && (_line_buf[start] == ' ' || _line_buf[start] == '\t')) {
        start++;
    }
    size_t end = _line_len;
    while (end > start && (_line_buf[end - 1] == ' ' || _line_buf[end - 1] == '\t')) {
        end--;
    }

    _line_no++;
    size_t len = end - start;
    if (len == 0) {
        return true; // Пустая строка допускается
    }

    // Игнорируем возможные хвостовые строки после EOF
    if (_eof_seen) {
        return true;
    }

    const char *line = _line_buf + start;
    if (line[0] != ':') {
        char msg[128];
        snprintf(msg, sizeof(msg), "HEX line %zu: missing ':' prefix", _line_no);
        setError(msg);
        return false;
    }

    size_t hex_chars = len - 1;
    if (hex_chars < 10 || (hex_chars % 2) != 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "HEX line %zu: invalid record length", _line_no);
        setError(msg);
        return false;
    }

    size_t total_bytes = hex_chars / 2;
    uint8_t raw[260]; // 4 (заголовок) + 255 (макс. payload) + 1 (CRC) = 260
    if (total_bytes > sizeof(raw)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "HEX line %zu: record too large", _line_no);
        setError(msg);
        return false;
    }

    uint8_t checksum_sum = 0;
    for (size_t i = 0; i < total_bytes; i++) {
        if (!parseHexByte(line + 1 + i * 2, raw[i])) {
            char msg[128];
            snprintf(msg, sizeof(msg), "HEX line %zu: invalid hex character", _line_no);
            setError(msg);
            return false;
        }
        checksum_sum = static_cast<uint8_t>(checksum_sum + raw[i]);
    }

    if (checksum_sum != 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "HEX line %zu: checksum mismatch", _line_no);
        setError(msg);
        return false;
    }

    uint8_t byte_count = raw[0];
    if (total_bytes != static_cast<size_t>(byte_count) + 5) {
        char msg[128];
        snprintf(msg, sizeof(msg), "HEX line %zu: byte count mismatch", _line_no);
        setError(msg);
        return false;
    }

    uint16_t addr16 = static_cast<uint16_t>((static_cast<uint16_t>(raw[1]) << 8) | raw[2]);
    uint8_t rec_type = raw[3];
    const uint8_t *payload = raw + 4;

    switch (rec_type) {
        case 0x00: { // Data
            uint32_t full_addr = _ext_addr + addr16;
            if (byte_count > 0) {
                if (full_addr > _max_size || static_cast<size_t>(byte_count) > (_max_size - full_addr)) {
                    char msg[128];
                    snprintf(msg, sizeof(msg), "HEX line %zu: address 0x%05lX exceeds 256 KB",
                             _line_no, static_cast<unsigned long>(full_addr));
                    setError(msg);
                    return false;
                }
                std::memcpy(_dst_buf + full_addr, payload, byte_count);
                size_t end_addr = static_cast<size_t>(full_addr) + byte_count;
                if (end_addr > _hex_max_addr) {
                    _hex_max_addr = end_addr;
                }
                _has_data = true;
            }
            break;
        }
        case 0x01: // EOF
            _eof_seen = true;
            break;
        case 0x02: // Extended Segment Address
            if (byte_count != 2) {
                setError("HEX record 0x02 must have 2 bytes");
                return false;
            }
            _ext_addr = (static_cast<uint32_t>((payload[0] << 8) | payload[1])) << 4;
            break;
        case 0x04: // Extended Linear Address
            if (byte_count != 2) {
                setError("HEX record 0x04 must have 2 bytes");
                return false;
            }
            _ext_addr = (static_cast<uint32_t>((payload[0] << 8) | payload[1])) << 16;
            break;
        case 0x03: // Start Segment Address (игнорируем при прошивке)
        case 0x05: // Start Linear Address (игнорируем при прошивке)
            break;
        default:
            // Неизвестный тип записи пропускается аналогично JS-парсеру
            break;
    }

    return true;
}

bool FirmwareStreamDecoder::feedHexByte(uint8_t b) {
    if (b == '\r' || b == '\n') {
        if (_line_len > 0) {
            bool ok = parseHexLine();
            _line_len = 0;
            return ok;
        }
        return true;
    }

    if (_line_len >= sizeof(_line_buf) - 1) {
        setError("HEX line too long");
        return false;
    }
    _line_buf[_line_len++] = static_cast<char>(b);
    return true;
}

bool FirmwareStreamDecoder::feed(const uint8_t *data, size_t len) {
    if (_has_error) return false;
    if (!data || len == 0) return true;

    size_t i = 0;
    while (_resolved_format == FirmwareFormat::AUTO && i < len) {
        if (!feedAutoByte(data[i++])) return false;
    }

    if (i >= len) return true;

    if (_resolved_format == FirmwareFormat::BIN) {
        return feedBin(data + i, len - i);
    }

    // FirmwareFormat::HEX
    for (; i < len; i++) {
        if (!feedHexByte(data[i])) return false;
    }
    return true;
}

bool FirmwareStreamDecoder::finish() {
    if (_has_error) return false;

    if (_resolved_format == FirmwareFormat::AUTO) {
        // Если пришли только пробелы или BOM, проверяем непустоту
        if (_probe_len == 0 || (_bom_state == 3 && _probe_len <= 3)) {
            setError("Empty firmware image");
            return false;
        }
        // Если были значащие пробелы — считаем BIN, иначе пустота
        bool only_ws = true;
        for (size_t i = 0; i < _probe_len; i++) {
            uint8_t b = _probe_buf[i];
            if (b != ' ' && b != '\t' && b != '\r' && b != '\n') {
                only_ws = false;
                break;
            }
        }
        if (only_ws) {
            setError("Empty firmware image");
            return false;
        }
        if (!flushProbeAsBin()) return false;
    }

    if (_resolved_format == FirmwareFormat::BIN) {
        if (_bin_size == 0) {
            setError("Empty firmware image");
            return false;
        }
        return true;
    }

    // FirmwareFormat::HEX: доразбираем последнюю строку без завершающего '\n'
    if (_line_len > 0) {
        if (!parseHexLine()) return false;
        _line_len = 0;
    }

    if (!_eof_seen) {
        setError("Intel HEX missing EOF record (0x01)");
        return false;
    }
    if (!_has_data || _hex_max_addr == 0) {
        setError("Intel HEX has no data records");
        return false;
    }

    return true;
}

size_t FirmwareStreamDecoder::imageSize() const {
    if (_resolved_format == FirmwareFormat::BIN) return _bin_size;
    if (_resolved_format == FirmwareFormat::HEX) return _hex_max_addr;
    return 0;
}
