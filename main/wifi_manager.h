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
#include <cstdint>
#include <cstddef>

// true if the device is currently running as its own access point (fallback
// mode), false if it's connected to an existing network as a station (STA).
extern bool isApMode;

// Запускает подсистему Wi-Fi с трёхуровневым приоритетом:
// 1) сохранённые учётные данные из NVS (веб-настройки),
// 2) встроенные учётные данные по умолчанию из .env (вшиваются при сборке),
// 3) резервная точка доступа (Fallback AP) + mDNS.
void init_wifi(void);

// Возвращает встроенный SSID Wi-Fi по умолчанию (из .env на этапе сборки, "" если не задан).
const char *get_default_wifi_ssid(void);

// Writes the device's current IP address (STA or AP, depending on isApMode)
// as a "xxx.xxx.xxx.xxx" string into the given buffer.
void get_current_ip_str(char *ip_buf, size_t buf_len);
