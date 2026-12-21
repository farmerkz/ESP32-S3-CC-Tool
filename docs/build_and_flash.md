# Сборка, настройка и прошивка (чистый ESP-IDF)

Проект рассчитан на нативный инструментарий **ESP-IDF v6.1.1** (`idf.py` / CMake) без использования PlatformIO или Arduino.

---

## 1. Подготовка окружения

Активируйте окружение ESP-IDF в терминале (при установке через **EIM** используется скрипт `activate_idf_*.sh`):

```bash
source ~/.espressif/tools/activate_idf_v6.1.1.sh
```

> При ручной установке без EIM используйте классический скрипт: `source ~/.espressif/v6.1.1/esp-idf/export.sh`.

Проверьте версию:

```bash
idf.py --version
# Ожидается: ESP-IDF v6.1.1
```

---

## 2. Настройка цели и параметров (`menuconfig`)

Установите целевой микроконтроллер `esp32s3` (подтянет `sdkconfig.defaults` и зависимости `espressif/mdns`, `espressif/led_strip`):

```bash
idf.py set-target esp32s3
```

При необходимости откройте конфигуратор и перейдите в раздел **`ESP32-S3 CC-Tool Configuration`**:

```bash
idf.py menuconfig
```

Доступные параметры `Kconfig.projbuild`:
- `CC_PIN_DC` (по умолчанию `4`) — линия тактирования `DC`;
- `CC_PIN_DD` (по умолчанию `5`) — линия данных `DD`;
- `CC_PIN_RESET` (по умолчанию `6`) — линия сброса `RESET_N`;
- `CC_DEBUG_HALF_CYCLE_US` (по умолчанию `1` мкс, диапазон `1..10`) — полупериод такта bit-banging; при длинных соединительных проводах увеличьте до `2–3` мкс;
- `CC_RESET_PULSE_MS` (по умолчанию `2` мс) — длительность импульса сброса и стабилизации;
- `CC_STATUS_LED_ENABLE` (`y`), `CC_STATUS_LED_GPIO` (`48`), `CC_STATUS_LED_BRIGHTNESS` (`16`) — управление встроенным `WS2812`;
- `CC_WIFI_AP_SSID` (`"ESP32-S3-CC-Tool"`), `CC_WIFI_AP_PASS` (`"12345678"`), `CC_MDNS_HOSTNAME` (`"esp32-cc-tool"`).

---

## 2.1. Встроенные настройки Wi-Fi и Web-авторизации (`.env`)

Для задания резервной STA-сети и логина/пароля базовой авторизации веб-интерфейса (HTTP Basic Auth) по умолчанию используется файл `.env` в корне проекта (шаблон [`.env.example`](../.env.example), сам `.env` исключён из Git в [`.gitignore`](../.gitignore)):

```dotenv
DEFAULT_WIFI_SSID=MyHomeWiFi
DEFAULT_WIFI_PASS=MySecretPass
DEFAULT_WEB_USER=admin
DEFAULT_WEB_PASS=MyWebSecretPass
```

На этапе сборки скрипт [`tools/gen_env_config.py`](../tools/gen_env_config.py) формирует заголовок `default_env_config.h` в каталоге сборки (`build/`). Пароли в логи сборки и веб-API не выводятся.
- **Wi-Fi по умолчанию:** значения из `.env` не могут быть изменены из веб-интерфейса; во вкладке настроек («Настройки Wi-Fi») отображается только `DEFAULT_WIFI_SSID` в поле «только чтение».
- **HTTP Basic Auth:** при наличии данных в NVS (`"web-auth"`) используются они; если в NVS ничего не сохранено, применяются `DEFAULT_WEB_USER` / `DEFAULT_WEB_PASS` из `.env`. Логин и пароль веб-интерфейса можно изменить во вкладке настроек («Авторизация Web-интерфейса») — новые данные сохраняются в NVS и применяются немедленно.

Приоритет подключения Wi-Fi при старте устройства:
1. Сохранённые в NVS SSID и пароль (заданные в веб-меню настроек).
2. Встроенные SSID и пароль по умолчанию из `.env` (если NVS пуст или подключение не удалось).
3. Резервная точка доступа (`CC_WIFI_AP_SSID` / `CC_WIFI_AP_PASS`), если не удалось подключиться ни по п. 1, ни по п. 2.

---

## 3. Критические параметры `sdkconfig.defaults`

