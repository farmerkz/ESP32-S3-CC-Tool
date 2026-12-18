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

/**
 * ihex_parser.js
 *
 * Self-contained module: parses Intel HEX (.hex) into a flat binary image
 * and auto-detects the file format (.bin is passed through as-is, .hex is
 * parsed). Does not depend on the rest of script.js - loaded via its own
 * <script src="ihex_parser.js"></script> tag in index.html.
 *
 * Public API:
 *   prepareFirmwareForUpload(file) -> Promise<{ bytes, format, baseAddress }>
 *   parseIntelHex(hexText)         -> { data: Uint8Array, baseAddress: number }
 *   looksLikeIntelHex(arrayBuffer) -> boolean
 */

// Intel HEX record types (the TT field of each line)
const IHEX_TYPE_DATA               = 0x00;
const IHEX_TYPE_EOF                = 0x01;
const IHEX_TYPE_EXT_SEGMENT_ADDR   = 0x02; // rare, mostly seen from x86 toolchains
const IHEX_TYPE_START_SEGMENT_ADDR = 0x03; // entry point address (for a debugger, ignored when flashing)
const IHEX_TYPE_EXT_LINEAR_ADDR    = 0x04; // standard way to address > 64KB (IAR uses this too)
const IHEX_TYPE_START_LINEAR_ADDR  = 0x05; // same idea, ignored when flashing

/**
 * Checks the first meaningful byte of the file's content: a valid Intel HEX
 * file always starts every line with ':' (0x3A). CC253x/4x binaries start
 * with an 8051 opcode (LJMP, etc.), which practically never happens to be ':'.
 */
function looksLikeIntelHex(arrayBuffer) {
    const bytes = new Uint8Array(arrayBuffer);
    for (let i = 0; i < bytes.length; i++) {
        const b = bytes[i];
        if (b === 0x0D || b === 0x0A || b === 0x20 || b === 0x09) continue; // skip whitespace/line breaks
        return b === 0x3A; // ':'
    }
    return false;
}

/**
 * Parses Intel HEX text into a flat Uint8Array.
 * Gaps between non-contiguous data records are filled with 0xFF (the state
 * of erased flash). Throws an Error with the line number on a bad checksum
 * or malformed record.
 *
 * @param {string} hexText - the full contents of the .hex file
 * @returns {{ data: Uint8Array, baseAddress: number }}
 *   data        - the firmware bytes; data[0] corresponds to baseAddress
 *   baseAddress - the lowest address seen across all data records
 */
function parseIntelHex(hexText) {
    const lines = hexText.split(/\r\n|\r|\n/);

    let extendedAddr = 0;      // upper address bits (from a type 02 or 04 record)
    let minAddr = Infinity;
    let maxAddr = -Infinity;
    const chunks = []; // { addr: number, bytes: number[] }
    let eofSeen = false;

    for (let lineNo = 0; lineNo < lines.length; lineNo++) {
        const line = lines[lineNo].trim();
        if (line.length === 0) continue;

        if (line[0] !== ':') {
            throw new Error(`Invalid line ${lineNo + 1}: does not start with ':'`);
        }

        const bytes = [];
        for (let i = 1; i + 1 < line.length; i += 2) {
            const byteVal = parseInt(line.substring(i, i + 2), 16);
            if (Number.isNaN(byteVal)) {
                throw new Error(`Line ${lineNo + 1}: invalid hex character at position ${i}`);
            }
            bytes.push(byteVal);
        }

        if (bytes.length < 5) {
            throw new Error(`Line ${lineNo + 1}: record is too short`);
        }

        const byteCount = bytes[0];
        const addr = (bytes[1] << 8) | bytes[2];
        const recordType = bytes[3];
        const data = bytes.slice(4, 4 + byteCount);
        const checksum = bytes[4 + byteCount];

        if (data.length !== byteCount) {
            throw new Error(`Line ${lineNo + 1}: data length does not match the declared count (${data.length} != ${byteCount})`);
        }

        // Checksum: two's complement of the sum of all preceding bytes (mod 256)
        let sum = byteCount + bytes[1] + bytes[2] + recordType;
        for (const d of data) sum += d;
        const computedChecksum = (0x100 - (sum & 0xFF)) & 0xFF;

        if (computedChecksum !== checksum) {
            throw new Error(`Line ${lineNo + 1}: invalid checksum (expected 0x${computedChecksum.toString(16)}, got 0x${checksum.toString(16)})`);
        }

        switch (recordType) {
            case IHEX_TYPE_DATA: {
                const fullAddr = extendedAddr + addr;
                chunks.push({ addr: fullAddr, bytes: data });
                if (fullAddr < minAddr) minAddr = fullAddr;
                if (fullAddr + data.length - 1 > maxAddr) maxAddr = fullAddr + data.length - 1;
                break;
            }
            case IHEX_TYPE_EOF:
                eofSeen = true;
                break;
            case IHEX_TYPE_EXT_SEGMENT_ADDR:
                extendedAddr = ((data[0] << 8) | data[1]) << 4;
                break;
            case IHEX_TYPE_EXT_LINEAR_ADDR:
                extendedAddr = ((data[0] << 8) | data[1]) << 16;
                break;
            case IHEX_TYPE_START_SEGMENT_ADDR:
            case IHEX_TYPE_START_LINEAR_ADDR:
                // Entry point address for a debugger - not needed when flashing, ignore it.
                break;
            default:
                console.warn(`ihex_parser: unknown record type 0x${recordType.toString(16)} on line ${lineNo + 1}, skipped`);
        }

        if (eofSeen) break;
    }

    if (!eofSeen) {
        throw new Error('The file has no EOF record (0x01) - it may be truncated');
    }
    if (chunks.length === 0) {
        throw new Error('The file has no data records');
    }

    const size = maxAddr - minAddr + 1;
    const out = new Uint8Array(size).fill(0xFF); // untouched regions = erased flash state

    for (const chunk of chunks) {
        out.set(chunk.bytes, chunk.addr - minAddr);
    }

    return { data: out, baseAddress: minAddr };
}

/**
 * Main entry point: takes a File (from <input type="file"> or drag & drop),
 * auto-detects .bin vs .hex from its content, and returns a flat byte array
 * ready to upload.
 *
 * @param {File} file
 * @returns {Promise<{ bytes: Uint8Array, format: 'bin'|'hex', baseAddress: number }>}
 */
function prepareFirmwareForUpload(file) {
    return new Promise((resolve, reject) => {
        const reader = new FileReader();

        reader.onerror = () => reject(new Error('Could not read the file'));

        reader.onload = () => {
            const buffer = reader.result;

            try {
                if (looksLikeIntelHex(buffer)) {
                    const text = new TextDecoder('utf-8').decode(buffer);
                    const { data, baseAddress } = parseIntelHex(text);
                    resolve({ bytes: data, format: 'hex', baseAddress });
                } else {
                    resolve({ bytes: new Uint8Array(buffer), format: 'bin', baseAddress: 0 });
                }
            } catch (err) {
                reject(err);
            }
        };

        reader.readAsArrayBuffer(file);
    });
}