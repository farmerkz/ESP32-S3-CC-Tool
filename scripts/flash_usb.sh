#!/usr/bin/env bash
# Прошивка платы ESP32-S3-SuperMini через USB (USB-Serial/JTAG) с компактным выводом.
# Полные логи сохраняются в build/logs/flash_usb.log и build/logs/boot_usb.log.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/_lib/common.sh
source "${SCRIPT_DIR}/_lib/common.sh"

PORT_ARG=""
BAUD_RATE="460800"
APP_ONLY=0
ERASE_FLASH=0
CONFIRM_YES=0
CAPTURE_BOOT_SEC=0
DO_MONITOR=0
LIST_PORTS=0
VERBOSE=0

usage() {
    cat <<'EOF'
Использование: ./scripts/flash_usb.sh [опции]

Опции:
  -p, --port <dev>       Последовательный порт (по умолч.: CC_TOOL_PORT или автопоиск /dev/cu.usbmodem*)
  -b, --baud <rate>      Скорость прошивки (по умолчанию: 460800)
  --app-only             Быстрая прошивка только приложения (idf.py app-flash)
  --erase-flash          Полное стирание Flash перед прошивкой (удалит NVS! Требует --yes)
  --yes                  Подтверждение деструктивного действия (--erase-flash)
  --capture-boot <сек>   Неинтерактивно записать serial-вывод старта в течение N секунд
  --monitor              Запустить интерактивный idf.py monitor (только для терминала человека)
  --list-ports           Показать доступные serial-порты и выйти
  -v, --verbose          Дублировать полный вывод esptool в stdout
  -h, --help             Показать эту справку
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        -p|--port)
            [[ $# -lt 2 ]] && { log_fail "Опция $1 требует аргумент"; exit 2; }
            PORT_ARG="$2"
            shift 2
            ;;
        -b|--baud)
            [[ $# -lt 2 ]] && { log_fail "Опция $1 требует аргумент"; exit 2; }
            BAUD_RATE="$2"
            shift 2
            ;;
        --app-only)
            APP_ONLY=1
            shift
            ;;
        --erase-flash)
            ERASE_FLASH=1
            shift
            ;;
        --yes)
            CONFIRM_YES=1
            shift
            ;;
        --capture-boot)
            [[ $# -lt 2 ]] && { log_fail "Опция $1 требует аргумент (секунды)"; exit 2; }
            CAPTURE_BOOT_SEC="$2"
            shift 2
            ;;
        --monitor)
            DO_MONITOR=1
            shift
            ;;
        --list-ports)
            LIST_PORTS=1
            shift
            ;;
        -v|--verbose)
            VERBOSE=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            log_fail "Неизвестный параметр: $1"
            usage >&2
            exit 2
            ;;
    esac
done

