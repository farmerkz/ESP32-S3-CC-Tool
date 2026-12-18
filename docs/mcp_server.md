# Встроенный MCP-сервер (`POST /mcp`)

В прошивку ESP32-S3 интегрирован автономный **MCP-сервер** (**Model Context Protocol**, транспорт **Streamable HTTP / stateless JSON-RPC 2.0**, спецификация `2025-03-26`), реализованный в [`main/mcp_server.cpp`](../main/mcp_server.cpp). Он позволяет LLM-агентам и MCP-клиентам напрямую по сети управлять программатором, считывать/прошивать `CC2530`/`CC2531` и отлаживать ядро 8051.

---

## 1. Подключение и аутентификация

- **Эндпоинт:** `POST http://<ip-или-esp32-cc-tool.local>/mcp`
- **Неподдерживаемые методы:** `GET /mcp` и `DELETE /mcp` возвращают `405 Method Not Allowed` с заголовком `Allow: POST` (stateless-режим без SSE-сессий).
- **Аутентификация:** защищён общей **HTTP Basic Auth** (учётные данные из NVS `"web-auth"` или `.env`). При отсутствии/неверном заголовке `Authorization` возвращается `401 Unauthorized`.
- **Ограничения запроса:** максимальный размер JSON-RPC запроса — `32 КБ`; каталог схем `tools/list` хранится во Flash (`.rodata`) и отдаётся потоково.
- **Поддерживаемые методы JSON-RPC 2.0:** `initialize`, `ping`, `tools/list`, `tools/call`, уведомления без `id` (`notifications/initialized` → `202 Accepted`).

### Пример конфигурации MCP-клиента

Для клиентов, поддерживающих Streamable HTTP (или через HTTP-бридж с Basic Auth):

```json
{
  "mcpServers": {
    "esp32-s3-cc-tool": {
      "url": "http://esp32-cc-tool.local/mcp",
      "headers": {
        "Authorization": "Basic <base64(user:pass)>"
      }
    }
  }
}
```

### Быстрая проверка через `curl`

```bash
# 1. Инициализация
curl -u "<user>:<pass>" -H "Content-Type: application/json" \
  -d '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26"}}' \
  http://esp32-cc-tool.local/mcp

# 2. Список инструментов (18 шт.)
curl -u "<user>:<pass>" -H "Content-Type: application/json" \
  -d '{"jsonrpc":"2.0","id":2,"method":"tools/list"}' \
  http://esp32-cc-tool.local/mcp

# 3. Вызов инструмента system_info
curl -u "<user>:<pass>" -H "Content-Type: application/json" \
  -d '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"system_info","arguments":{}}}' \
  http://esp32-cc-tool.local/mcp
```

---

## 2. Каталог инструментов (18 инструментов)

Все деструктивные операции (изменение конфигурации/паролей, перезагрузка, стирание/блокировка/прошивка целевого чипа) имеют `destructiveHint: true` и требуют явного параметра **`confirm: true`**.

### Система и настройки платы

| Инструмент | Параметры | `confirm` | Описание |
| :--- | :--- | :---: | :--- |
| `system_info` | — | — | IP, режим Wi-Fi (`STA`/`AP`), `default_ssid`, `auth_user`, `auth_enabled`, размеры и формат образов в PSRAM (`fw_size`, `fw_format`, `dump_size`), `app_version`, `ota_partition`. |
| `get_pins` | — | — | Текущие GPIO шины CC Debug (`clk`, `data`, `rst`). |
| `set_pins` | `clk`, `data`, `rst` (int) | **да** | Валидирует безопасные пины (`board_pins.h`), сохраняет в NVS и перезагружает плату. |
| `set_wifi` | `ssid` (1..32), `pass` (0..64) | **да** | Сохраняет Wi-Fi STA в NVS и перезагружает плату. |
| `set_web_auth` | `user` (1..32, без `:`), `pass` (1..64) | **да** | Обновляет логин/пароль Basic Auth в NVS `"web-auth"` и применяет сразу без перезагрузки. |

### Работа с целевым чипом CC253x / CC254x