Для платы **ESP32-S3-SuperMini** (`ESP32-S3FH4R2`) в [`sdkconfig.defaults`](../sdkconfig.defaults) зафиксированы:
- **Flash 4 МБ QSPI:** `CONFIG_ESPTOOLPY_FLASHMODE_QIO=y`, `CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y`;
- **PSRAM 2 МБ QSPI (строго QUAD):** `CONFIG_SPIRAM=y`, `CONFIG_SPIRAM_MODE_QUAD=y` *(включение `OPI` приводит к циклической перезагрузке)*;
- **Консоль:** `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y` (встроенный USB-C, обход `USBOTG-4289`);
- **Таблица разделов:** [`partitions.csv`](../partitions.csv) — `nvs` (`24 КБ`), `otadata` (`8 КБ`), `phy_init` (`4 КБ`), `ota_0` (`0x1F0000` ≈ `1.94 МБ`), `ota_1` (`0x1F0000` ≈ `1.94 МБ`). Раздел под файловую систему не используется: буферы прошивки и дампа CC253x (2 × 256 КБ) размещаются в **QSPI PSRAM**.
- **Автоматический откат OTA (Rollback):** `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` — новая OTA-прошивка подтверждается только после успешной инициализации PSRAM и веб-сервера.
- **Распределение ядер и RTOS:** `CONFIG_FREERTOS_HZ=1000`, `CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0=y`, `CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`.

---

## 4. Сборка, прошивка и мониторинг

```bash
idf.py build
idf.py -p /dev/cu.usbmodem* flash monitor
```

> Если плата не переходит в режим загрузки автоматически, зажмите кнопку `BOOT` (`GPIO0`), кратковременно нажмите `RST` (или переподключите USB-C), затем отпустите `BOOT`.

Проверка размера бинарника относительно OTA-слота `ota_0`/`ota_1` (`0x1F0000` = 2 031 616 байт):

```bash
idf.py size
```

---

## 5. Обновление прошивки платы по OTA

После однократной прошивки платы с новой таблицей разделов по USB дальнейшие обновления `esp32_s3_cc_tool.bin` можно загружать по сети:

- **Через веб-интерфейс:** вкладка **Настройки (`SETTINGS`)** → карточка **«Прошивка платы (OTA)»** → выбрать `build/esp32_s3_cc_tool.bin`.
- **Через `curl` (с учётными данными Basic Auth):**
  ```bash
  curl -u "<user>:<pass>" --data-binary @build/esp32_s3_cc_tool.bin http://esp32-cc-tool.local/api/ota
  ```

Перед стиранием целевого OTA-слота проверяются magic-байты заголовка ESP32-S3 и `project_name == "esp32_s3_cc_tool"`, а при ошибке старта новой прошивки (PSRAM или HTTP-сервер) загрузчик автоматически откатывается на предыдущий рабочий слот.

---

## 6. Скрипты автоматизации (`scripts/`)

Чтобы не активировать ESP-IDF вручную и не передавать пароли в командной строке, используйте готовые исполняемые скрипты. Полные логи сохраняются в `build/logs/`, а параметры (`DEFAULT_WEB_USER`/`DEFAULT_WEB_PASS`, опциональные `CC_TOOL_HOST`, `CC_TOOL_PORT`, `CC_TOOL_WEB_USER`, `CC_TOOL_WEB_PASS`, `IDF_EXPORT_SH`) автоматически подтягиваются из `.env`.

### Сборка (`./scripts/build.sh`)

- `./scripts/build.sh` — автоматически находит `export.sh`, при необходимости выполняет `idf.py set-target esp32s3`, собирает проект и выводит компактную сводку (время, размер `build/esp32_s3_cc_tool.bin` в байтах и % от `ota_0`, warning'и в `main/`). Полный лог: `build/logs/build.log`.
- Полезные флаги: `--clean` (`fullclean` + `set-target`), `--reconfigure`, `--size`, `-v`/`--verbose`.

### Прошивка по USB (`./scripts/flash_usb.sh`)

- `./scripts/flash_usb.sh --list-ports` — список доступных serial-портов USB.
- `./scripts/flash_usb.sh` — автоопределение единственного `/dev/cu.usbmodem*`, прошивка (`flash`) и сохранение лога в `build/logs/flash_usb.log`.
- Полезные флаги: `-p <port>`, `-b <baud>`, `--app-only` (`app-flash`), `--capture-boot <сек>` (неинтерактивная запись лога старта в `build/logs/boot_usb.log`), `--monitor` (интерактивный монитор), `--erase-flash --yes` (полное стирание Flash с очисткой NVS).

### Прошивка по OTA (`./scripts/flash_ota.py`)

- `./scripts/flash_ota.py --dry-run` — проверка заголовка `esp_app_desc_t` в `build/esp32_s3_cc_tool.bin` и опрос `GET /api/system_info` без отправки прошивки.
- `./scripts/flash_ota.py` — потоковая отправка `POST /api/ota` с последующим ожиданием перезагрузки и проверкой переключения активного слота (`ota_0` ↔ `ota_1`). При сохранении прежнего слота возвращает ошибку (признак OTA rollback). Лог: `build/logs/flash_ota.log`.
- Полезные флаги: `--host <url|ip>`, `--bin <path>`, `--wait-reboot <сек>`, `--no-wait`, `--json`, `-v`.
