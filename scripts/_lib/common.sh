#!/usr/bin/env bash
# Общие вспомогательные функции для shell-скриптов проекта ESP32-S3-CC-Tool.

# Определение корня проекта относительно scripts/_lib/common.sh
COMMON_LIB_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${COMMON_LIB_DIR}/../.." && pwd)"
LOGS_DIR="${PROJECT_ROOT}/build/logs"

# Гарантирует существование каталога для логов
ensure_logs_dir() {
    mkdir -p "${LOGS_DIR}"
}

# Текущее время в миллисекундах (через python3, так как BSD date на macOS не поддерживает %3N)
now_ms() {
    python3 -c 'import time; print(int(time.time() * 1000))'
}

# Форматирование длительности в секундах с точностью до десятых (например, "12.4s")
format_elapsed_s() {
    local start_ms="$1"
    local end_ms="$2"
    python3 -c "print(f'{max(0, (${end_ms} - ${start_ms})) / 1000.0:.1f}s')"
}

# Форматирование числа с разделителями тысяч или в КБ/МБ
format_bytes_human() {
    local bytes="$1"
    python3 -c "
b = int(${bytes})
if b >= 1024 * 1024:
    print(f'{b:,} B ({b / (1024 * 1024):.2f} MiB)')
elif b >= 1024:
    print(f'{b:,} B ({b / 1024:.1f} KiB)')
else:
    print(f'{b:,} B')
"
}

# Компактные функции вывода статусов
log_ok() {
    printf '[OK] %s\n' "$*"
}

log_warn() {
    printf '[WARN] %s\n' "$*"
}

log_fail() {
    printf '[FAIL] %s\n' "$*" >&2
}

# Безопасное чтение ключа из .env без выполнения shell-кода (без source).
# Никогда не логирует значения. Поддерживает комментарии, export, кавычки и escape-последовательности.
read_dotenv_key() {
    local target_key="$1"
    local env_file="${PROJECT_ROOT}/.env"
    if [[ ! -f "${env_file}" ]]; then
        return 0
    fi
    python3 - "${env_file}" "${target_key}" <<'PY'
import os, sys

env_path, target_key = sys.argv[1], sys.argv[2]
if not os.path.isfile(env_path):
    sys.exit(0)

def unescape_dq(raw: str) -> str:
    out = []
    i = 0
    n = len(raw)
    esc = {"\\": "\\", '"': '"', "n": "\n", "r": "\r", "t": "\t"}
    while i < n:
        ch = raw[i]
        if ch == "\\" and i + 1 < n and raw[i + 1] in esc:
            out.append(esc[raw[i + 1]])
            i += 2
        else:
            out.append(ch)
            i += 1
    return "".join(out)

def parse_val(raw_val: str) -> str:
    val = raw_val.strip()
    if not val:
        return ""
    q = val[0]
    if q in ('"', "'"):
        i = 1
        n = len(val)
        while i < n:
            if q == '"' and val[i] == "\\":
                i += 2
                continue
            if val[i] == q:
                inner = val[1:i]
                return unescape_dq(inner) if q == '"' else inner
            i += 1
        inner = val[1:]
        return unescape_dq(inner) if q == '"' else inner
    for idx, ch in enumerate(val):
        if ch == "#" and idx > 0 and val[idx - 1] in (" ", "\t"):
            return val[:idx].rstrip()
    return val

val_found = ""
with open(env_path, "r", encoding="utf-8-sig") as f:
    for raw_line in f:
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("export "):
            line = line[len("export "):].lstrip()
        if "=" not in line:
            continue
        k, raw_v = line.split("=", 1)
        if k.strip() == target_key:
            val_found = parse_val(raw_v)

sys.stdout.write(val_found)
PY
}

# Раскрытие ведущего '~/' или '$HOME'/'${HOME}' в пути
expand_user_path() {
    local raw_path="$1"
    if [[ "${raw_path}" == "~/"* ]]; then
        printf '%s/%s\n' "${HOME}" "${raw_path#"~/"}"
    elif [[ "${raw_path}" == "~" ]]; then
        printf '%s\n' "${HOME}"
    elif [[ "${raw_path}" == "\${HOME}/"* ]]; then
        printf '%s/%s\n' "${HOME}" "${raw_path#"\${HOME}/"}"
    elif [[ "${raw_path}" == "\$HOME/"* ]]; then
        printf '%s/%s\n' "${HOME}" "${raw_path#"\$HOME/"}"
    else
        printf '%s\n' "${raw_path}"
    fi
}

# Поиск скрипта активации окружения ESP-IDF (EIM activate_idf_*.sh или классический export.sh)
resolve_idf_export() {
    # 1. Явная переменная окружения или ключ в .env
    if [[ -n "${IDF_EXPORT_SH:-}" ]]; then
        local env_var_export
        env_var_export="$(expand_user_path "${IDF_EXPORT_SH}")"
        if [[ -f "${env_var_export}" ]]; then
            printf '%s\n' "${env_var_export}"
            return 0
        fi
    fi
    local env_export
    env_export="$(read_dotenv_key "IDF_EXPORT_SH")"
    if [[ -n "${env_export}" ]]; then
        env_export="$(expand_user_path "${env_export}")"
        if [[ -f "${env_export}" ]]; then
            printf '%s\n' "${env_export}"
            return 0
        fi
    fi

    local eim_json="${HOME}/.espressif/tools/eim_idf.json"

    # 2. Текущий IDF_PATH (сначала ищем activationScript в EIM, затем классический export.sh)
    if [[ -n "${IDF_PATH:-}" ]]; then
        if [[ -f "${eim_json}" ]]; then
            local matched_eim=""
            matched_eim="$(python3 - "${eim_json}" "${IDF_PATH}" <<'PY'
import json, os, sys
json_path, target_path = sys.argv[1], os.path.realpath(sys.argv[2])
try:
    with open(json_path, "r", encoding="utf-8") as f:
        data = json.load(f)
    for item in data.get("idfInstalled") or []:
        p = item.get("path") or ""
        act = item.get("activationScript") or ""
        if p and act and os.path.realpath(p) == target_path and os.path.isfile(act):
            print(act)
            break
except Exception:
    pass
PY
)"
            if [[ -n "${matched_eim}" ]]; then
                printf '%s\n' "${matched_eim}"
                return 0
            fi
        fi
        if [[ -f "${IDF_PATH}/export.sh" ]]; then
            printf '%s\n' "${IDF_PATH}/export.sh"
            return 0
        fi
    fi

    # 3. Выбранная установка в EIM (~/.espressif/tools/eim_idf.json)
    if [[ -f "${eim_json}" ]]; then
        local selected_eim=""
        selected_eim="$(python3 - "${eim_json}" <<'PY'
