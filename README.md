# ESP32-S3-CC-Tool

Порт веб-программатора и отладчика [AlexClever/ESP32-CC-Tool](https://github.com/AlexClever/ESP32-CC-Tool) с `ESP32-C3` (PlatformIO) на плату **ESP32-S3-SuperMini** (`ESP32-S3FH4R2`) на **чистом ESP-IDF v6.1.1** (без PlatformIO и без Arduino-фреймворка).

Предназначен для прошивки, чтения дампа, верификации, блокировки (`DBGLOCK`) и внутрисхемной отладки микроконтроллеров Texas Instruments **CC2530**, **CC2531** (а также совместимых `CC2533`, `CC2540`, `CC2541`) по двухпроводному интерфейсу **CC Debug** через веб-интерфейс.

---

## Основные отличия от оригинала (`ESP32-C3`)

- **Платформа и сборка:** переведён на чистый `idf.py` / CMake (`ESP-IDF v6.1.1`), целевой чип `esp32s3` (`ESP32-S3FH4R2`: 2× Xtensa LX7 240 МГц, **4 МБ QSPI Flash**, **2 МБ QSPI PSRAM** в режиме `QUAD`).
- **Разделение по ядрам:** сетевой стек (Wi-Fi, lwIP, `esp_http_server`) привязан к **Core 0**, а задачи шины CC Debug (`Dump`, `Flash`, `Verify`) выполняются на **Core 1** и защищены общим мьютексом `cc_bus_mutex`.
- **Безопасная распиновка:** дефолтные пины перенесены с C3 (`7/5/4`) на чистые краевые пины ESP32-S3-SuperMini в банке `GPIO0–31` (`GPIO4/5/6`), с жёсткой валидацией в [`main/board_pins.h`](main/board_pins.h) (исключены strapping-пины `GPIO0`, `GPIO3`, `GPIO45`, `GPIO46`, USB `GPIO19/20`, внутренняя память `GPIO26–32`, UART0 `GPIO43/44` и LED `GPIO48`).
- **Консоль и загрузка:** используется встроенный `USB_SERIAL_JTAG` (`GPIO19`/`GPIO20`, обход errata `USBOTG-4289`).
- **Статусный RGB-светодиод:** добавлена индикация состояния на встроенном `WS2812` (`GPIO48`) через `espressif/led_strip` (RMT v2, синхронное тактирование `APB` для обхода `RMT-176`/`RMT-897`) по цветовой конвенции `CC-Debugger`.
- **Буферы прошивки и дампа в PSRAM (без LittleFS):** вместо файловой системы во встроенной Flash выделены два раздельных буфера по **256 КБ** в QSPI PSRAM (`image_store`): для загружаемого образа (потоковый декодер `ihex_decoder` принимает как `.bin`, так и Intel `.hex` напрямую через `POST /upload`) и для дампа Flash (`GET /download/dump.bin`). Это исключает износ Flash, блокировки кэша при записи и позволяет прошивать/верифицировать один образ несколько раз подряд.
- **Локальное OTA-обновление платы и Rollback:** 4 МБ Flash размечена под два слота по `1.94 МБ` (`ota_0` и `ota_1`, `otadata`) с включённым автоматическим откатом (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`). Обновление самой `ESP32-S3` выполняется через вкладку настроек веб-интерфейса или `POST /api/ota` с проверкой заголовка образа.
- **Встроенный MCP-сервер (`POST /mcp`):** автономный сервер Model Context Protocol (Streamable HTTP, JSON-RPC 2.0) с каталогом из 18 инструментов для управления программатором, потоковой загрузки `.bin`/`.hex` в PSRAM, чтения дампов и отладки 8051 (защищён общей HTTP Basic Auth).
- **Сохранение Secondary IEEE MAC:** отображение обоих адресов (Primary `0x780C` и Secondary `flash_size - 24`), автоматическое сохранение/восстановление кастомного Secondary IEEE MAC при прошивке и учёт при верификации.
- **Исправления апстрима:** поддержка `.bin` в диалоге выбора файла (`accept=".hex,.bin"`), потокобезопасная защита `isBusy` и `cc_bus_mutex`, JSON-экранирование статуса, увеличенный стек задачи перезагрузки (`4096` Б), корректная обработка ошибок шины в Debug API и импульс сброса `2 мс` под RC-цепь.

---

## Быстрый старт (чистый ESP-IDF)

При необходимости вшить домашний Wi-Fi и учётные данные базовой авторизации (HTTP Basic Auth) по умолчанию задайте их в файле `.env` в корне проекта (шаблон — [`.env.example`](.env.example), сам `.env` добавлен в [`.gitignore`](.gitignore)):

```dotenv
DEFAULT_WIFI_SSID=MyHomeWiFi
DEFAULT_WIFI_PASS=MySecretPass
DEFAULT_WEB_USER=admin
DEFAULT_WEB_PASS=MyWebSecretPass
```

Сборка и прошивка:

```bash
source ~/.espressif/tools/activate_idf_v6.1.1.sh   # при установке через EIM (или ~/.espressif/v6.1.1/esp-idf/export.sh)
idf.py set-target esp32s3
idf.py menuconfig   # при необходимости: ESP32-S3 CC-Tool Configuration
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

Приоритет подключения Wi-Fi при запуске:
1. Если в NVS (через вкладку настроек веб-интерфейса) сохранены SSID и пароль — устройство пытается подключиться к ним.
2. Если учётные данные в NVS не заданы или подключение не удалось — устройство пытается подключиться к сети по умолчанию из `.env` (вшивается в прошивку, не изменяется через UI; сам SSID по умолчанию отображается в настройках в режиме «только чтение»).
3. Если оба варианта не удались — поднимается резервная точка доступа **`ESP32-S3-CC-Tool`** (пароль по умолчанию **`12345678`**), веб-интерфейс доступен по `http://192.168.4.1` или `http://esp32-cc-tool.local` (mDNS).

Доступ к веб-интерфейсу и API защищён **HTTP Basic Auth** (если в NVS или `.env` задан `DEFAULT_WEB_USER`). Имя пользователя и пароль можно в любой момент сменить во вкладке настроек (сохраняются в NVS `"web-auth"` и применяются сразу без перезагрузки).

---

## Скрипты автоматизации (`scripts/`)

Для сборки, прошивки (USB / OTA) и тестирования без ручных цепочек команд подготовлен автономный комплект скриптов (полные логи сохраняются в `build/logs/`, учётные данные подхватываются из `.env` автоматически):

| Скрипт | Назначение | Подробности |
| :--- | :--- | :--- |
| `./scripts/build.sh` | Тихая сборка `idf.py build`, отчёт по размеру `ota_0` и warning'ам `main/` | [build_and_flash.md](docs/build_and_flash.md) |
| `./scripts/flash_usb.sh` | Прошивка через USB-C (`--list-ports`, `--app-only`, `--capture-boot`) | [build_and_flash.md](docs/build_and_flash.md) |
| `./scripts/flash_ota.py` | Потоковое OTA-обновление по HTTP с pre-flight проверкой и контролем слота | [build_and_flash.md](docs/build_and_flash.md) |
| `./scripts/test_api.py` | Набор автотестов HTTP API и отладчика (`--readonly`, `--with-target`) | [api.md](docs/api.md) |
| `./scripts/test_mcp.py` | Автотесты MCP-сервера + `--list-tools` и `--call <tool>` | [mcp_server.md](docs/mcp_server.md) |

---

## Схема подключения по умолчанию (`ESP32-S3-SuperMini`)

| Сигнал CC Debug | ESP32-S3-SuperMini | 10-pin TI Header | CC2530 / CC2531 (QFN40) |
| :--- | :--- | :--- | :--- |
| **`DC`** (Clock) | **`GPIO4`** | Pin 3 (`DC`) | `P2_2` (пин 34) |
| **`DD`** (Data) | **`GPIO5`** | Pin 4 (`DD`) | `P2_1` (пин 35) |
| **`RESET_N`** (Active-LOW) | **`GPIO6`** | Pin 7 (`RESETn`) | `RESET_N` (пин 20) |
| **`GND`** | **`GND`** | Pin 1 (`GND`) | `GND` / EP |
| **`3V3`** (питание цели, опц.) | **`3V3`** (≤ 200 мА) | Pin 9 + Pin 2 (`VDD`) | `AVDD`/`DVDD` (2.0–3.6 В) |

> [!CAUTION]
> - **GPIO ESP32-S3 не толерантны к 5 В** (максимум `3.6 В`).
> - **Никогда не подавайте питание на пин `5V` одновременно с подключённым кабелем `USB-C`.**
> - **Не подключайте к линиям отладки `GPIO45`** (`VDD_SPI` strapping — подтяжка в `1` при старте переводит встроенную Flash на 1.8 В и блокирует загрузку платы).

---

## Подробная документация

- [Схема подключения, питание и статусный LED](docs/wiring.md)
- [Сборка, настройка `menuconfig` и прошивка](docs/build_and_flash.md)
- [Справочник HTTP API и отладчика](docs/api.md)
- [Встроенный MCP-сервер (Streamable HTTP, 18 инструментов)](docs/mcp_server.md) — включая [подключение клиентов Antigravity 2, Claude Desktop и Claude Code](docs/mcp_server.md#2-подключение-mcp-клиентов)
- [Архитектурные заметки порта и верификация по даташитам](docs/porting_notes.md)
