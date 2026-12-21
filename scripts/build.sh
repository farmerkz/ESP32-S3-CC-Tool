#!/usr/bin/env bash
# Компактная сборка прошивки ESP32-S3-CC-Tool на чистом ESP-IDF.
# Полный вывод сборки сохраняется в build/logs/build.log.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=scripts/_lib/common.sh
source "${SCRIPT_DIR}/_lib/common.sh"

DO_CLEAN=0
DO_RECONFIGURE=0
DO_SIZE=0
VERBOSE=0

usage() {
    cat <<'EOF'
Использование: ./scripts/build.sh [опции]

Опции:
  --clean         Выполнить idf.py fullclean и set-target esp32s3 перед сборкой
  --reconfigure   Выполнить idf.py reconfigure перед сборкой
  --size          Вывести краткую сводку idf.py size (RAM/Flash)
  -v, --verbose   Дублировать полный вывод сборки в stdout
  -h, --help      Показать эту справку
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --clean)
            DO_CLEAN=1
            shift
            ;;
        --reconfigure)
            DO_RECONFIGURE=1
            shift
            ;;
        --size)
            DO_SIZE=1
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

cd "${PROJECT_ROOT}"

BUILD_LOG="${LOGS_DIR}/build.log"
TMP_LOG="/tmp/esp32_s3_cc_tool_clean_$$.log"

cleanup_tmp() {
    rm -f "${TMP_LOG}"
}
trap cleanup_tmp EXIT

run_idf_step() {
    local step_log="$1"
    shift
    if [[ ${VERBOSE} -eq 1 ]]; then
        idf.py "$@" 2>&1 | tee -a "${step_log}"
        return "${PIPESTATUS[0]}"
    else
        idf.py "$@" >> "${step_log}" 2>&1
        return $?
    fi
}

print_build_errors() {
    local log_file="$1"
    local exit_code="$2"
    local elapsed="$3"

    log_fail "Build failed (exit ${exit_code}, ${elapsed})"
    local filtered
    filtered="$(grep -E '(error:|fatal error:|CMake Error|undefined reference|FAILED:|ninja: build stopped|Error:)' "${log_file}" | head -n 40 || true)"
    if [[ -n "${filtered}" ]]; then
        printf '%s\n' "${filtered}" >&2
    else
        printf '%s\n' "--- Последние 25 строк лога ---" >&2
        tail -n 25 "${log_file}" >&2 || true
    fi
    printf 'Лог: %s\n' "${log_file}" >&2
}

T_START="$(now_ms)"

if [[ ${DO_CLEAN} -eq 1 ]]; then
    : > "${TMP_LOG}"
    activate_esp_idf "${TMP_LOG}"
    if [[ -f "${PROJECT_ROOT}/build/CMakeCache.txt" ]]; then
        if ! run_idf_step "${TMP_LOG}" fullclean; then
            T_END="$(now_ms)"
            ELAPSED="$(format_elapsed_s "${T_START}" "${T_END}")"
            print_build_errors "${TMP_LOG}" "$?" "${ELAPSED}"
            exit 1
        fi
    fi
    # Если после fullclean внутри build/ осталась только папка logs/, set-target откажется её чистить
    rm -rf "${PROJECT_ROOT}/build"
    ACTIVE_LOG="${TMP_LOG}"
else
    ensure_logs_dir
    : > "${BUILD_LOG}"
    activate_esp_idf "${BUILD_LOG}"
    ACTIVE_LOG="${BUILD_LOG}"
fi

# Автоматическая настройка цели esp32s3 при отсутствии sdkconfig или неверной цели
NEED_SET_TARGET=0
if [[ ${DO_CLEAN} -eq 1 || ! -f "${PROJECT_ROOT}/sdkconfig" ]]; then
    NEED_SET_TARGET=1
elif ! grep -q '^CONFIG_IDF_TARGET="esp32s3"' "${PROJECT_ROOT}/sdkconfig"; then
    NEED_SET_TARGET=1
fi

