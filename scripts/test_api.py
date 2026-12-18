#!/usr/bin/env python3
"""Автоматическое тестирование HTTP API и отладчика ESP32-S3-CC-Tool."""

from __future__ import annotations

import argparse
import ipaddress
import json
from pathlib import Path
import sys
import time

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR / "_lib"))

from device_client import (  # noqa: E402
    DeviceHttpClient,
    TestRunner,
    check,
    find_project_root,
    load_connection_config,
)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Тестирование HTTP API платы ESP32-S3-CC-Tool (без деструктивных операций)."
    )
    parser.add_argument("--host", help="URL, IP или mDNS-имя платы (по умолч. из .env или esp32-cc-tool.local)")
    parser.add_argument("--user", help="Переопределить логин HTTP Basic Auth")
    parser.add_argument("--pass", dest="password", help="Переопределить пароль HTTP Basic Auth")
    parser.add_argument("--timeout", type=float, default=10.0, help="Таймаут HTTP-запроса в секундах (по умолч. 10)")
    parser.add_argument("--readonly", action="store_true", help="Пропустить тесты записи в буфер прошивки PSRAM (POST /upload)")
    parser.add_argument("--with-target", action="store_true", help="Включить неразрушающие тесты CC Debug / Debug API с подключённым CC2530/CC2531")
    parser.add_argument("--with-dump", action="store_true", help="Включить --with-target + полный цикл start_dump и download/dump.bin")
    parser.add_argument("--filter", help="Фильтр тестов по подстроке в группе или имени")
    parser.add_argument("--json", action="store_true", help="Вывести результат в формате JSON")
    parser.add_argument("-v", "--verbose", action="store_true", help="Подробный вывод каждого теста")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    project_root = find_project_root()
    cfg = load_connection_config(args.host, args.user, args.password, project_root)
    client = DeviceHttpClient(cfg, default_timeout=args.timeout)
    log_path = project_root / "build" / "logs" / "test_api.log"
    runner = TestRunner(
        suite_name="HTTP API",
        target_url=cfg.base_url,
        log_path=log_path,
        verbose=args.verbose,
        filter_substr=args.filter,
    )

    with_target = args.with_target or args.with_dump

    # Предварительное получение /api/system_info (с текущими кредами)
    sys_info: dict = {}
    auth_enabled = False
    connected = False

    def test_system_info() -> str:
        nonlocal sys_info, auth_enabled, connected
        resp = client.request("GET", "/api/system_info")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status} ({resp.text()[:120]})")
        data = resp.json()
        required = {
            "ip",
            "mode",
            "default_ssid",
            "auth_user",
            "auth_enabled",
            "fw_size",
            "fw_format",
            "dump_size",
            "app_version",
            "ota_partition",
        }
        missing = required - set(data.keys())
        check(not missing, f"missing keys: {sorted(missing)}")
        check(data["mode"] in ("STA", "AP"), f"unexpected mode: {data['mode']!r}")
        check(data["ota_partition"] in ("ota_0", "ota_1", "unknown"), f"unexpected ota_partition: {data['ota_partition']!r}")
        sys_info = data
        auth_enabled = bool(data["auth_enabled"])
        connected = True
        return f"mode={data['mode']} ip={data['ip']} slot={data['ota_partition']} ver={data['app_version']}"

    runner.run("system", "system_info", test_system_info)

    if not connected:
        return runner.print_report(as_json=args.json, header_info="connection failed")

    # --- Группа auth ---
    if auth_enabled:
        def test_no_auth_401() -> str:
            resp = client.request("GET", "/api/system_info", auth=False)
            check(resp.ok, resp.error or "network error")
            check(resp.status == 401, f"expected 401 without auth, got {resp.status}")
            www_auth = resp.headers.get("www-authenticate", "")
            check("Basic" in www_auth, f"missing Basic WWW-Authenticate: {www_auth!r}")
            return "401 + WWW-Authenticate: Basic"

        def test_bad_auth_401() -> str:
            resp = client.request("GET", "/api/system_info", auth_override=("__invalid_user__", "__invalid_pass__"))
            check(resp.ok, resp.error or "network error")
            check(resp.status == 401, f"expected 401 with bad password, got {resp.status}")
            return "401 rejected"

        runner.run("auth", "reject_missing_auth", test_no_auth_401)
        runner.run("auth", "reject_wrong_auth", test_bad_auth_401)
    else:
        runner.skip("auth", "reject_missing_auth", "Basic Auth отключён на устройстве (auth_enabled=false)")
        runner.skip("auth", "reject_wrong_auth", "Basic Auth отключён на устройстве (auth_enabled=false)")

    # --- Группа static ---
    def test_index_html() -> str:
        resp = client.request("GET", "/")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status}")
        ctype = resp.headers.get("content-type", "")
        check("text/html" in ctype, f"unexpected content-type: {ctype!r}")
        check(len(resp.body) > 500, f"index.html too short ({len(resp.body)} B)")
        return f"{len(resp.body)} B"

    def test_script_js() -> str:
        resp = client.request("GET", "/script.js")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status}")
        ctype = resp.headers.get("content-type", "")
        check("javascript" in ctype, f"unexpected content-type: {ctype!r}")
        check(len(resp.body) > 500, f"script.js too short ({len(resp.body)} B)")
        return f"{len(resp.body)} B"

    def test_ihex_parser_js() -> str:
        resp = client.request("GET", "/ihex_parser.js")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status}")
        ctype = resp.headers.get("content-type", "")
        check("javascript" in ctype, f"unexpected content-type: {ctype!r}")
        check(len(resp.body) > 100, f"ihex_parser.js too short ({len(resp.body)} B)")
        return f"{len(resp.body)} B"

    def test_api_lang() -> str:
        resp = client.request("GET", "/api/lang")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status}")
        data = resp.json()
        check(isinstance(data, dict) and "ru" in data and "en" in data, "missing ru/en keys in lang.json")
        return f"langs={','.join(sorted(data.keys()))}"

    runner.run("static", "index_html", test_index_html)
    runner.run("static", "script_js", test_script_js)
    runner.run("static", "ihex_parser_js", test_ihex_parser_js)
    runner.run("static", "api_lang", test_api_lang)

    # --- Группа system ---
    def test_system_ip() -> str:
        resp = client.request("GET", "/api/system_ip")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status}")
        ip_txt = resp.text().strip()
        ipaddress.IPv4Address(ip_txt)
        return ip_txt

    def test_api_pins() -> str:
        resp = client.request("GET", "/api/pins")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status}")
        data = resp.json()
        for k in ("clk", "data", "rst"):
            check(k in data and isinstance(data[k], int), f"missing int {k}")
        return f"clk={data['clk']} data={data['data']} rst={data['rst']}"

    def test_api_status() -> str:
        resp = client.request("GET", "/api/status")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status}")
        data = resp.json()
        check("msg" in data and "pct" in data, f"unexpected status keys: {data}")
        return f"msg={data['msg']!r} pct={data['pct']}"

    runner.run("system", "system_ip", test_system_ip)
    runner.run("system", "pins", test_api_pins)
    runner.run("system", "status", test_api_status)

    # --- Группа validation (негативные проверки без побочных эффектов) ---
    def test_save_pins_unsafe_gpio() -> str:
        resp = client.request(
            "POST",
            "/api/save_pins",
            body="clk=45&data=5&rst=6",
            headers={"Content-Type": "application/x-www-form-urlencoded"},
        )
        check(resp.ok, resp.error or "network error")
        check(resp.status == 400, f"expected 400 for GPIO45, got {resp.status}")
        return "400 rejected GPIO45"

    def test_save_pins_duplicate() -> str:
        resp = client.request(
            "POST",
            "/api/save_pins",
            body="clk=4&data=4&rst=6",
            headers={"Content-Type": "application/x-www-form-urlencoded"},
        )
        check(resp.ok, resp.error or "network error")
        check(resp.status == 400, f"expected 400 for duplicate pins, got {resp.status}")
        return "400 rejected duplicate"

    def test_save_wifi_missing_pass() -> str:
        resp = client.request(
            "POST",
            "/api/save_wifi",
            body="ssid=TestOnly",
            headers={"Content-Type": "application/x-www-form-urlencoded"},
        )
        check(resp.ok, resp.error or "network error")
        check(resp.status == 400, f"expected 400 when pass is missing, got {resp.status}")
        return "400 rejected missing pass"

    def test_save_auth_colon() -> str:
        resp = client.request(
            "POST",
            "/api/save_auth",
            body="user=bad%3Auser&pass=secret",
            headers={"Content-Type": "application/x-www-form-urlencoded"},
        )
        check(resp.ok, resp.error or "network error")
        check(resp.status == 400, f"expected 400 for ':' in username, got {resp.status}")
        return "400 rejected ':'"

    def test_ota_invalid_payload() -> str:
        resp = client.request("POST", "/api/ota", body=b"INVALID")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 400, f"expected 400 for invalid OTA image, got {resp.status}")
        return "400 rejected invalid OTA"

    def test_debug_read_missing_addr() -> str:
        resp = client.request("GET", "/api/debug/read")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 400, f"expected 400, got {resp.status}")
        return "400 rejected"

    def test_debug_sfr_out_of_range() -> str:
        resp = client.request("GET", "/api/debug/sfr_read?addr=1FF")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 400, f"expected 400 for SFR 0x1FF, got {resp.status}")
        return "400 rejected SFR > 0xFF"

    def test_debug_bp_missing_addr() -> str:
        resp = client.request("GET", "/api/debug/bp")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 400, f"expected 400, got {resp.status}")
        return "400 rejected"

    def test_mcp_get_405() -> str:
        resp = client.request("GET", "/mcp")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 405, f"expected 405 for GET /mcp, got {resp.status}")
        allow = resp.headers.get("allow", "")
        check("POST" in allow, f"expected Allow: POST, got {allow!r}")
        return "405 Allow: POST"

    def test_mcp_delete_405() -> str:
        resp = client.request("DELETE", "/mcp")
        check(resp.ok, resp.error or "network error")
        check(resp.status == 405, f"expected 405 for DELETE /mcp, got {resp.status}")
        return "405 Allow: POST"

    runner.run("validation", "save_pins_unsafe_gpio45", test_save_pins_unsafe_gpio)
    runner.run("validation", "save_pins_duplicate", test_save_pins_duplicate)
    runner.run("validation", "save_wifi_missing_pass", test_save_wifi_missing_pass)
    runner.run("validation", "save_auth_colon_in_user", test_save_auth_colon)
    runner.run("validation", "ota_reject_invalid_header", test_ota_invalid_payload)
    runner.run("validation", "debug_read_missing_addr", test_debug_read_missing_addr)
    runner.run("validation", "debug_sfr_out_of_range", test_debug_sfr_out_of_range)
    runner.run("validation", "debug_bp_missing_addr", test_debug_bp_missing_addr)
    runner.run("validation", "mcp_get_405", test_mcp_get_405)
    runner.run("validation", "mcp_delete_405", test_mcp_delete_405)

    # --- Группа psram_io ---
    if args.readonly:
        runner.skip("psram_io", "upload_tests", "Пропущено из-за --readonly")
    else:
        def test_upload_empty_400() -> str:
            resp = client.request("POST", "/upload", body=b"")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 400, f"expected 400 for empty upload, got {resp.status}")
            return "400 rejected"

        def test_upload_bad_format_400() -> str:
            resp = client.request("POST", "/upload?format=invalid", body=b"1234")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 400, f"expected 400 for bad format, got {resp.status}")
            return "400 rejected"

        def test_upload_bin_16b() -> str:
            payload = bytes(range(16))
            resp = client.request("POST", "/upload?format=bin", body=payload)
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200, f"expected 200, got {resp.status} ({resp.text()})")
            check("Upload OK" in resp.text(), f"unexpected body: {resp.text()!r}")
            info = client.request("GET", "/api/system_info").json()
            check(info.get("fw_size") == 16 and info.get("fw_format") == "bin", f"unexpected info: {info}")
            return "16 B bin in PSRAM"

        def test_upload_hex_valid() -> str:
            hex_data = b":0400000001020304F2\r\n:00000001FF\r\n"
            resp = client.request("POST", "/upload?format=hex", body=hex_data)
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200, f"expected 200, got {resp.status} ({resp.text()})")
            info = client.request("GET", "/api/system_info").json()
            check(info.get("fw_size") == 4 and info.get("fw_format") == "hex", f"unexpected info: {info}")
            return "4 B hex in PSRAM"

        def test_upload_hex_bad_crc() -> str:
            bad_hex = b":0400000001020304FF\r\n:00000001FF\r\n"
            resp = client.request("POST", "/upload?format=hex", body=bad_hex)
            check(resp.ok, resp.error or "network error")
            check(resp.status == 400, f"expected 400 for bad HEX checksum, got {resp.status}")
            return "400 rejected bad CRC"

        runner.run("psram_io", "upload_empty_400", test_upload_empty_400)
        runner.run("psram_io", "upload_bad_format_400", test_upload_bad_format_400)
        runner.run("psram_io", "upload_bin_16b", test_upload_bin_16b)
        runner.run("psram_io", "upload_hex_valid", test_upload_hex_valid)
        runner.run("psram_io", "upload_hex_bad_crc", test_upload_hex_bad_crc)

    def test_download_dump_current() -> str:
        info = client.request("GET", "/api/system_info").json()
        dump_sz = int(info.get("dump_size", 0))
        resp = client.request("GET", "/download/dump.bin")
        check(resp.ok, resp.error or "network error")
        if dump_sz == 0:
            check(resp.status == 404, f"expected 404 when dump_size=0, got {resp.status}")
            return "404 (dump_size=0)"
        check(resp.status == 200, f"expected 200 when dump_size={dump_sz}, got {resp.status}")
        check(len(resp.body) == dump_sz, f"expected {dump_sz} B, got {len(resp.body)} B")
        return f"200 ({dump_sz} B)"

    runner.run("psram_io", "download_dump", test_download_dump_current)

    # --- Группа target_debug (только при --with-target / --with-dump) ---
    if not with_target:
        runner.skip("target_debug", "cc_debug_and_8051", "Требуется --with-target (подключённый CC2530/CC2531)")
    else:
        def test_cc_init() -> str:
            resp = client.request("GET", "/api/init")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200 and "Init OK" in resp.text(), f"got {resp.status}: {resp.text()!r}")
            return "Init OK"

        def test_cc_info() -> str:
            resp = client.request("GET", "/api/info")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200, f"got {resp.status}: {resp.text()!r}")
            data = resp.json()
            check("model" in data and "mac" in data and "locked" in data, f"unexpected info: {data}")
            return f"{data['model']} rev={data['rev']} locked={data['locked']}"

        def test_debug_status() -> str:
            resp = client.request("GET", "/api/debug/status")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200, f"got {resp.status}")
            data = resp.json()
            check("halted" in data and "raw" in data, f"unexpected: {data}")
            return f"halted={data['halted']} raw={data['raw']}"

        def test_debug_halt() -> str:
            resp = client.request("GET", "/api/debug/halt")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200 and "HALTED" in resp.text(), f"got {resp.status}: {resp.text()!r}")
            return "HALTED"

        def test_debug_registers() -> str:
            resp = client.request("GET", "/api/debug/registers")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200, f"got {resp.status}")
            data = resp.json()
            for k in ("PC", "ACC", "PSW", "SP", "DPTR", "R"):
                check(k in data, f"missing register {k}")
            check(isinstance(data["R"], list) and len(data["R"]) == 8, "R must have 8 items")
            return f"PC={data['PC']} DPTR={data['DPTR']}"

        def test_debug_xdata_read() -> str:
            resp = client.request("GET", "/api/debug/read?addr=0x780C")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200, f"got {resp.status}")
            data = resp.json()
            check("val" in data, f"missing val: {data}")
            return f"0x780C={data['val']}"

        def test_debug_mem() -> str:
            resp = client.request("GET", "/api/debug/mem?addr=0x780C&len=8")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200, f"got {resp.status}")
            hex_s = resp.text().strip()
            check(len(hex_s) == 16, f"expected 16 hex chars, got {len(hex_s)}: {hex_s!r}")
            return hex_s

        def test_debug_sfr_read() -> str:
            resp = client.request("GET", "/api/debug/sfr_read?addr=0xE0")
            check(resp.ok, resp.error or "network error")
            check(resp.status == 200, f"got {resp.status}")
            data = resp.json()
            check("val" in data, f"missing val: {data}")
            return f"ACC(0xE0)={data['val']}"

        def test_debug_bp_set_and_clear() -> str:
            r1 = client.request("GET", "/api/debug/bp?addr=0x0010")
            check(r1.ok and r1.status == 200 and "BP SET" in r1.text(), f"bp set failed: {r1.status} {r1.text()!r}")
            r2 = client.request("GET", "/api/debug/bp?addr=off")
            check(r2.ok and r2.status == 200 and "BP DISABLED" in r2.text(), f"bp clear failed: {r2.status} {r2.text()!r}")
            return "BP SET -> BP DISABLED"

        runner.run("target_debug", "init", test_cc_init)
        runner.run("target_debug", "info", test_cc_info)
        runner.run("target_debug", "debug_status", test_debug_status)
        runner.run("target_debug", "debug_halt", test_debug_halt)
        runner.run("target_debug", "debug_registers", test_debug_registers)
        runner.run("target_debug", "debug_read_0x780C", test_debug_xdata_read)
        runner.run("target_debug", "debug_mem_8b", test_debug_mem)
        runner.run("target_debug", "debug_sfr_read_0xE0", test_debug_sfr_read)
        runner.run("target_debug", "debug_bp_set_clear", test_debug_bp_set_and_clear)

        if args.with_dump:
            def test_full_dump_and_download() -> str:
                r_start = client.request("GET", "/api/start_dump")
                check(r_start.ok and r_start.status == 200 and "Dump Start" in r_start.text(), f"start_dump failed: {r_start.text()!r}")
                deadline = time.monotonic() + 90.0
                last_msg = ""
                while time.monotonic() < deadline:
                    st = client.request("GET", "/api/status").json()
                    last_msg = str(st.get("msg", ""))
                    if "DUMP_READY" in last_msg:
                        break
                    if any(k in last_msg.upper() for k in ("ERROR", "FAIL", "ABORT", "TIMEOUT")):
                        check(False, f"dump error status: {st}")
                    time.sleep(1.0)
                else:
                    check(False, f"dump timeout, last status: {last_msg!r}")

                r_dl = client.request("GET", "/download/dump.bin", timeout=30.0)
                check(r_dl.ok and r_dl.status == 200, f"download failed: {r_dl.status}")
                check(len(r_dl.body) > 0, "empty dump.bin")
                return f"DUMP_READY ({len(r_dl.body)} B)"

            runner.run("target_debug", "full_dump_and_download", test_full_dump_and_download)

    header = f"mode={sys_info.get('mode')} slot={sys_info.get('ota_partition')} auth={auth_enabled}"
    return runner.print_report(as_json=args.json, header_info=header)


if __name__ == "__main__":
    sys.exit(main())
