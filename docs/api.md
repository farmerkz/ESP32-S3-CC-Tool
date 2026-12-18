# Справочник HTTP API

Все маршруты реализованы в [`main/web_server.cpp`](../main/web_server.cpp) и защищены **HTTP Basic Auth** (если задан логин в NVS `"web-auth"` или в `.env`; при отсутствии/неверном заголовке `Authorization` возвращается `401 Unauthorized` с `WWW-Authenticate: Basic`). Конечные точки с пометкой **[guarded]** защищены флагом занятости `isSystemBusy()` и мьютексом шины `cc_bus_mutex`: при активной фоновой операции (`Dump`/`Flash`/`Verify`) они возвращают `BUSY`.

## Статические ресурсы и системное API

| Метод | Маршрут | Параметры | Ответ | Примечание |
| :--- | :--- | :--- | :--- | :--- |
| `GET` | `/` | — | `text/html` | Встроенный `index.html` (`EMBED_TXTFILES`) |
| `GET` | `/script.js` | — | `application/javascript` | Логика UI и 8051-дизассемблер |
| `GET` | `/ihex_parser.js` | — | `application/javascript` | Парсер `.hex` / `.bin` в браузере |
| `GET` | `/api/lang` | — | `application/json` | Таблица переводов `lang.json` (включая `ru`) |
| `GET` | `/api/system_ip` | — | `text/plain` | Текущий IP-адрес STA или AP |
| `GET` | `/api/system_info` | — | `{"ip":"...","mode":"STA"\|"AP","default_ssid":"...","auth_user":"...","auth_enabled":bool,"fw_size":N,"fw_format":"bin"\|"hex"\|"none","dump_size":N,"app_version":"...","ota_partition":"ota_0"\|"ota_1"}` | Режим Wi-Fi, IP, встроенный SSID, логин Basic Auth, размеры образов в PSRAM, версия прошивки и активный OTA-слот |
| `POST` | `/api/save_wifi` | `ssid=...&pass=...` (form) | `text/plain` | Сохраняет в NVS и перезагружает плату |
| `POST` | `/api/save_auth` **[guarded]** | `user=...&pass=...` (form) | `text/plain` или `400` | Сохраняет логин (1..32 Б, без `:`) и пароль (1..64 Б) Basic Auth в NVS `"web-auth"` и применяет без перезагрузки |
| `POST` | `/api/ota` **[guarded]** | тело: `esp32_s3_cc_tool.bin` | `OTA OK. Rebooting...` или `400`/`409` | Потоковое OTA-обновление ESP32-S3 с проверкой `esp_app_desc_t`, SHA-256 и перезагрузкой (при сбое старта — автоматический откат) |
| `POST` | `/mcp` | JSON-RPC 2.0 (≤ 32 КБ) | `application/json` или `202` | Встроенный MCP-сервер (Streamable HTTP, 18 инструментов); подробнее см. [mcp_server.md](mcp_server.md) |
| `GET`/`DELETE` | `/mcp` | — | `405` (`Allow: POST`) | Stateless MCP без SSE-сессий |

## Управление чипом и прошивкой

| Метод | Маршрут | Параметры | Ответ | Примечание |
| :--- | :--- | :--- | :--- | :--- |
| `GET` | `/api/init` **[guarded]** | — | `Init OK` или `500` | `enable_cc_debug()` + `clock_init()`, обновляет LED |
| `GET` | `/api/pins` | — | `{"clk":N,"data":N,"rst":N}` | Текущие GPIO из NVS / Kconfig |
| `POST` | `/api/save_pins` **[guarded]** | `clk=N&data=N&rst=N` | `text/plain` или `400` | Валидация безопасных пинов ESP32-S3-SuperMini (`board_pins.h`) |
| `GET` | `/api/info` **[guarded]** | — | JSON (см. ниже) | Определение чипа, Primary/Secondary MAC и превью Flash |
| `GET` | `/api/status` | — | `{"msg":"...","pct":N}` | Прогресс фоновой задачи (строка JSON экранируется) |
| `GET` | `/api/start_dump` | — | `Dump Start` / `BUSY` | Запуск задачи `task_Dump` на Core 1 |
| `GET` | `/api/start_flash` | `?preserve_mac=1\|0` (умолч. `1`) | `Flash Start` / `BUSY` | Запуск `task_Flash` на Core 1 с сохранением Secondary MAC |
| `GET` | `/api/start_verify` | — | `Verify Start` / `BUSY` | Запуск `task_Verify` на Core 1 (с учётом Secondary MAC) |
| `GET` | `/api/lock_chip` **[guarded]** | — | `LOCKED` или `500` | Устанавливает Lock Bits и `DBGLOCK=0` |
| `GET` | `/api/erase_chip` **[guarded]** | — | `ERASED` или `500` | Полное стирание `CHIP_ERASE` (снимает `DBGLOCK`) |
| `GET` | `/download/dump.bin` **[guarded]** | — | `application/octet-stream` | Скачивание дампа из 256 КБ буфера PSRAM |
| `POST` | `/upload` **[guarded]** | `?format=bin\|hex` (опц.), тело: образ `.bin` или `.hex` | `Upload OK` или `400` | Потоковый разбор `.bin` (до 256 КБ) или Intel `.hex` (тело до 1 МБ, образ до 256 КБ) в буфер PSRAM |