if [[ ${NEED_SET_TARGET} -eq 1 ]]; then
    if ! run_idf_step "${ACTIVE_LOG}" set-target esp32s3; then
        rc=$?
        T_END="$(now_ms)"
        ensure_logs_dir
        if [[ "${ACTIVE_LOG}" == "${TMP_LOG}" ]]; then
            mv "${TMP_LOG}" "${BUILD_LOG}"
        fi
        print_build_errors "${BUILD_LOG}" "${rc}" "$(format_elapsed_s "${T_START}" "${T_END}")"
        exit 1
    fi
    if [[ "${ACTIVE_LOG}" == "${TMP_LOG}" ]]; then
        ensure_logs_dir
        mv "${TMP_LOG}" "${BUILD_LOG}"
        ACTIVE_LOG="${BUILD_LOG}"
    fi
elif [[ ${DO_RECONFIGURE} -eq 1 ]]; then
    if ! run_idf_step "${ACTIVE_LOG}" reconfigure; then
        rc=$?
        T_END="$(now_ms)"
        print_build_errors "${ACTIVE_LOG}" "${rc}" "$(format_elapsed_s "${T_START}" "${T_END}")"
        exit 1
    fi
fi

if ! run_idf_step "${ACTIVE_LOG}" build; then
    rc=$?
    T_END="$(now_ms)"
    print_build_errors "${ACTIVE_LOG}" "${rc}" "$(format_elapsed_s "${T_START}" "${T_END}")"
    exit 1
fi

T_END="$(now_ms)"
ELAPSED="$(format_elapsed_s "${T_START}" "${T_END}")"

BIN_PATH="${PROJECT_ROOT}/build/esp32_s3_cc_tool.bin"
if [[ ! -f "${BIN_PATH}" ]]; then
    log_fail "Сборка завершилась без ошибок, но бинарник не найден: ${BIN_PATH}"
    exit 1
fi

BIN_SIZE="$(wc -c < "${BIN_PATH}" | tr -d ' ')"
OTA_SLOT_SIZE="$(parse_ota_slot_size)"
IDF_VER="$(idf.py --version 2>/dev/null | head -n 1 || echo "ESP-IDF")"

# Расчёт процентов и свободного остатка OTA-слота
SLOT_INFO="$(python3 -c "
b = int(${BIN_SIZE})
s = int(${OTA_SLOT_SIZE})
pct = (b * 100.0 / s) if s > 0 else 0.0
free_b = s - b
print(f'{b:,} B / {s:,} B ({pct:.1f}% от ota_0, свободно {free_b:,} B)')
")"

# Статус .env из вывода tools/gen_env_config.py (пароли туда не пишутся)
ENV_LINE="$(grep -E 'Default Wi-Fi STA:' "${BUILD_LOG}" | tail -n 1 | sed 's/^--[[:space:]]*//' || true)"

# Подсчёт warning'ов в исходниках проекта (main/)
MAIN_WARN_LINES="$(grep -E '/main/.*:[0-9]+:[0-9]+: warning:' "${BUILD_LOG}" || true)"
if [[ -n "${MAIN_WARN_LINES}" ]]; then
    MAIN_WARN_COUNT="$(printf '%s\n' "${MAIN_WARN_LINES}" | wc -l | tr -d ' ')"
else
    MAIN_WARN_COUNT=0
fi

log_ok "Сборка успешна (${ELAPSED}, ${IDF_VER})"
printf 'Бинарник: %s (%s)\n' "build/esp32_s3_cc_tool.bin" "${SLOT_INFO}"
if [[ -n "${ENV_LINE}" ]]; then
    printf 'Env: %s\n' "${ENV_LINE}"
fi
printf 'Warnings (main/): %s\n' "${MAIN_WARN_COUNT}"
if [[ "${MAIN_WARN_COUNT}" -gt 0 ]]; then
    printf '%s\n' "${MAIN_WARN_LINES}" | head -n 10
fi

if [[ ${DO_SIZE} -eq 1 ]]; then
    printf '%s\n' "--- idf.py size ---"
    idf.py size 2>&1 | tee -a "${BUILD_LOG}" | grep -E '(Total image size:|Used static|Used DIRAM|Used IRAM|Used DRAM|Flash Code|Flash Data|^\s*[0-9]+)' | head -n 12 || true
fi

printf 'Лог: build/logs/build.log\n'
