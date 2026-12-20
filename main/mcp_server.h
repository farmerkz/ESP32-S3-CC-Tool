/*
 * ESP32-S3-CC-Tool — Встроенный MCP-сервер (Streamable HTTP, JSON-RPC 2.0)
 * Copyright (C) 2026 farmerkz
 *
 * Лицензия: GNU GPL v3.0
 */

#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

// Обработчик POST /mcp (initialize, ping, tools/list, tools/call, notifications/*)
esp_err_t mcp_post_handler(httpd_req_t *req);

// Обработчик неподдерживаемых методов (GET/DELETE /mcp -> 405 Method Not Allowed)
esp_err_t mcp_method_not_allowed_handler(httpd_req_t *req);
