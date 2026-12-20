/*
 * ESP32-S3-CC-Tool — Встроенный MCP-сервер (Streamable HTTP, JSON-RPC 2.0)
 * Поддерживает спецификацию MCP 2025-03-26: initialize, ping, tools/list, tools/call.
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#include "mcp_server.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/param.h>

#include "cJSON.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

#include "board_pins.h"
#include "cc_lowlevel.h"
#include "chip_ops.h"
#include "image_store.h"
#include "status_led.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char *TAG = "mcp_server";

extern uint8_t PIN_CC_CLK;
extern uint8_t PIN_CC_DATA;
extern uint8_t PIN_CC_RST;

namespace {

constexpr size_t kMaxMcpReqBytes = 32768;

// RAII-обёртка для буферов в куче
struct HeapBuf {
    uint8_t *ptr = nullptr;
    explicit HeapBuf(size_t sz) {
        if (sz > 0) ptr = static_cast<uint8_t *>(std::malloc(sz));
    }
    ~HeapBuf() {
        if (ptr) std::free(ptr);
    }
    HeapBuf(const HeapBuf &) = delete;
    HeapBuf &operator=(const HeapBuf &) = delete;
};

// RAII-захват мьютекса шины CC Debug
class McpBusGuard {
    bool _locked = false;
public:
    explicit McpBusGuard(TickType_t timeout = pdMS_TO_TICKS(500)) {
        _locked = ccBusTryLock(timeout);
    }
    ~McpBusGuard() {
        if (_locked) ccBusUnlock();
    }
    bool locked() const { return _locked; }
};

int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool base64_decode(const char *src, uint8_t *dst, size_t dst_cap, size_t *out_len) {
    if (!src || !dst || !out_len) return false;
    *out_len = 0;

    uint32_t acc = 0;
    int bits = 0;
    int pad = 0;
    size_t out = 0;

    for (size_t i = 0; src[i] != '\0'; i++) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') {
            pad++;
            if (pad > 2) return false;
            continue;
        }
        if (pad > 0) return false; // данные после '=' запрещены
        int v = b64_val(c);
        if (v < 0) return false;

        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out >= dst_cap) return false;
            dst[out++] = static_cast<uint8_t>((acc >> bits) & 0xFF);
        }
    }

    if (pad == 0 && bits != 0 && (acc & ((1U << bits) - 1U)) != 0) {
        return false;
    }
    if (pad == 1 && bits != 2) return false;
    if (pad == 2 && bits != 4) return false;

    *out_len = out;
    return true;
}

size_t base64_encode(const uint8_t *src, size_t len, char *dst, size_t dst_size) {
    static const char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t req_len = ((len + 2) / 3) * 4;
    if (!dst || dst_size <= req_len) return 0;

    size_t out = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(src[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(src[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(src[i + 2]);

        dst[out++] = kB64[(v >> 18) & 0x3F];
        dst[out++] = kB64[(v >> 12) & 0x3F];
        dst[out++] = (i + 1 < len) ? kB64[(v >> 6) & 0x3F] : '=';
        dst[out++] = (i + 2 < len) ? kB64[v & 0x3F] : '=';
    }
    dst[out] = '\0';
    return out;
}

esp_err_t send_cjson_and_free(httpd_req_t *req, cJSON *root) {
    char *printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON serialization failed");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, printed, HTTPD_RESP_USE_STRLEN);
    cJSON_free(printed);
    return err;
}

cJSON *dup_id_or_null(const cJSON *id_item) {
    if (!id_item) return cJSON_CreateNull();
    return cJSON_Duplicate(id_item, 1);
}

esp_err_t send_jsonrpc_error(httpd_req_t *req, const cJSON *id_item, int code, const char *msg) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON_AddItemToObject(root, "id", dup_id_or_null(id_item));
    cJSON *err = cJSON_AddObjectToObject(root, "error");
    cJSON_AddNumberToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", msg ? msg : "Error");
    return send_cjson_and_free(req, root);
}

esp_err_t send_jsonrpc_result(httpd_req_t *req, const cJSON *id_item, cJSON *result) {
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON_AddItemToObject(root, "id", dup_id_or_null(id_item));
    cJSON_AddItemToObject(root, "result", result);
    return send_cjson_and_free(req, root);
}

esp_err_t send_tool_text(httpd_req_t *req, const cJSON *id_item, const char *text, bool is_error = false) {
    cJSON *res = cJSON_CreateObject();
    cJSON *content = cJSON_AddArrayToObject(res, "content");
    cJSON *entry = cJSON_CreateObject();
    cJSON_AddStringToObject(entry, "type", "text");
    cJSON_AddStringToObject(entry, "text", text ? text : "");
    cJSON_AddItemToArray(content, entry);
    cJSON_AddBoolToObject(res, "isError", is_error);
    return send_jsonrpc_result(req, id_item, res);
}

esp_err_t send_tool_json(httpd_req_t *req, const cJSON *id_item, cJSON *payload_obj, bool is_error = false) {
    char *json_str = cJSON_PrintUnformatted(payload_obj);
    cJSON_Delete(payload_obj);
    if (!json_str) {
        return send_tool_text(req, id_item, "Out of memory serializing tool response", true);
    }
    esp_err_t err = send_tool_text(req, id_item, json_str, is_error);
    cJSON_free(json_str);
    return err;
}

bool get_arg_str(const cJSON *args, const char *key, const char **out) {
    if (!cJSON_IsObject(args)) return false;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, key);
    if (!cJSON_IsString(item) || !item->valuestring) return false;
    *out = item->valuestring;
    return true;
}

bool get_arg_int(const cJSON *args, const char *key, int *out) {
    if (!cJSON_IsObject(args)) return false;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, key);
    if (!cJSON_IsNumber(item)) return false;
    *out = static_cast<int>(item->valuedouble);
    return true;
}

bool get_arg_bool(const cJSON *args, const char *key, bool default_val) {
    if (!cJSON_IsObject(args)) return default_val;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, key);
    if (cJSON_IsBool(item)) return cJSON_IsTrue(item);
    return default_val;
}

bool parse_hex_or_int(const cJSON *args, const char *key, uint32_t *out) {
    if (!cJSON_IsObject(args)) return false;
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(args, key);
    if (cJSON_IsNumber(item)) {
        if (item->valuedouble < 0) return false;
        *out = static_cast<uint32_t>(item->valuedouble);
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring && item->valuestring[0] != '\0') {
        char *endp = nullptr;
        unsigned long val = std::strtoul(item->valuestring, &endp, 16);
        if (endp != item->valuestring && *endp == '\0') {
            *out = static_cast<uint32_t>(val);
            return true;
        }
    }
    return false;
}

// Каталог из 18 инструментов MCP во Flash (.rodata), отдаётся чанками в tools/list без копирования в RAM
static const char kToolsListJson[] = R"MCP_TOOLS([
  {
    "name": "system_info",
    "description": "Get ESP32-S3-CC-Tool status: Wi-Fi mode/IP, default SSID, Web Auth user, PSRAM firmware/dump sizes, app version, and active OTA slot.",
    "inputSchema": { "type": "object", "properties": {}, "additionalProperties": false },
    "annotations": { "readOnlyHint": true, "destructiveHint": false, "idempotentHint": true }
  },
  {
    "name": "get_pins",
    "description": "Get current CC Debug GPIO assignments (clk/DC, data/DD, rst/RESET_N).",
    "inputSchema": { "type": "object", "properties": {}, "additionalProperties": false },
    "annotations": { "readOnlyHint": true, "destructiveHint": false, "idempotentHint": true }
  },
  {
    "name": "set_pins",
    "description": "Save safe ESP32-S3-SuperMini CC Debug GPIO pins to NVS and reboot. Safe pins: 1-2, 4-18, 21, 33-42, 47.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "clk": { "type": "integer", "description": "GPIO for DC (Clock)" },
        "data": { "type": "integer", "description": "GPIO for DD (Data)" },
        "rst": { "type": "integer", "description": "GPIO for RESET_N" },
        "confirm": { "type": "boolean", "description": "Must be true to apply and reboot" }
      },
      "required": ["clk", "data", "rst", "confirm"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": true, "idempotentHint": false }
  },
  {
    "name": "set_wifi",
    "description": "Save Wi-Fi STA SSID and password to NVS and reboot the ESP32-S3 board.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "ssid": { "type": "string", "minLength": 1, "maxLength": 32 },
        "pass": { "type": "string", "maxLength": 64 },
        "confirm": { "type": "boolean", "description": "Must be true to save and reboot" }
      },
      "required": ["ssid", "pass", "confirm"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": true, "idempotentHint": false }
  },
  {
    "name": "set_web_auth",
    "description": "Update HTTP Basic Auth username and password in NVS immediately without reboot.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "user": { "type": "string", "minLength": 1, "maxLength": 32, "description": "Must not contain ':'" },
        "pass": { "type": "string", "minLength": 1, "maxLength": 64 },
        "confirm": { "type": "boolean", "description": "Must be true to update credentials" }
      },
      "required": ["user", "pass", "confirm"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": true, "idempotentHint": false }
  },
  {
    "name": "cc_init",
    "description": "Enter CC Debug mode and initialize target CC253x/CC254x system clock.",
    "inputSchema": { "type": "object", "properties": {}, "additionalProperties": false },
    "annotations": { "readOnlyHint": false, "destructiveHint": false, "idempotentHint": true }
  },
  {
    "name": "cc_info",
    "description": "Read CC253x/CC254x chip model, revision, Flash/SRAM size, Primary/Secondary IEEE MAC, lock state, and first 64 bytes preview.",
    "inputSchema": { "type": "object", "properties": {}, "additionalProperties": false },
    "annotations": { "readOnlyHint": true, "destructiveHint": false, "idempotentHint": true }
  },
  {
    "name": "cc_status",
    "description": "Get progress of background Dump/Flash/Verify task (msg, pct, busy).",
    "inputSchema": { "type": "object", "properties": {}, "additionalProperties": false },
    "annotations": { "readOnlyHint": true, "destructiveHint": false, "idempotentHint": true }
  },
  {
    "name": "cc_start_dump",
    "description": "Start asynchronous Flash read and verification into the 256 KB PSRAM dump buffer (Core 1). Poll cc_status until DUMP_READY.",
    "inputSchema": { "type": "object", "properties": {}, "additionalProperties": false },
    "annotations": { "readOnlyHint": false, "destructiveHint": false, "idempotentHint": false }
  },
  {
    "name": "cc_start_flash",
    "description": "Start asynchronous Flash erase, write, and verify from the PSRAM firmware buffer (Core 1). Poll cc_status for completion.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "preserve_mac": { "type": "boolean", "description": "Preserve Secondary IEEE MAC at flash_size-24 (default true)" },
        "confirm": { "type": "boolean", "description": "Must be true to erase and flash the target chip" }
      },
      "required": ["confirm"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": true, "idempotentHint": false }
  },
  {
    "name": "cc_start_verify",
    "description": "Start asynchronous Flash verification against the firmware currently loaded in PSRAM.",
    "inputSchema": { "type": "object", "properties": {}, "additionalProperties": false },
    "annotations": { "readOnlyHint": true, "destructiveHint": false, "idempotentHint": true }
  },
  {
    "name": "cc_erase_chip",
    "description": "Perform full CHIP_ERASE on target CC253x/CC254x (erases all Flash and clears DBGLOCK).",
    "inputSchema": {
      "type": "object",
      "properties": {
        "confirm": { "type": "boolean", "description": "Must be true to erase the entire target chip" }
      },
      "required": ["confirm"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": true, "idempotentHint": false }
  },
  {
    "name": "cc_lock_chip",
    "description": "Enable debug lock (DBGLOCK) read protection on target CC253x/CC254x. Unlocking requires full CHIP_ERASE.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "confirm": { "type": "boolean", "description": "Must be true to lock the target chip" }
      },
      "required": ["confirm"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": true, "idempotentHint": false }
  },
  {
    "name": "firmware_upload_chunk",
    "description": "Stream .bin or Intel .hex firmware into the 256 KB PSRAM firmware buffer (actions: begin, write, finish, abort, or single).",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["begin", "write", "finish", "abort", "single"] },
        "format": { "type": "string", "enum": ["auto", "bin", "hex"], "description": "Used with begin or single (default auto)" },
        "data_b64": { "type": "string", "description": "Base64-encoded chunk bytes (used with write or single)" }
      },
      "required": ["action"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": false, "idempotentHint": false }
  },
  {
    "name": "dump_read_chunk",
    "description": "Read a slice from the 256 KB PSRAM dump buffer after cc_start_dump completes.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "offset": { "type": "integer", "minimum": 0, "description": "Byte offset in dump buffer (default 0)" },
        "length": { "type": "integer", "minimum": 1, "maximum": 8192, "description": "Bytes to read (default 4096, max 8192)" },
        "encoding": { "type": "string", "enum": ["base64", "hex"], "description": "Output encoding (default base64)" }
      },
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": true, "destructiveHint": false, "idempotentHint": true }
  },
  {
    "name": "debug_control",
    "description": "Control or query 8051 CPU execution state on target CC253x/CC254x.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "action": { "type": "string", "enum": ["status", "halt", "resume", "step"] }
      },
      "required": ["action"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": false, "idempotentHint": false }
  },
  {
    "name": "debug_registers",
    "description": "Read 8051 CPU registers (PC, ACC, B, PSW, SP, DPL, DPH, DPTR, P0-P2, R0-R7).",
    "inputSchema": { "type": "object", "properties": {}, "additionalProperties": false },
    "annotations": { "readOnlyHint": true, "destructiveHint": false, "idempotentHint": true }
  },
  {
    "name": "debug_memory",
    "description": "Read/write target XDATA or SFR memory and manage hardware breakpoint #0.",
    "inputSchema": {
      "type": "object",
      "properties": {
        "op": { "type": "string", "enum": ["xdata_read", "xdata_write", "xdata_dump", "sfr_read", "sfr_write", "bp_set", "bp_clear"] },
        "addr": { "description": "Hex string (e.g. '0xF000') or integer address" },
        "val": { "description": "Hex string (e.g. '0x12') or integer byte value for write ops" },
        "len": { "type": "integer", "minimum": 1, "maximum": 512, "description": "Byte count for xdata_dump (default 64, max 512)" }
      },
      "required": ["op"],
      "additionalProperties": false
    },
    "annotations": { "readOnlyHint": false, "destructiveHint": false, "idempotentHint": false }
  }
])MCP_TOOLS";

// --- Реализации инструментов ---

esp_err_t tool_system_info(httpd_req_t *req, const cJSON *id_item) {
    char ip_str[16];
    get_current_ip_str(ip_str, sizeof(ip_str));
    const esp_app_desc_t *app_desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "ip", ip_str);
    cJSON_AddStringToObject(obj, "mode", isApMode ? "AP" : "STA");
    cJSON_AddStringToObject(obj, "default_ssid", get_default_wifi_ssid());
    cJSON_AddStringToObject(obj, "auth_user", webServerGetAuthUser());
    cJSON_AddBoolToObject(obj, "auth_enabled", webServerIsAuthEnabled());
    cJSON_AddNumberToObject(obj, "fw_size", static_cast<double>(imageStoreGetFirmwareSize()));
    cJSON_AddStringToObject(obj, "fw_format", imageStoreGetFirmwareFormatStr());
    cJSON_AddNumberToObject(obj, "dump_size", static_cast<double>(imageStoreGetDumpSize()));
    cJSON_AddStringToObject(obj, "app_version", app_desc ? app_desc->version : "");
    cJSON_AddStringToObject(obj, "ota_partition", running ? running->label : "unknown");
    return send_tool_json(req, id_item, obj);
}

esp_err_t tool_get_pins(httpd_req_t *req, const cJSON *id_item) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "clk", PIN_CC_CLK);
    cJSON_AddNumberToObject(obj, "data", PIN_CC_DATA);
    cJSON_AddNumberToObject(obj, "rst", PIN_CC_RST);
    return send_tool_json(req, id_item, obj);
}

esp_err_t tool_set_pins(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    if (!get_arg_bool(args, "confirm", false)) {
        return send_tool_text(req, id_item, "Confirmation required: pass confirm=true", true);
    }

    int clk = 0, data = 0, rst = 0;
    if (!get_arg_int(args, "clk", &clk) || !get_arg_int(args, "data", &data) || !get_arg_int(args, "rst", &rst)) {
        return send_tool_text(req, id_item, "Missing integer clk, data, or rst", true);
    }
    if (!is_safe_cc_gpio(clk) || !is_safe_cc_gpio(data) || !is_safe_cc_gpio(rst)) {
        return send_tool_text(req, id_item, "GPIO not allowed on ESP32-S3-SuperMini (safe: 1-2, 4-18, 21, 33-42, 47)", true);
    }
    if (!are_valid_cc_pins(clk, data, rst)) {
        return send_tool_text(req, id_item, "CLK/DATA/RESET must be different safe pins", true);
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open("pins-config", NVS_READWRITE, &h);
    if (err != ESP_OK) return send_tool_text(req, id_item, "Failed to open NVS", true);
    err = nvs_set_u8(h, "clk", static_cast<uint8_t>(clk));
    if (err == ESP_OK) err = nvs_set_u8(h, "data", static_cast<uint8_t>(data));
    if (err == ESP_OK) err = nvs_set_u8(h, "rst", static_cast<uint8_t>(rst));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return send_tool_text(req, id_item, "Failed to save pins in NVS", true);

    webServerScheduleReboot();
    return send_tool_text(req, id_item, "Pins saved. Restarting...");
}

esp_err_t tool_set_wifi(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (!get_arg_bool(args, "confirm", false)) {
        return send_tool_text(req, id_item, "Confirmation required: pass confirm=true", true);
    }

    const char *ssid = nullptr, *pass = nullptr;
    if (!get_arg_str(args, "ssid", &ssid) || !get_arg_str(args, "pass", &pass)) {
        return send_tool_text(req, id_item, "Missing ssid or pass", true);
    }
    size_t ssid_len = std::strlen(ssid);
    size_t pass_len = std::strlen(pass);
    if (ssid_len == 0 || ssid_len > 32 || pass_len > 64) {
        return send_tool_text(req, id_item, "Invalid ssid (1..32) or pass (0..64) length", true);
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open("wifi-config", NVS_READWRITE, &h);
    if (err != ESP_OK) return send_tool_text(req, id_item, "Failed to open NVS", true);
    err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "pass", pass);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) return send_tool_text(req, id_item, "Failed to save Wi-Fi in NVS", true);

    webServerScheduleReboot();
    return send_tool_text(req, id_item, "Wi-Fi credentials saved. Restarting...");
}

esp_err_t tool_set_web_auth(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    if (!get_arg_bool(args, "confirm", false)) {
        return send_tool_text(req, id_item, "Confirmation required: pass confirm=true", true);
    }

    const char *user = nullptr, *pass = nullptr;
    if (!get_arg_str(args, "user", &user) || !get_arg_str(args, "pass", &pass)) {
        return send_tool_text(req, id_item, "Missing user or pass", true);
    }

    char err_msg[64] = {0};
    esp_err_t err = webServerSaveAuthCredentials(user, pass, err_msg, sizeof(err_msg));
    if (err != ESP_OK) return send_tool_text(req, id_item, err_msg, true);
    return send_tool_text(req, id_item, "Auth credentials saved");
}

esp_err_t tool_cc_init(httpd_req_t *req, const cJSON *id_item) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    McpBusGuard busLock;
    if (!busLock.locked()) return send_tool_text(req, id_item, "BUSY", true);

    cc.enable_cc_debug();
    uint8_t clk_res = cc.clock_init();
    bool ok = (clk_res == 0 && cc.ok());
    status_led_set(ok ? LED_TARGET_OK : LED_NO_TARGET);
    if (!ok) return send_tool_text(req, id_item, "CC Debug Init Failed", true);
    return send_tool_text(req, id_item, "Init OK");
}

esp_err_t tool_cc_info(httpd_req_t *req, const cJSON *id_item) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    McpBusGuard busLock;
    if (!busLock.locked()) return send_tool_text(req, id_item, "BUSY", true);

    uint8_t status = cc.get_status_byte();
    if (!cc.ok()) {
        status_led_set(LED_NO_TARGET);
        return send_tool_text(req, id_item, "CC Debug bus timeout", true);
    }

    bool cpu_halted   = (status & 0x20) != 0;
    bool debug_locked = (status & 0x04) != 0;
    bool is_locked    = (!cpu_halted || debug_locked);

    char model_name[32] = {0};
    uint8_t chip_rev = 0;
    char flash_size[32] = "Unknown";
    char sram_size[32]  = "Unknown";
    bool has_usb = false;

    if (!is_locked) {
        auto [chip, ver, flash, sram, usb] = cc.read_chip_info();
        chip_rev = ver;
        has_usb = usb;
        if (chip != 0) {
            snprintf(model_name, sizeof(model_name), "CC%u", chip);
            if (flash > 0) snprintf(flash_size, sizeof(flash_size), "%u KB", flash);
            if (sram > 0)  snprintf(sram_size, sizeof(sram_size), "%u KB", sram);
        } else {
            snprintf(model_name, sizeof(model_name), "Unsupported (0x%02X)", chip);
            is_locked = true;
        }
    } else {
        uint16_t combined = cc.get_chip_id();
        uint8_t chip_id = (combined >> 8) & 0xFF;
        chip_rev = combined & 0xFF;
        uint16_t number = 0;
        switch (chip_id) {
            case 0xA5: number = 2530; break;
            case 0xB5: number = 2531; break;
            case 0x95: number = 2533; break;
            case 0x8D: number = 2540; break;
            case 0x41: number = 2541; break;
            default:   number = 0;    break;
        }
        if (number != 0) snprintf(model_name, sizeof(model_name), "CC%u", number);
        else if (combined != 0) snprintf(model_name, sizeof(model_name), "Unsupported (0x%02X)", chip_id);
        else snprintf(model_name, sizeof(model_name), "Unknown (locked)");
    }

    char mac_str[32] = "00:00:00:00:00:00:00:00";
    char sec_mac_str[32] = "00:00:00:00:00:00:00:00";
    bool sec_mac_set = false;
    char hex_preview[200] = "LOCKED";

    if (!is_locked) {
        uint8_t mac[8] = {0};
        cc.read_xdata_memory(0x780C, 8, mac);
        if (cc.ok()) {
            snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X",
                     mac[7], mac[6], mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]);
        }
        uint8_t sec_mac[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        if (cc.read_secondary_mac(sec_mac)) {
            snprintf(sec_mac_str, sizeof(sec_mac_str), "%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X",
                     sec_mac[7], sec_mac[6], sec_mac[5], sec_mac[4],
                     sec_mac[3], sec_mac[2], sec_mac[1], sec_mac[0]);
            sec_mac_set = cc.secondary_mac_is_set;
        }
        uint8_t code_buf[64] = {0};
        cc.read_code_memory(0x0000, 64, code_buf);
        char *p = hex_preview;
        for (int i = 0; i < 64; i++) {
            p += snprintf(p, 4, "%02X ", code_buf[i]);
        }
    }

    status_led_set((std::strcmp(model_name, "Unknown (locked)") != 0 &&
                    std::strncmp(model_name, "Unsupported", 11) != 0)
                   ? LED_TARGET_OK : LED_NO_TARGET);

    char rev_str[8];
    snprintf(rev_str, sizeof(rev_str), "0x%02X", chip_rev);

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "model", model_name);
    cJSON_AddStringToObject(obj, "rev", rev_str);
    cJSON_AddStringToObject(obj, "mac", mac_str);
    cJSON_AddStringToObject(obj, "secondary_mac", sec_mac_str);
    cJSON_AddBoolToObject(obj, "secondary_mac_set", sec_mac_set);
    cJSON_AddStringToObject(obj, "flash", flash_size);
    cJSON_AddStringToObject(obj, "sram", sram_size);
    cJSON_AddBoolToObject(obj, "usb", has_usb);
    cJSON_AddBoolToObject(obj, "locked", is_locked);
    cJSON_AddStringToObject(obj, "preview", hex_preview);
    return send_tool_json(req, id_item, obj);
}

esp_err_t tool_cc_status(httpd_req_t *req, const cJSON *id_item) {
    char status_json[256];
    getStatusJSON(status_json, sizeof(status_json));
    cJSON *obj = cJSON_Parse(status_json);
    if (!obj) obj = cJSON_CreateObject();
    cJSON_AddBoolToObject(obj, "busy", isSystemBusy());
    return send_tool_json(req, id_item, obj);
}

esp_err_t tool_cc_start_flash(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (!get_arg_bool(args, "confirm", false)) {
        return send_tool_text(req, id_item, "Confirmation required: pass confirm=true", true);
    }
    if (!imageStoreHasFirmware()) {
        return send_tool_text(req, id_item, "No firmware loaded in PSRAM (upload via firmware_upload_chunk or POST /upload first)", true);
    }
    bool preserve_mac = get_arg_bool(args, "preserve_mac", true);
    if (!startFlashTask(preserve_mac)) return send_tool_text(req, id_item, "BUSY", true);
    return send_tool_text(req, id_item, "Flash Start");
}

esp_err_t tool_cc_erase_chip(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    if (!get_arg_bool(args, "confirm", false)) {
        return send_tool_text(req, id_item, "Confirmation required: pass confirm=true", true);
    }
    if (!actionEraseChip()) return send_tool_text(req, id_item, "Erase failed", true);
    return send_tool_text(req, id_item, "ERASED");
}

esp_err_t tool_cc_lock_chip(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    if (!get_arg_bool(args, "confirm", false)) {
        return send_tool_text(req, id_item, "Confirmation required: pass confirm=true", true);
    }
    actionLockChip(nullptr);
    if (!cc.ok()) return send_tool_text(req, id_item, "LOCK_FAIL", true);
    return send_tool_text(req, id_item, "LOCKED");
}

FirmwareFormat parse_fw_format(const char *fmt_str) {
    if (!fmt_str) return FirmwareFormat::AUTO;
    if (strcasecmp(fmt_str, "bin") == 0) return FirmwareFormat::BIN;
    if (strcasecmp(fmt_str, "hex") == 0) return FirmwareFormat::HEX;
    return FirmwareFormat::AUTO;
}

esp_err_t tool_firmware_upload_chunk(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);

    const char *action = nullptr;
    if (!get_arg_str(args, "action", &action)) {
        return send_tool_text(req, id_item, "Missing action", true);
    }

    const char *fmt_str = nullptr;
    get_arg_str(args, "format", &fmt_str);
    FirmwareFormat fmt = parse_fw_format(fmt_str);

    if (std::strcmp(action, "abort") == 0) {
        imageStoreUploadAbort();
        return send_tool_text(req, id_item, "Upload aborted");
    }
    if (std::strcmp(action, "begin") == 0) {
        if (!imageStoreUploadBegin(fmt)) {
            return send_tool_text(req, id_item, "PSRAM firmware buffer unavailable", true);
        }
        return send_tool_text(req, id_item, "Upload session started");
    }

    auto feed_b64 = [&]() -> const char * {
        const char *b64 = nullptr;
        if (!get_arg_str(args, "data_b64", &b64)) return "Missing data_b64";
        size_t b64_len = std::strlen(b64);
        size_t cap = (b64_len / 4 + 1) * 3 + 4;
        HeapBuf bin_buf(cap);
        if (!bin_buf.ptr) return "Out of memory decoding base64";
        size_t bin_len = 0;
        if (!base64_decode(b64, bin_buf.ptr, cap, &bin_len)) return "Invalid base64 data";
        if (!imageStoreUploadWrite(bin_buf.ptr, bin_len)) return imageStoreUploadLastError();
        return nullptr;
    };

    if (std::strcmp(action, "write") == 0) {
        const char *err = feed_b64();
        if (err) return send_tool_text(req, id_item, err, true);
        return send_tool_text(req, id_item, "Chunk written");
    }
    if (std::strcmp(action, "finish") == 0) {
        if (!imageStoreUploadFinish()) {
            const char *err = imageStoreUploadLastError();
            imageStoreUploadAbort();
            return send_tool_text(req, id_item, err, true);
        }
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "fw_size", static_cast<double>(imageStoreGetFirmwareSize()));
        cJSON_AddStringToObject(obj, "fw_format", imageStoreGetFirmwareFormatStr());
        return send_tool_json(req, id_item, obj);
    }
    if (std::strcmp(action, "single") == 0) {
        if (!imageStoreUploadBegin(fmt)) {
            return send_tool_text(req, id_item, "PSRAM firmware buffer unavailable", true);
        }
        const char *err = feed_b64();
        if (err) {
            imageStoreUploadAbort();
            return send_tool_text(req, id_item, err, true);
        }
        if (!imageStoreUploadFinish()) {
            const char *fin_err = imageStoreUploadLastError();
            imageStoreUploadAbort();
            return send_tool_text(req, id_item, fin_err, true);
        }
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "fw_size", static_cast<double>(imageStoreGetFirmwareSize()));
        cJSON_AddStringToObject(obj, "fw_format", imageStoreGetFirmwareFormatStr());
        return send_tool_json(req, id_item, obj);
    }

    return send_tool_text(req, id_item, "Unknown action (use begin|write|finish|abort|single)", true);
}

esp_err_t tool_dump_read_chunk(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    if (!imageStoreHasDump()) return send_tool_text(req, id_item, "No dump in PSRAM (run cc_start_dump first)", true);

    size_t total = imageStoreGetDumpSize();
    int offset = 0;
    int length = 4096;
    get_arg_int(args, "offset", &offset);
    get_arg_int(args, "length", &length);

    if (offset < 0 || static_cast<size_t>(offset) >= total) {
        return send_tool_text(req, id_item, "Offset out of range", true);
    }
    if (length < 1) length = 1;
    if (length > 8192) length = 8192;

    const char *enc = "base64";
    const char *enc_arg = nullptr;
    if (get_arg_str(args, "encoding", &enc_arg) && strcasecmp(enc_arg, "hex") == 0) {
        enc = "hex";
    }

    size_t to_read = std::min<size_t>(static_cast<size_t>(length), total - static_cast<size_t>(offset));
    HeapBuf raw(to_read);
    if (!raw.ptr) return send_tool_text(req, id_item, "Out of memory", true);

    size_t got = imageStoreReadDump(static_cast<size_t>(offset), raw.ptr, to_read);
    if (got == 0) return send_tool_text(req, id_item, "Failed to read PSRAM dump", true);

    size_t out_cap = (std::strcmp(enc, "hex") == 0) ? (got * 2 + 1) : (((got + 2) / 3) * 4 + 1);
    HeapBuf encoded(out_cap);
    if (!encoded.ptr) return send_tool_text(req, id_item, "Out of memory encoding dump", true);

    char *out_str = reinterpret_cast<char *>(encoded.ptr);
    if (std::strcmp(enc, "hex") == 0) {
        char *p = out_str;
        for (size_t i = 0; i < got; i++) {
            p += snprintf(p, 3, "%02X", raw.ptr[i]);
        }
        *p = '\0';
    } else {
        base64_encode(raw.ptr, got, out_str, out_cap);
    }

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "offset", offset);
    cJSON_AddNumberToObject(obj, "length", static_cast<double>(got));
    cJSON_AddNumberToObject(obj, "total_size", static_cast<double>(total));
    cJSON_AddBoolToObject(obj, "eof", (static_cast<size_t>(offset) + got) >= total);
    cJSON_AddStringToObject(obj, "encoding", enc);
    cJSON_AddStringToObject(obj, "data", out_str);
    return send_tool_json(req, id_item, obj);
}

esp_err_t tool_debug_control(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    const char *action = nullptr;
    if (!get_arg_str(args, "action", &action)) return send_tool_text(req, id_item, "Missing action", true);

    McpBusGuard busLock;
    if (!busLock.locked()) return send_tool_text(req, id_item, "BUSY", true);

    if (std::strcmp(action, "status") == 0) {
        uint8_t s = cc.get_status_byte();
        if (!cc.ok()) return send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
        char raw_hex[8];
        snprintf(raw_hex, sizeof(raw_hex), "0x%02X", s);
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(obj, "halted", (s & 0x20) && (s != 0xFF));
        cJSON_AddStringToObject(obj, "raw", raw_hex);
        return send_tool_json(req, id_item, obj);
    }
    if (std::strcmp(action, "halt") == 0) {
        cc.debug_halt();
        return cc.ok() ? send_tool_text(req, id_item, "HALTED")
                       : send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
    }
    if (std::strcmp(action, "resume") == 0) {
        cc.debug_resume();
        return cc.ok() ? send_tool_text(req, id_item, "RUNNING")
                       : send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
    }
    if (std::strcmp(action, "step") == 0) {
        cc.debug_step();
        return cc.ok() ? send_tool_text(req, id_item, "STEPPED")
                       : send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
    }
    return send_tool_text(req, id_item, "Unknown action (use status|halt|resume|step)", true);
}

esp_err_t tool_debug_registers(httpd_req_t *req, const cJSON *id_item) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    McpBusGuard busLock;
    if (!busLock.locked()) return send_tool_text(req, id_item, "BUSY", true);

    uint16_t pc = cc.read_pc();
    uint8_t r_regs[8] = {0};
    if (cc.ok()) cc.read_r0_r7(r_regs);
    uint8_t acc = cc.ok() ? cc.read_sfr(0xE0) : 0;
    uint8_t b   = cc.ok() ? cc.read_sfr(0xF0) : 0;
    uint8_t psw = cc.ok() ? cc.read_sfr(0xD0) : 0;
    uint8_t sp  = cc.ok() ? cc.read_sfr(0x81) : 0;
    uint8_t dpl = cc.ok() ? cc.read_sfr(0x82) : 0;
    uint8_t dph = cc.ok() ? cc.read_sfr(0x83) : 0;
    uint8_t p0  = cc.ok() ? cc.read_sfr(0x80) : 0;
    uint8_t p1  = cc.ok() ? cc.read_sfr(0x90) : 0;
    uint8_t p2  = cc.ok() ? cc.read_sfr(0xA0) : 0;

    if (!cc.ok()) return send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);

    auto add_hex8 = [](cJSON *o, const char *k, uint8_t v) {
        char s[8];
        snprintf(s, sizeof(s), "0x%02X", v);
        cJSON_AddStringToObject(o, k, s);
    };
    char pc_str[8], dptr_str[8];
    snprintf(pc_str, sizeof(pc_str), "0x%04X", pc);
    snprintf(dptr_str, sizeof(dptr_str), "0x%02X%02X", dph, dpl);

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "PC", pc_str);
    add_hex8(obj, "ACC", acc);
    add_hex8(obj, "B", b);
    add_hex8(obj, "PSW", psw);
    add_hex8(obj, "SP", sp);
    add_hex8(obj, "DPL", dpl);
    add_hex8(obj, "DPH", dph);
    cJSON_AddStringToObject(obj, "DPTR", dptr_str);
    add_hex8(obj, "P0", p0);
    add_hex8(obj, "P1", p1);
    add_hex8(obj, "P2", p2);

    cJSON *r_arr = cJSON_AddArrayToObject(obj, "R");
    for (int i = 0; i < 8; i++) {
        char rs[8];
        snprintf(rs, sizeof(rs), "0x%02X", r_regs[i]);
        cJSON_AddItemToArray(r_arr, cJSON_CreateString(rs));
    }
    return send_tool_json(req, id_item, obj);
}

esp_err_t tool_debug_memory(httpd_req_t *req, const cJSON *id_item, const cJSON *args) {
    if (isSystemBusy()) return send_tool_text(req, id_item, "BUSY", true);
    const char *op = nullptr;
    if (!get_arg_str(args, "op", &op)) return send_tool_text(req, id_item, "Missing op", true);

    McpBusGuard busLock;
    if (!busLock.locked()) return send_tool_text(req, id_item, "BUSY", true);

    if (std::strcmp(op, "bp_clear") == 0) {
        cc.debug_halt();
        if (cc.ok()) cc.disable_hw_breakpoint();
        return cc.ok() ? send_tool_text(req, id_item, "BP DISABLED")
                       : send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
    }

    uint32_t addr = 0;
    if (!parse_hex_or_int(args, "addr", &addr)) {
        return send_tool_text(req, id_item, "Missing or invalid addr", true);
    }

    if (std::strcmp(op, "bp_set") == 0) {
        cc.debug_halt();
        if (cc.ok()) cc.set_hw_breakpoint(static_cast<uint16_t>(addr));
        if (!cc.ok()) return send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
        char msg[32];
        snprintf(msg, sizeof(msg), "BP SET @ 0x%04X", static_cast<unsigned>(addr & 0xFFFF));
        return send_tool_text(req, id_item, msg);
    }

    if (std::strcmp(op, "xdata_read") == 0) {
        uint8_t val = 0;
        cc.read_xdata_memory(static_cast<uint16_t>(addr), 1, &val);
        if (!cc.ok()) return send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
        char a_s[8], v_s[8];
        snprintf(a_s, sizeof(a_s), "0x%04X", static_cast<unsigned>(addr & 0xFFFF));
        snprintf(v_s, sizeof(v_s), "0x%02X", val);
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "addr", a_s);
        cJSON_AddStringToObject(obj, "val", v_s);
        return send_tool_json(req, id_item, obj);
    }

    if (std::strcmp(op, "xdata_write") == 0) {
        uint32_t val = 0;
        if (!parse_hex_or_int(args, "val", &val)) return send_tool_text(req, id_item, "Missing or invalid val", true);
        uint8_t v8 = static_cast<uint8_t>(val);
        cc.write_xdata_memory(static_cast<uint16_t>(addr), 1, &v8);
        return cc.ok() ? send_tool_text(req, id_item, "OK")
                       : send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
    }

    if (std::strcmp(op, "xdata_dump") == 0) {
        int len = 64;
        get_arg_int(args, "len", &len);
        if (len < 1) len = 1;
        if (len > 512) len = 512;

        uint8_t raw[512];
        char hex_str[512 * 2 + 1];
        cc.read_xdata_memory(static_cast<uint16_t>(addr), len, raw);
        if (!cc.ok()) return send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
        char *p = hex_str;
        for (int i = 0; i < len; i++) p += snprintf(p, 3, "%02X", raw[i]);
        *p = '\0';

        char a_s[8];
        snprintf(a_s, sizeof(a_s), "0x%04X", static_cast<unsigned>(addr & 0xFFFF));
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "addr", a_s);
        cJSON_AddNumberToObject(obj, "len", len);
        cJSON_AddStringToObject(obj, "hex", hex_str);
        return send_tool_json(req, id_item, obj);
    }

    if (std::strcmp(op, "sfr_read") == 0) {
        if (addr > 0xFF) return send_tool_text(req, id_item, "Invalid SFR addr (0x00-0xFF)", true);
        uint8_t val = cc.read_sfr(static_cast<uint8_t>(addr));
        if (!cc.ok()) return send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
        char a_s[8], v_s[8];
        snprintf(a_s, sizeof(a_s), "0x%02X", static_cast<unsigned>(addr));
        snprintf(v_s, sizeof(v_s), "0x%02X", val);
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "addr", a_s);
        cJSON_AddStringToObject(obj, "val", v_s);
        return send_tool_json(req, id_item, obj);
    }

    if (std::strcmp(op, "sfr_write") == 0) {
        uint32_t val = 0;
        if (addr > 0xFF) return send_tool_text(req, id_item, "Invalid SFR addr (0x00-0xFF)", true);
        if (!parse_hex_or_int(args, "val", &val)) return send_tool_text(req, id_item, "Missing or invalid val", true);
        cc.write_sfr(static_cast<uint8_t>(addr), static_cast<uint8_t>(val));
        return cc.ok() ? send_tool_text(req, id_item, "OK")
                       : send_tool_text(req, id_item, esp_err_to_name(cc.get_last_error()), true);
    }

    return send_tool_text(req, id_item, "Unknown op", true);
}

esp_err_t handle_initialize(httpd_req_t *req, const cJSON *id_item, const cJSON *params) {
    const char *proto = "2025-03-26";
    if (cJSON_IsObject(params)) {
        const cJSON *pv = cJSON_GetObjectItemCaseSensitive(params, "protocolVersion");
        if (cJSON_IsString(pv) && pv->valuestring &&
            (std::strcmp(pv->valuestring, "2025-03-26") == 0 ||
             std::strcmp(pv->valuestring, "2024-11-05") == 0)) {
            proto = pv->valuestring;
        }
    }

    const esp_app_desc_t *app_desc = esp_app_get_description();
    cJSON *res = cJSON_CreateObject();
    cJSON_AddStringToObject(res, "protocolVersion", proto);
    cJSON *caps = cJSON_AddObjectToObject(res, "capabilities");
    cJSON *tools_cap = cJSON_AddObjectToObject(caps, "tools");
    cJSON_AddBoolToObject(tools_cap, "listChanged", false);
    cJSON *srv = cJSON_AddObjectToObject(res, "serverInfo");
    cJSON_AddStringToObject(srv, "name", "esp32-s3-cc-tool");
    cJSON_AddStringToObject(srv, "version", app_desc ? app_desc->version : "1");
    cJSON_AddStringToObject(
        res, "instructions",
        "Embedded MCP server on ESP32-S3-SuperMini for CC2530/CC2531 flashing and 8051 debugging. "
        "Destructive actions require confirm=true.");
    return send_jsonrpc_result(req, id_item, res);
}

esp_err_t handle_tools_list(httpd_req_t *req, const cJSON *id_item) {
    cJSON *id_dup = dup_id_or_null(id_item);
    char *id_str = cJSON_PrintUnformatted(id_dup);
    cJSON_Delete(id_dup);
    if (!id_str) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr_chunk(req, "{\"jsonrpc\":\"2.0\",\"id\":");
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, id_str);
    cJSON_free(id_str);
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, ",\"result\":{\"tools\":");
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, kToolsListJson, sizeof(kToolsListJson) - 1);
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, "}}");
    if (err == ESP_OK) err = httpd_resp_send_chunk(req, NULL, 0);
    return err;
}

esp_err_t handle_tools_call(httpd_req_t *req, const cJSON *id_item, const cJSON *params) {
    if (!cJSON_IsObject(params)) {
        return send_jsonrpc_error(req, id_item, -32602, "Invalid params: expected object");
    }
    const cJSON *name_item = cJSON_GetObjectItemCaseSensitive(params, "name");
    if (!cJSON_IsString(name_item) || !name_item->valuestring) {
        return send_jsonrpc_error(req, id_item, -32602, "Missing tool name");
    }
    const char *name = name_item->valuestring;
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");

    if (std::strcmp(name, "system_info") == 0)           return tool_system_info(req, id_item);
    if (std::strcmp(name, "get_pins") == 0)              return tool_get_pins(req, id_item);
    if (std::strcmp(name, "set_pins") == 0)              return tool_set_pins(req, id_item, args);
    if (std::strcmp(name, "set_wifi") == 0)              return tool_set_wifi(req, id_item, args);
    if (std::strcmp(name, "set_web_auth") == 0)          return tool_set_web_auth(req, id_item, args);
    if (std::strcmp(name, "cc_init") == 0)               return tool_cc_init(req, id_item);
    if (std::strcmp(name, "cc_info") == 0)               return tool_cc_info(req, id_item);
    if (std::strcmp(name, "cc_status") == 0)             return tool_cc_status(req, id_item);
    if (std::strcmp(name, "cc_start_dump") == 0) {
        return startDumpTask() ? send_tool_text(req, id_item, "Dump Start")
                               : send_tool_text(req, id_item, "BUSY", true);
    }
    if (std::strcmp(name, "cc_start_flash") == 0)        return tool_cc_start_flash(req, id_item, args);
    if (std::strcmp(name, "cc_start_verify") == 0) {
        if (!imageStoreHasFirmware()) {
            return send_tool_text(req, id_item, "No firmware loaded in PSRAM", true);
        }
        return startVerifyTask() ? send_tool_text(req, id_item, "Verify Start")
                                 : send_tool_text(req, id_item, "BUSY", true);
    }
    if (std::strcmp(name, "cc_erase_chip") == 0)         return tool_cc_erase_chip(req, id_item, args);
    if (std::strcmp(name, "cc_lock_chip") == 0)          return tool_cc_lock_chip(req, id_item, args);
    if (std::strcmp(name, "firmware_upload_chunk") == 0) return tool_firmware_upload_chunk(req, id_item, args);
    if (std::strcmp(name, "dump_read_chunk") == 0)       return tool_dump_read_chunk(req, id_item, args);
    if (std::strcmp(name, "debug_control") == 0)         return tool_debug_control(req, id_item, args);
    if (std::strcmp(name, "debug_registers") == 0)       return tool_debug_registers(req, id_item);
    if (std::strcmp(name, "debug_memory") == 0)          return tool_debug_memory(req, id_item, args);

    return send_jsonrpc_error(req, id_item, -32601, "Unknown tool");
}

} // namespace

esp_err_t mcp_method_not_allowed_handler(httpd_req_t *req) {
    httpd_resp_set_status(req, "405 Method Not Allowed");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Allow", "POST");
    return httpd_resp_send(req, "Method Not Allowed (use POST /mcp)", HTTPD_RESP_USE_STRLEN);
}

esp_err_t mcp_post_handler(httpd_req_t *req) {
    if (req->content_len <= 0) {
        return send_jsonrpc_error(req, nullptr, -32600, "Empty request body");
    }
    if (static_cast<size_t>(req->content_len) > kMaxMcpReqBytes) {
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "MCP request too large (max 32 KB)");
        return ESP_FAIL;
    }

    HeapBuf rx_buf(static_cast<size_t>(req->content_len) + 1);
    if (!rx_buf.ptr) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    int total = req->content_len;
    int offset = 0;
    while (offset < total) {
        int r = httpd_req_recv(req, reinterpret_cast<char *>(rx_buf.ptr) + offset, total - offset);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ESP_LOGE(TAG, "MCP recv interrupted");
            return ESP_FAIL;
        }
        offset += r;
    }
    rx_buf.ptr[total] = '\0';

    cJSON *root = cJSON_Parse(reinterpret_cast<const char *>(rx_buf.ptr));
    if (!root) {
        return send_jsonrpc_error(req, nullptr, -32700, "Parse error: invalid JSON");
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return send_jsonrpc_error(req, nullptr, -32600, "Invalid Request: expected JSON object");
    }

    const cJSON *jsonrpc = cJSON_GetObjectItemCaseSensitive(root, "jsonrpc");
    const cJSON *method  = cJSON_GetObjectItemCaseSensitive(root, "method");
    const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(root, "id");
    const cJSON *params  = cJSON_GetObjectItemCaseSensitive(root, "params");

    if (!cJSON_IsString(jsonrpc) || std::strcmp(jsonrpc->valuestring, "2.0") != 0 ||
        !cJSON_IsString(method) || !method->valuestring) {
        cJSON_Delete(root);
        return send_jsonrpc_error(req, id_item, -32600, "Invalid JSON-RPC 2.0 request");
    }

    // Уведомления (нет поля id) в MCP подтверждаются кодом 202 Accepted
    if (!id_item) {
        cJSON_Delete(root);
        httpd_resp_set_status(req, "202 Accepted");
        return httpd_resp_send(req, "", 0);
    }

    esp_err_t err = ESP_OK;
    const char *m = method->valuestring;
    if (std::strcmp(m, "initialize") == 0) {
        err = handle_initialize(req, id_item, params);
    } else if (std::strcmp(m, "ping") == 0) {
        err = send_jsonrpc_result(req, id_item, cJSON_CreateObject());
    } else if (std::strcmp(m, "tools/list") == 0) {
        err = handle_tools_list(req, id_item);
    } else if (std::strcmp(m, "tools/call") == 0) {
        err = handle_tools_call(req, id_item, params);
    } else {
        err = send_jsonrpc_error(req, id_item, -32601, "Method not found");
    }

    cJSON_Delete(root);
    return err;
}
