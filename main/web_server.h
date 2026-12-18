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

#include <cstddef>
#include "esp_err.h"
#include "esp_http_server.h"

// Запускает HTTP-сервер, загружает настройки Basic Auth и регистрирует все маршруты
// (веб-интерфейс, системное API, управление CC253x, отладчик, OTA и MCP).
httpd_handle_t start_webserver(void);

// Общие хелперы состояния авторизации и перезагрузки для встроенного MCP-сервера
const char *webServerGetAuthUser(void);
bool webServerIsAuthEnabled(void);
esp_err_t webServerSaveAuthCredentials(const char *user, const char *pass, char *err_buf, size_t err_len);
void webServerScheduleReboot(void);
