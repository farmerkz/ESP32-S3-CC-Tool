#!/usr/bin/env python3
"""Безопасное OTA-обновление ESP32-S3-CC-Tool по HTTP (POST /api/ota) с проверкой заголовка и смены слота."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import struct
import sys
import time

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR / "_lib"))

from device_client import (  # noqa: E402
    DeviceHttpClient,
    find_project_root,
    load_connection_config,
    parse_ota_slot_size,
)

ESP_IMAGE_HEADER_MAGIC = 0xE9
ESP_APP_DESC_MAGIC_WORD = 0xABCD5432
EXPECTED_PROJECT_NAME = "esp32_s3_cc_tool"
MIN_HEADER_LEN = 288  # sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t)


@dataclass
class FirmwareMeta:
    """Метаданные заголовка esp_app_desc_t из .bin-образа ESP32-S3."""

    path: Path
    size: int
    max_slot_size: int
    project_name: str
    version: str
    date: str
    time_str: str
    idf_version: str
    sha256_short: str


def validate_firmware_image(bin_path: Path, max_slot_size: int) -> FirmwareMeta:
    """Проверяет заголовок ESP32-S3-образа (эквивалент проверок в POST /api/ota)."""
    if not bin_path.is_file():
        raise ValueError(f"Файл прошивки не найден: {bin_path}")

    size = bin_path.stat().st_size
    if size < MIN_HEADER_LEN:
        raise ValueError(f"Файл слишком мал для образа ESP32-S3 ({size} < {MIN_HEADER_LEN} Б)")
    if size > max_slot_size:
        raise ValueError(
            f"Размер образа ({size:,} Б) превышает размер OTA-слота ota_0 ({max_slot_size:,} Б)"
        )

    with bin_path.open("rb") as f:
        hdr = f.read(320)

    img_magic = hdr[0]
    if img_magic != ESP_IMAGE_HEADER_MAGIC:
        raise ValueError(
            f"Некорректный magic заголовка образа: 0x{img_magic:02X} (ожидался 0x{ESP_IMAGE_HEADER_MAGIC:02X})"
        )

    app_magic = struct.unpack_from("<I", hdr, 32)[0]
    if app_magic != ESP_APP_DESC_MAGIC_WORD:
        raise ValueError(
            f"Некорректный magic esp_app_desc_t: 0x{app_magic:08X} (ожидался 0x{ESP_APP_DESC_MAGIC_WORD:08X})"
        )

    def _cstr(start: int, end: int) -> str:
        return hdr[start:end].split(b"\x00", 1)[0].decode("utf-8", errors="replace").strip()

    version = _cstr(48, 80)
    project_name = _cstr(80, 112)
    time_str = _cstr(112, 128)
    date = _cstr(128, 144)
    idf_version = _cstr(144, 176)

    if project_name != EXPECTED_PROJECT_NAME:
        raise ValueError(
            f"Несовпадающий project_name: {project_name!r} (ожидался {EXPECTED_PROJECT_NAME!r})"
        )

    h = hashlib.sha256()
    with bin_path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)

    return FirmwareMeta(
        path=bin_path,
        size=size,
        max_slot_size=max_slot_size,
        project_name=project_name,
        version=version,
        date=date,
        time_str=time_str,
        idf_version=idf_version,
        sha256_short=h.hexdigest()[:12],
    )


def fetch_system_info(client: DeviceHttpClient) -> tuple[dict | None, str | None]:
    """Запрашивает GET /api/system_info и возвращает (json_dict, error_message)."""
    resp = client.request("GET", "/api/system_info", timeout=8.0)
    if not resp.ok:
        return None, resp.error
    if resp.status == 401:
        return None, "HTTP 401 Unauthorized (проверьте учётные данные Basic Auth в .env или --user/--pass)"
    if resp.status != 200:
        return None, f"HTTP {resp.status}: {resp.text().strip()}"
    try:
        data = resp.json()
    except Exception as exc:  # noqa: BLE001
        return None, f"Некорректный JSON от /api/system_info: {exc}"
    if not isinstance(data, dict):
        return None, "Неожиданный формат ответа /api/system_info"
    return data, None


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Локальная OTA-прошивка ESP32-S3-CC-Tool через POST /api/ota."
    )
    parser.add_argument("--host", help="URL, IP или mDNS-имя платы (по умолч. из .env или esp32-cc-tool.local)")
    parser.add_argument("--bin", dest="bin_path", help="Путь к .bin файлу (по умолч. build/esp32_s3_cc_tool.bin)")
    parser.add_argument("--user", help="Переопределить логин HTTP Basic Auth")
    parser.add_argument("--pass", dest="password", help="Переопределить пароль HTTP Basic Auth")
    parser.add_argument("--timeout", type=float, default=60.0, help="Таймаут передачи OTA в секундах (по умолч. 60)")
    parser.add_argument(
        "--wait-reboot",
        type=float,
        default=30.0,
        help="Ожидание перезагрузки и проверки смены слота в секундах (0 = не ждать, по умолч. 30)",
    )
    parser.add_argument("--no-wait", action="store_true", help="Алиас для --wait-reboot 0")
    parser.add_argument("--dry-run", action="store_true", help="Проверить .bin и /api/system_info без отправки OTA")
    parser.add_argument("--json", action="store_true", help="Вывести результат в формате JSON")
    parser.add_argument("-v", "--verbose", action="store_true", help="Подробный вывод этапов")
    return parser


def main() -> int:
    args = build_arg_parser().parse_args()
    project_root = find_project_root()
    bin_path = Path(args.bin_path) if args.bin_path else (project_root / "build" / "esp32_s3_cc_tool.bin")
    wait_reboot = 0.0 if args.no_wait else max(0.0, args.wait_reboot)

    log_path = project_root / "build" / "logs" / "flash_ota.log"
    log_lines: list[str] = []

    def log_line(msg: str) -> None:
        log_lines.append(msg)
        if args.verbose and not args.json:
            print(f"  {msg}")

    def flush_log() -> None:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        log_path.write_text("\n".join(log_lines) + "\n", encoding="utf-8")

    # 1. Локальная проверка заголовка .bin
    max_slot = parse_ota_slot_size(project_root)
    try:
        meta = validate_firmware_image(bin_path, max_slot)
    except ValueError as exc:
        if args.json:
            print(json.dumps({"ok": False, "stage": "preflight", "error": str(exc)}, ensure_ascii=False))
        else:
            print(f"[FAIL] Pre-flight проверка образа не пройдена: {exc}", file=sys.stderr)
        return 1

    pct = (meta.size * 100.0 / meta.max_slot_size) if meta.max_slot_size else 0.0
    log_line(
        f"Image OK: {meta.path} | {meta.size} B ({pct:.1f}%) | project={meta.project_name} "
        f"ver={meta.version} idf={meta.idf_version} sha256={meta.sha256_short}"
    )

    # 2. Конфигурация подключения и опрос текущего состояния
    cfg = load_connection_config(args.host, args.user, args.password, project_root)
    client = DeviceHttpClient(cfg, default_timeout=args.timeout)
    log_line(f"Target: {cfg.base_url} (host_src={cfg.host_source}, auth_src={cfg.auth_source})")

    before_info, err = fetch_system_info(client)
    if err or before_info is None:
        log_line(f"Pre-OTA /api/system_info failed: {err}")
        flush_log()
        if args.json:
            print(json.dumps({"ok": False, "stage": "connect", "target": cfg.base_url, "error": err}, ensure_ascii=False))
        else:
            print(f"[FAIL] Нет ответа от {cfg.base_url}/api/system_info: {err}", file=sys.stderr)
            print(f"Лог: {log_path}", file=sys.stderr)
        return 1

    before_part = str(before_info.get("ota_partition", "unknown"))
    before_ver = str(before_info.get("app_version", ""))
    before_ip = str(before_info.get("ip", ""))
    before_mode = str(before_info.get("mode", ""))
    log_line(
        f"Before OTA: slot={before_part}, app_version={before_ver}, ip={before_ip}, mode={before_mode}"
    )

    if args.dry_run:
        flush_log()
        payload = {
            "ok": True,
            "dry_run": True,
            "target": cfg.base_url,
            "before_slot": before_part,
            "before_version": before_ver,
            "image": {
                "path": str(meta.path),
                "size": meta.size,
                "slot_pct": round(pct, 1),
                "version": meta.version,
                "idf": meta.idf_version,
                "sha256": meta.sha256_short,
            },
            "log": str(log_path),
        }
        if args.json:
            print(json.dumps(payload, ensure_ascii=False))
        else:
            print(f"[OK] Dry-run OTA пройден ({cfg.base_url})")
            print(f"Образ: {meta.path.name} ({meta.size:,} B, {pct:.1f}% от ota_0, ver={meta.version}, sha256={meta.sha256_short})")
            print(f"Устройство: slot={before_part}, ver={before_ver}, mode={before_mode}, ip={before_ip}")
            print(f"Лог: {log_path}")
        return 0

    # 3. Потоковая загрузка POST /api/ota
    t0 = time.monotonic()
    resp = client.stream_file("POST", "/api/ota", meta.path, chunk_size=4096, timeout=args.timeout)
    upload_s = time.monotonic() - t0

    if not resp.ok:
        log_line(f"OTA transfer failed: {resp.error}")
        flush_log()
        if args.json:
            print(json.dumps({"ok": False, "stage": "upload", "error": resp.error}, ensure_ascii=False))
        else:
            print(f"[FAIL] Ошибка передачи OTA: {resp.error}", file=sys.stderr)
            print(f"Лог: {log_path}", file=sys.stderr)
        return 1

    body_text = resp.text().strip()
    log_line(f"POST /api/ota -> HTTP {resp.status} ({upload_s:.1f}s): {body_text!r}")

    if resp.status != 200 or "OTA OK" not in body_text:
        flush_log()
        err_msg = f"HTTP {resp.status}: {body_text}"
        if resp.status == 409:
            err_msg += " (плата занята активной задачей Dump/Flash/Verify)"
        if args.json:
            print(json.dumps({"ok": False, "stage": "ota_response", "status": resp.status, "error": err_msg}, ensure_ascii=False))
        else:
            print(f"[FAIL] Плата отклонила OTA: {err_msg}", file=sys.stderr)
            print(f"Лог: {log_path}", file=sys.stderr)
        return 1

    # 4. Ожидание перезагрузки и проверка смены активного OTA-слота
    after_info: dict | None = None
    slot_switched: bool | None = None
    if wait_reboot > 0:
        time.sleep(2.5)
        deadline = time.monotonic() + wait_reboot
        while time.monotonic() < deadline:
            info_try, try_err = fetch_system_info(client)
            if info_try is not None:
                after_info = info_try
                break
            log_line(f"Waiting reboot: {try_err}")
            time.sleep(1.5)

        if after_info is None:
            flush_log()
            err_msg = f"Плата не вышла на связь за {wait_reboot:.0f} с после OTA"
            if args.json:
                print(json.dumps({"ok": False, "stage": "reboot_wait", "error": err_msg, "before_slot": before_part}, ensure_ascii=False))
            else:
                print(f"[FAIL] {err_msg} (было: slot={before_part})", file=sys.stderr)
                print(f"Лог: {log_path}", file=sys.stderr)
            return 1

        after_part = str(after_info.get("ota_partition", "unknown"))
        after_ver = str(after_info.get("app_version", ""))
        slot_switched = (before_part != after_part) or (before_part == "unknown")
        log_line(f"After reboot: slot={after_part}, app_version={after_ver}, switched={slot_switched}")

        if not slot_switched:
            flush_log()
            err_msg = (
                f"Активный слот остался прежним ({after_part}). "
                "Вероятен автоматический OTA rollback из-за сбоя старта новой прошивки!"
            )
            if args.json:
                print(json.dumps({"ok": False, "stage": "rollback_check", "slot": after_part, "error": err_msg}, ensure_ascii=False))
            else:
                print(f"[FAIL] {err_msg}", file=sys.stderr)
                print(f"Лог: {log_path}", file=sys.stderr)
            return 1

    flush_log()

    after_part = str(after_info.get("ota_partition", "")) if after_info else ""
    after_ver = str(after_info.get("app_version", "")) if after_info else ""
    rate_kib = (meta.size / 1024.0 / upload_s) if upload_s > 0 else 0.0

    if args.json:
        print(
            json.dumps(
                {
                    "ok": True,
                    "target": cfg.base_url,
                    "size": meta.size,
                    "upload_s": round(upload_s, 2),
                    "rate_kib_s": round(rate_kib, 1),
                    "before_slot": before_part,
                    "after_slot": after_part or None,
                    "before_version": before_ver,
                    "after_version": after_ver or None,
                    "log": str(log_path),
                },
                ensure_ascii=False,
            )
        )
        return 0

    print(f"[OK] OTA-обновление успешно ({upload_s:.1f}s, {rate_kib:.1f} KiB/s)")
    print(f"Образ: {meta.path.name} ({meta.size:,} B, ver={meta.version}, sha256={meta.sha256_short})")
    if after_info is not None:
        print(f"Слот: {before_part} -> {after_part} | Версия: {before_ver} -> {after_ver}")
    else:
        print(f"Слот до OTA: {before_part} (ожидание перезагрузки отключено)")
    print(f"Лог: {log_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