| Инструмент | Параметры | `confirm` | Описание |
| :--- | :--- | :---: | :--- |
| `cc_init` | — | — | Вход в Debug Mode (`enable_cc_debug`) и настройка клока (`clock_init`). |
| `cc_info` | — | — | Модель, ревизия, Primary/Secondary IEEE MAC, объём Flash/SRAM, USB, `locked`, превью первых 64 байт Flash. |
| `cc_status` | — | — | Статус фоновой задачи (`msg`, `pct`, `busy`). |
| `cc_start_dump` | — | — | Запуск фонового чтения и верификации Flash в 256 КБ PSRAM-буфер дампа (Core 1). |
| `cc_start_flash` | `preserve_mac` (bool, умолч. `true`) | **да** | Запуск фоновой прошивки и верификации из PSRAM-буфера прошивки (Core 1). |
| `cc_start_verify` | — | — | Запуск фоновой сверки Flash чипа с образом в PSRAM. |
| `cc_erase_chip` | — | **да** | Полное стирание чипа (`CHIP_ERASE`, снимает `DBGLOCK`). |
| `cc_lock_chip` | — | **да** | Установка защиты чтения (`DBGLOCK`). Снимается только через `cc_erase_chip`. |

### Потоковая передача прошивки и дампа через PSRAM

| Инструмент | Параметры | `confirm` | Описание |
| :--- | :--- | :---: | :--- |
| `firmware_upload_chunk` | `action` (`begin\|write\|finish\|abort\|single`), `format` (`auto\|bin\|hex`), `data_b64` | — | Загрузка `.bin` или Intel `.hex` в 256 КБ PSRAM-буфер. Для небольших образов (до ~20 КБ Base64) удобен `single`; для крупных — `begin` → несколько `write` → `finish`. |
| `dump_read_chunk` | `offset` (int, ≥0), `length` (1..8192, умолч. 4096), `encoding` (`base64\|hex`) | — | Чтение среза из 256 КБ PSRAM-буфера дампа после завершения `cc_start_dump` (`DUMP_READY`). Возвращает `eof`, `total_size` и `data`. |

### Отладчик ядра 8051

| Инструмент | Параметры | `confirm` | Описание |
| :--- | :--- | :---: | :--- |
| `debug_control` | `action` (`status\|halt\|resume\|step`) | — | Чтение статуса CPU и управление выполнением (`HALT`, `RUN`, `STEP`). |
| `debug_registers` | — | — | Чтение регистров `PC`, `ACC`, `B`, `PSW`, `SP`, `DPL`, `DPH`, `DPTR`, `P0–P2`, `R0–R7`. |
| `debug_memory` | `op` (`xdata_read\|xdata_write\|xdata_dump\|sfr_read\|sfr_write\|bp_set\|bp_clear`), `addr`, `val`, `len` (1..512) | — | Чтение/запись XDATA и SFR (адреса/значения принимаются как hex-строка `"0xF000"` или число), дамп до 512 Б XDATA, установка/снятие аппаратного breakpoint #0. |

---

## 3. Типовые сценарии работы агента

1. **Прошивка целевого чипа через MCP:**
   - Вызвать `firmware_upload_chunk(action="begin", format="auto")`.
   - Отправить куски файла `.bin` или `.hex` в Base64 вызовами `firmware_upload_chunk(action="write", data_b64="...")` (размер одного JSON-запроса ≤ 32 КБ, то есть ~16 КБ исходного файла за вызов).
   - Завершить: `firmware_upload_chunk(action="finish")` → получить подтверждённый `fw_size` и `fw_format`.
   - Запустить запись: `cc_start_flash(preserve_mac=true, confirm=true)` и опрашивать `cc_status` до `busy: false`.
2. **Снятие дампа Flash:**
   - Вызвать `cc_start_dump()`, дождаться по `cc_status` статуса `DUMP_READY`.
   - Считать весь буфер вызовами `dump_read_chunk(offset=..., length=4096, encoding="base64")` до `eof: true`.

> **Примечание:** OTA-обновление самой платы ESP32-S3 (`~1 МБ`) выполняется по отдельному потоковому HTTP-маршруту [`POST /api/ota`](api.md) (через веб-интерфейс или `curl`), чтобы не передавать мегабайтный бинарник через JSON/Base64.

---

## 4. Тестирование и CLI-вызов MCP (`./scripts/test_mcp.py`)

Скрипт `./scripts/test_mcp.py` позволяет без ручных `curl`-команд и без чтения `.env` проверить транспорт, JSON-RPC 2.0, каталог из 18 инструментов, защиту `confirm: true` у деструктивных инструментов и потоковую передачу через PSRAM (отчёт сохраняется в `build/logs/test_mcp.log`):

```bash
./scripts/test_mcp.py                                  # автотесты MCP-сервера
./scripts/test_mcp.py --with-target                    # + неразрушающие тесты CC2530/CC2531
./scripts/test_mcp.py --with-dump                      # + cc_start_dump и dump_read_chunk
./scripts/test_mcp.py --list-tools                     # компактная таблица 18 инструментов
./scripts/test_mcp.py --call system_info               # одиночный вызов инструмента
./scripts/test_mcp.py --call debug_memory --args '{"op":"sfr_read","addr":"0xE0"}'
```
