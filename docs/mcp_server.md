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

Для клиентов, поддерживающих Streamable HTTP (или через HTTP-бридж с Basic Auth). Пошаговые инструкции для конкретных клиентов — в разделе [«Подключение MCP-клиентов»](#2-подключение-mcp-клиентов).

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

## 2. Подключение MCP-клиентов

### 2.1. Подготовка: заголовок `Authorization`

Сервер требует HTTP Basic Auth, поэтому клиенту нужно передать заголовок `Authorization: Basic <base64(user:pass)>`. Сформировать значение можно так (подставьте свои логин и пароль веб-интерфейса):

```bash
printf '%s' '<user>:<pass>' | base64
# пример результата: YWRtaW46c2VjcmV0  →  заголовок "Basic YWRtaW46c2VjcmV0"
```

> **Важно:**
> - Если имя `esp32-cc-tool.local` (mDNS) не резолвится на компьютере клиента, укажите IP-адрес платы (его показывает `system_info`, веб-интерфейс или лог загрузки).
> - Строка Base64 — это обратимо закодированный пароль. Не коммитьте конфигурационные файлы клиентов с реальными учётными данными в Git.
> - Транспорт — нешифрованный `http://` в локальной сети. Используйте отдельный пароль для платы (`set_web_auth`).

Проверьте доступность сервера до настройки клиента: `./scripts/test_mcp.py --list-tools`.

### 2.2. Antigravity 2

Antigravity нативно поддерживает транспорт **Streamable HTTP**, поэтому сервер подключается напрямую по `url` без промежуточных бриджей.

1. Откройте глобальный файл конфигурации MCP `~/.gemini/config/mcp_config.json` (создайте, если его нет). Альтернатива — через UI: **Additional Options (…) → MCP Servers** → редактирование конфигурации.
2. Добавьте сервер в секцию `mcpServers`:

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

   Вместо `url` допускается устаревший ключ `serverUrl`. Указывайте именно эндпоинт `/mcp` — legacy-транспорт HTTP+SSE (`/sse`) не используется.
3. Сохраните файл и обновите список серверов в **Additional Options (…) → MCP Servers** (или перезапустите Antigravity). Сервер должен перейти в статус подключённого и показать 18 инструментов.
4. Проверка: попросите агента в новом диалоге, например, «Вызови `system_info` у esp32-s3-cc-tool».

**Вариант через stdio-бридж.** Если ваша сборка Antigravity не передаёт пользовательские `headers` для HTTP-серверов (сервер отвечает `401`), подключите плату через бридж [`mcp-remote`](https://www.npmjs.com/package/mcp-remote) (нужен Node.js 18+):

```json
{
  "mcpServers": {
    "esp32-s3-cc-tool": {
      "command": "npx",
      "args": [
        "-y", "mcp-remote",
        "http://esp32-cc-tool.local/mcp",
        "--allow-http",
        "--header", "Authorization:${AUTH_HEADER}"
      ],
      "env": {
        "AUTH_HEADER": "Basic <base64(user:pass)>"
      }
    }
  }
}
```

### 2.3. Приложение Claude (Claude Desktop)

В Claude Desktop удалённые серверы, добавляемые через **Settings → Connectors → Add custom connector**, подключаются со стороны облака Anthropic и должны быть доступны из интернета по HTTPS. Плата в локальной сети по `http://` так недоступна, поэтому используется **локальный stdio-бридж `mcp-remote`**, который запускается самим приложением на вашем компьютере.

1. Установите **Node.js 18+** (нужны `node` и `npx` в `PATH`; проверка — `npx --version`).
2. Откройте файл конфигурации: в приложении **Settings → Developer → Edit Config**, либо напрямую:
   - macOS: `~/Library/Application Support/Claude/claude_desktop_config.json`
   - Windows: `%APPDATA%\Claude\claude_desktop_config.json`
3. Добавьте сервер в секцию `mcpServers` (существующие записи сохраните):

   ```json
   {
     "mcpServers": {
       "esp32-s3-cc-tool": {
         "command": "npx",
         "args": [
           "-y", "mcp-remote",
           "http://esp32-cc-tool.local/mcp",
           "--allow-http",
           "--header", "Authorization:${AUTH_HEADER}"
         ],
         "env": {
           "AUTH_HEADER": "Basic <base64(user:pass)>"
         }
       }
     }
   }
   ```

   Пояснения:
   - `--allow-http` — обязателен, так как `mcp-remote` по умолчанию разрешает нешифрованный HTTP только для `localhost`.
   - Значение заголовка вынесено в переменную `AUTH_HEADER` без пробела после `:` в аргументе — это обходит известную проблему экранирования пробелов в аргументах на Windows/в некоторых версиях Claude Desktop.
4. Полностью закройте Claude Desktop (на macOS — `Cmd+Q`, а не просто закрытие окна) и запустите заново.
5. Проверка: в окне чата откройте меню инструментов (значок ползунков / «Search and tools») — должен появиться сервер `esp32-s3-cc-tool` с 18 инструментами. Деструктивные инструменты Claude будет вызывать только после вашего подтверждения и с параметром `confirm: true`.

**Диагностика.** Логи MCP Claude Desktop: macOS — `~/Library/Logs/Claude/mcp*.log`, Windows — `%APPDATA%\Claude\logs\`. Типовые ошибки:

| Симптом | Причина и решение |
| :--- | :--- |
| `401 Unauthorized` | Неверная строка Base64 или отсутствует префикс `Basic ` в `AUTH_HEADER`. |
| `ENOTFOUND esp32-cc-tool.local` | mDNS не резолвится — укажите IP-адрес платы. |
| `Non-HTTPS URLs are only allowed for localhost` | Не добавлен флаг `--allow-http`. |
| `spawn npx ENOENT` | Node.js не установлен или `npx` не найден в `PATH` приложения — укажите полный путь к `npx` в `command`. |

### 2.4. Claude Code (CLI)

Claude Code поддерживает Streamable HTTP напрямую, бридж не требуется:

```bash
claude mcp add --transport http esp32-s3-cc-tool http://esp32-cc-tool.local/mcp \
  --header "Authorization: Basic <base64(user:pass)>"
claude mcp list    # проверка статуса подключения
```

---

## 3. Каталог инструментов (18 инструментов)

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

## 4. Типовые сценарии работы агента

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

## 5. Тестирование и CLI-вызов MCP (`./scripts/test_mcp.py`)

Скрипт `./scripts/test_mcp.py` позволяет без ручных `curl`-команд и без чтения `.env` проверить транспорт, JSON-RPC 2.0, каталог из 18 инструментов, защиту `confirm: true` у деструктивных инструментов и потоковую передачу через PSRAM (отчёт сохраняется в `build/logs/test_mcp.log`):

```bash
./scripts/test_mcp.py                                  # автотесты MCP-сервера
./scripts/test_mcp.py --with-target                    # + неразрушающие тесты CC2530/CC2531
./scripts/test_mcp.py --with-dump                      # + cc_start_dump и dump_read_chunk
./scripts/test_mcp.py --list-tools                     # компактная таблица 18 инструментов
./scripts/test_mcp.py --call system_info               # одиночный вызов инструмента
./scripts/test_mcp.py --call debug_memory --args '{"op":"sfr_read","addr":"0xE0"}'
```