### Формат ответа `/api/info`

```json
{
  "model": "CC2530",
  "rev": "0x24",
  "mac": "00:12:4B:00:12:34:56:78",
  "secondary_mac": "FF:FF:FF:FF:FF:FF:FF:FF",
  "secondary_mac_set": false,
  "flash": "256 KB",
  "sram": "8 KB",
  "usb": false,
  "locked": false,
  "preview": "02 13 05 02 03 FF FF ...",
  "raw": ""
}
```

- `mac` — заводской **Primary IEEE MAC** из Information Page (`0x780C`, не стирается при `CHIP_ERASE`).
- `secondary_mac` — пользовательский **Secondary IEEE MAC** из конца верхней страницы Flash (`flash_size - 24`); `secondary_mac_set: true`, если адрес отличается от `FF:FF:FF:FF:FF:FF:FF:FF`.
- При `locked: true` область XDATA недоступна, но `model` и `rev` считываются командой `GET_CHIP_ID` (`0x68`).

## API отладчика (`Debug API`, все **[guarded]**)

| Метод | Маршрут | Параметры | Ответ | Примечание |
| :--- | :--- | :--- | :--- | :--- |
| `GET` | `/api/debug/status` | — | `{"halted":bool,"raw":"0x.."}` | Статус CPU (`READ_STATUS`) |
| `GET` | `/api/debug/halt` | — | `HALTED` или `500` | Остановка ядра 8051 (`0x44`) |
| `GET` | `/api/debug/resume` | — | `RUNNING` или `500` | Продолжение выполнения (`0x4C`) |
| `GET` | `/api/debug/step` | — | `STEPPED` или `500` | Пошаговое выполнение (`0x58`) |
| `GET` | `/api/debug/read` | `addr` (hex) | `{"addr":"...","val":"0x.."}` | Чтение XDATA/XREG (`MOVX`) |
| `GET` | `/api/debug/write` | `addr`, `val` (hex) | `OK` или `500` | Запись XDATA/XREG (`MOVX`) |
| `GET` | `/api/debug/registers` | — | JSON с `PC, ACC, B, PSW, SP, DPTR, P0-P2, R0-R7` | Снимок регистров 8051 |
| `GET` | `/api/debug/mem` | `addr` (hex), `len` (dec ≤ 512) | `text/plain` hex-строка | Пакетное чтение XDATA |
| `GET` | `/api/debug/sfr_read` | `addr` (hex `0x00..0xFF`) | `{"addr":"...","val":"0x.."}` | Прямое чтение SFR (`MOV A, direct`) |
| `GET` | `/api/debug/sfr_write` | `addr`, `val` (hex) | `OK` или `500` | Прямая запись SFR (`MOV direct, #data`) |
| `GET` | `/api/debug/bp` | `addr` (hex или `off`) | `BP SET @ ...` / `BP DISABLED` | Аппаратный breakpoint #0 (`0x38`) |

---

## Автоматическое тестирование API (`./scripts/test_api.py`)

Скрипт `./scripts/test_api.py` проверяет HTTP Basic Auth, статические ресурсы, системные маршруты, негативную валидацию (без изменения NVS и без перезагрузок), загрузку `.bin`/`.hex` в PSRAM и (опционально) команды отладчика при подключённом целевом чипе. Учётные данные и хост берутся из `.env` (`CC_TOOL_HOST` / `DEFAULT_WEB_*`), полный отчёт пишется в `build/logs/test_api.log`.

```bash
./scripts/test_api.py                    # базовый прогон (без целевого чипа)
./scripts/test_api.py --readonly         # без записи тестового образа в PSRAM (/upload)
./scripts/test_api.py --with-target      # + неразрушающие тесты CC Debug / Debug API
./scripts/test_api.py --with-dump        # + полный цикл start_dump и download/dump.bin
./scripts/test_api.py --json             # машиночитаемый JSON-отчёт
```