import json, os, sys
try:
    with open(sys.argv[1], "r", encoding="utf-8") as f:
        data = json.load(f)
    installed = data.get("idfInstalled") or []
    sel_id = data.get("idfSelectedId")
    chosen = None
    for item in installed:
        if sel_id and item.get("id") == sel_id and item.get("status", "finished") == "finished":
            chosen = item
            break
    if chosen is None:
        finished = [item for item in installed if item.get("status") == "finished"]
        if finished:
            chosen = finished[-1]
    if chosen:
        act = chosen.get("activationScript") or ""
        if act and os.path.isfile(act):
            print(act)
except Exception:
    pass
PY
)"
        if [[ -n "${selected_eim}" ]]; then
            printf '%s\n' "${selected_eim}"
            return 0
        fi
    fi

    # 4. Последний EIM-скрипт ~/.espressif/tools/activate_idf_*.sh (сортировка по версиям)
    local latest=""
    local match
    local eim_candidates=()
    for match in "${HOME}"/.espressif/tools/activate_idf_*.sh; do
        if [[ -f "${match}" ]]; then
            eim_candidates+=("${match}")
        fi
    done
    if [[ ${#eim_candidates[@]} -gt 0 ]]; then
        latest="$(printf '%s\n' "${eim_candidates[@]}" | sort -V | tail -n 1)"
        if [[ -f "${latest}" ]]; then
            printf '%s\n' "${latest}"
            return 0
        fi
    fi

    # 5. Последняя найденная версия в ${HOME}/.espressif/*/esp-idf/export.sh (сортировка по версиям)
    local candidates=()
    for match in "${HOME}"/.espressif/*/esp-idf/export.sh; do
        if [[ -f "${match}" ]]; then
            candidates+=("${match}")
        fi
    done
    if [[ ${#candidates[@]} -gt 0 ]]; then
        latest="$(printf '%s\n' "${candidates[@]}" | sort -V | tail -n 1)"
        if [[ -f "${latest}" ]]; then
            printf '%s\n' "${latest}"
            return 0
        fi
    fi

    return 1
}

# Тихая активация окружения ESP-IDF с перенаправлением вывода в лог-файл
activate_esp_idf() {
    local log_file="$1"

    if command -v idf.py >/dev/null 2>&1 && [[ -n "${IDF_PATH:-}" ]]; then
        return 0
    fi

    local export_sh=""
    if ! export_sh="$(resolve_idf_export)"; then
        log_fail "Не найден export.sh для ESP-IDF. Задайте IDF_EXPORT_SH в окружении или .env."
        return 1
    fi

    # Отключаем set -u на время выполнения export.sh (скрипты ESP-IDF могут обращаться к неинициализированным переменным)
    local nounset_was_on=0
    if [[ $- == *u* ]]; then
        nounset_was_on=1
        set +u
    fi

    # shellcheck source=/dev/null
    if ! source "${export_sh}" >> "${log_file}" 2>&1; then
        if [[ ${nounset_was_on} -eq 1 ]]; then
            set -u
        fi
        log_fail "Ошибка активации ESP-IDF (${export_sh}). Хвост лога:"
        tail -n 20 "${log_file}" >&2 || true
        return 1
    fi

    if [[ ${nounset_was_on} -eq 1 ]]; then
        set -u
    fi

    if ! command -v idf.py >/dev/null 2>&1; then
        log_fail "idf.py недоступен после выполнения ${export_sh}. Хвост лога:"
        tail -n 15 "${log_file}" >&2 || true
        return 1
    fi
    return 0
}

# Чтение размера OTA-слота ota_0 из partitions.csv (по умолчанию 2031616 = 0x1F0000)
parse_ota_slot_size() {
    local part_file="${PROJECT_ROOT}/partitions.csv"
    python3 - "${part_file}" <<'PY'
import os, sys

path = sys.argv[1]
default_size = 0x1F0000
if not os.path.isfile(path):
    print(default_size)
    sys.exit(0)

with open(path, "r", encoding="utf-8") as f:
    for raw in f:
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = [p.strip() for p in line.split(",")]
        if len(parts) >= 5 and parts[0] == "ota_0":
            sz_str = parts[4].lower()
            try:
                if sz_str.endswith("k"):
                    print(int(sz_str[:-1], 0) * 1024)
                elif sz_str.endswith("m"):
                    print(int(sz_str[:-1], 0) * 1024 * 1024)
                else:
                    print(int(sz_str, 0))
                sys.exit(0)
            except ValueError:
                pass
print(default_size)
PY
}