# Поиск доступных USB-портов на macOS/Linux
find_usb_ports() {
    local p
    local -a candidates=()
    shopt -s nullglob
    for p in /dev/cu.usbmodem* /dev/cu.usbserial* /dev/ttyACM* /dev/ttyUSB*; do
        candidates+=("$p")
    done
    shopt -u nullglob
    if [[ ${#candidates[@]} -gt 0 ]]; then
        printf '%s\n' "${candidates[@]}"
    fi
}

if [[ ${LIST_PORTS} -eq 1 ]]; then
    PORTS="$(find_usb_ports || true)"
    if [[ -z "${PORTS}" ]]; then
        log_warn "Последовательные порты USB не найдены."
        exit 0
    fi
    printf 'Доступные порты:\n%s\n' "${PORTS}"
    exit 0
fi

if [[ ${ERASE_FLASH} -eq 1 && ${CONFIRM_YES} -ne 1 ]]; then
    log_fail "Флаг --erase-flash стирает NVS (настройки Wi-Fi, пины, пароль Web Auth). Добавьте --yes для подтверждения."
    exit 2
fi

if ! [[ "${CAPTURE_BOOT_SEC}" =~ ^[0-9]+$ ]]; then
    log_fail "Значение --capture-boot должно быть целым неотрицательным числом секунд."
    exit 2
fi

# Разрешение порта: CLI -> env CC_TOOL_PORT -> .env CC_TOOL_PORT -> автопоиск /dev/cu.usbmodem*
PORT="${PORT_ARG}"
if [[ -z "${PORT}" && -n "${CC_TOOL_PORT:-}" ]]; then
    PORT="${CC_TOOL_PORT}"
fi
if [[ -z "${PORT}" ]]; then
    PORT="$(read_dotenv_key "CC_TOOL_PORT")"
fi
if [[ -z "${PORT}" ]]; then
    shopt -s nullglob
    MODEM_PORTS=(/dev/cu.usbmodem* /dev/ttyACM*)
    shopt -u nullglob
    if [[ ${#MODEM_PORTS[@]} -eq 0 ]]; then
        log_fail "USB-порт платы не найден (/dev/cu.usbmodem*). Подключите USB-C кабель (или удерживайте BOOT + нажмите RST) либо задайте --port."
        exit 1
    elif [[ ${#MODEM_PORTS[@]} -gt 1 ]]; then
        log_fail "Найдено несколько портов USB; укажите нужный через --port:"
        printf '  %s\n' "${MODEM_PORTS[@]}" >&2
        exit 1
    fi
    PORT="${MODEM_PORTS[0]}"
fi

if [[ ! -e "${PORT}" ]]; then
    log_fail "Указанный порт не существует: ${PORT}"
    exit 1
fi

cd "${PROJECT_ROOT}"
ensure_logs_dir
FLASH_LOG="${LOGS_DIR}/flash_usb.log"
: > "${FLASH_LOG}"

activate_esp_idf "${FLASH_LOG}"

# Проверка наличия собранного бинарника
BIN_PATH="${PROJECT_ROOT}/build/esp32_s3_cc_tool.bin"
if [[ ! -f "${BIN_PATH}" ]]; then
    log_fail "Собранный бинарник не найден (${BIN_PATH}). Сначала выполните ./scripts/build.sh."
    exit 1
fi

run_idf_flash_cmd() {
    if [[ ${VERBOSE} -eq 1 ]]; then
        idf.py "$@" 2>&1 | tee -a "${FLASH_LOG}"
        return "${PIPESTATUS[0]}"
    else
        idf.py "$@" >> "${FLASH_LOG}" 2>&1
        return $?
    fi
}

T_START="$(now_ms)"

if [[ ${ERASE_FLASH} -eq 1 ]]; then
    if ! run_idf_flash_cmd -p "${PORT}" -b "${BAUD_RATE}" erase-flash; then
        rc=$?
        log_fail "Ошибка erase-flash на порту ${PORT} (код ${rc})"
        tail -n 20 "${FLASH_LOG}" >&2 || true
        printf 'Лог: build/logs/flash_usb.log\n' >&2
        exit 1
    fi
fi

FLASH_TARGET="flash"
if [[ ${APP_ONLY} -eq 1 ]]; then
    FLASH_TARGET="app-flash"
fi

if ! run_idf_flash_cmd -p "${PORT}" -b "${BAUD_RATE}" "${FLASH_TARGET}"; then
    rc=$?
    T_END="$(now_ms)"
    ELAPSED="$(format_elapsed_s "${T_START}" "${T_END}")"
    log_fail "USB-прошивка не удалась (порт ${PORT}, код ${rc}, ${ELAPSED})"
    grep -E '(Failed to connect|Wrong boot mode|Resource busy|Permission denied|No such file|A fatal error|Error|Timed out)' "${FLASH_LOG}" | head -n 15 >&2 || tail -n 20 "${FLASH_LOG}" >&2 || true
    printf 'Подсказка: если плата не входит в режим загрузки, зажмите BOOT (GPIO0), нажмите RST и отпустите BOOT.\n' >&2
    printf 'Лог: build/logs/flash_usb.log\n' >&2
    exit 1
fi

T_END="$(now_ms)"
ELAPSED="$(format_elapsed_s "${T_START}" "${T_END}")"

CHIP_INFO="$(grep -E 'Chip is ' "${FLASH_LOG}" | tail -n 1 || true)"
MAC_INFO="$(grep -E '^MAC:' "${FLASH_LOG}" | tail -n 1 || true)"
HASH_OK="$(grep -c 'Hash of data verified' "${FLASH_LOG}" || true)"
WROTE_LINES="$(grep -E 'Wrote [0-9]+ bytes' "${FLASH_LOG}" | wc -l | tr -d ' ')"

log_ok "USB-прошивка завершена (${FLASH_TARGET}, ${ELAPSED})"
printf 'Порт: %s (baud %s)\n' "${PORT}" "${BAUD_RATE}"
if [[ -n "${CHIP_INFO}" || -n "${MAC_INFO}" ]]; then
    printf 'Устройство: %s %s\n' "${CHIP_INFO}" "${MAC_INFO}"
fi
printf 'Записано секций: %s | Hash verified: %s\n' "${WROTE_LINES}" "${HASH_OK}"
printf 'Лог: build/logs/flash_usb.log\n'

# Неинтерактивный захват вывода загрузки после hard_reset
if [[ ${CAPTURE_BOOT_SEC} -gt 0 ]]; then
    BOOT_LOG="${LOGS_DIR}/boot_usb.log"
    python3 - "${PORT}" "${CAPTURE_BOOT_SEC}" "${BOOT_LOG}" <<'PY'
import errno
import os
import select
import sys
import termios
import time

port = sys.argv[1]
duration = float(sys.argv[2])
log_path = sys.argv[3]

# После hard_reset порт USB_SERIAL_JTAG на macOS может переподключаться 0.5-2.5 с
deadline_open = time.monotonic() + 3.5
fd = None
while time.monotonic() < deadline_open:
    try:
        fd = os.open(port, os.O_RDONLY | os.O_NONBLOCK)
        break
    except OSError as exc:
        if exc.errno in (errno.ENOENT, errno.EBUSY, errno.EACCES):
            time.sleep(0.15)
        else:
            time.sleep(0.15)

if fd is None:
    print(f"[WARN] Не удалось открыть {port} для чтения бут-лога", file=sys.stderr)
    sys.exit(0)

try:
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
except Exception:
    pass

chunks = []
end_at = time.monotonic() + duration
try:
    while time.monotonic() < end_at:
        r, _, _ = select.select([fd], [], [], 0.2)
        if fd in r:
            try:
                data = os.read(fd, 4096)
                if data:
                    chunks.append(data)
            except BlockingIOError:
                pass
            except OSError:
                break
finally:
    os.close(fd)

raw_text = b"".join(chunks).decode("utf-8", errors="replace").replace("\r\n", "\n")
with open(log_path, "w", encoding="utf-8") as f:
    f.write(raw_text)

interesting = []
keywords = (
    "ESP-IDF",
    "spiram",
    "PSRAM",
    "ota",
    "OTA",
    "Wi-Fi",
    "WIFI",
    "IP",
    "mDNS",
    "HTTP",
    "MCP",
    "Web Basic Auth",
    "CC253",
    "Guru Meditation",
    "Backtrace",
    "assert",
    "ERROR",
    "E (",
)
for line in raw_text.splitlines():
    if any(k in line for k in keywords):
        interesting.append(line)

print(f"Бут-лог ({len(raw_text.splitlines())} строк) -> build/logs/boot_usb.log")
for line in interesting[:18]:
    print("  " + line)
PY
fi

if [[ ${DO_MONITOR} -eq 1 ]]; then
    exec idf.py -p "${PORT}" monitor
fi
