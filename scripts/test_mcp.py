#!/usr/bin/env python3
"""Автоматическое тестирование и компактный CLI-клиент встроенного MCP-сервера (POST /mcp)."""

from __future__ import annotations

import argparse
import base64
import json
from pathlib import Path
import sys
import time
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR / "_lib"))

from device_client import (  # noqa: E402
    DeviceHttpClient,
    HttpResponse,
    TestRunner,
    check,
    find_project_root,
    load_connection_config,
)

EXPECTED_TOOLS = {
    "system_info",
    "get_pins",
    "set_pins",
    "set_wifi",
    "set_web_auth",
    "cc_init",
    "cc_info",
    "cc_status",
    "cc_start_dump",
    "cc_start_flash",
    "cc_start_verify",
    "cc_erase_chip",
    "cc_lock_chip",
    "firmware_upload_chunk",
    "dump_read_chunk",
    "debug_control",
    "debug_registers",
    "debug_memory",
}

DESTRUCTIVE_TOOLS = {
    "set_pins",
    "set_wifi",
    "set_web_auth",
    "cc_start_flash",
    "cc_erase_chip",
    "cc_lock_chip",
}


def mcp_raw(
    client: DeviceHttpClient,
    payload: bytes | str,
    auth: bool = True,
    timeout: float | None = None,
) -> HttpResponse:
    return client.request(
        "POST",
        "/mcp",
        body=payload,
        headers={"Content-Type": "application/json"},
        auth=auth,
        timeout=timeout,
    )


def mcp_rpc(
    client: DeviceHttpClient,
    method: str,
    params: dict[str, Any] | None = None,
    req_id: int | str | None = 1,
    timeout: float | None = None,
) -> tuple[HttpResponse, dict[str, Any] | None]:
    obj: dict[str, Any] = {"jsonrpc": "2.0", "method": method}
    if req_id is not None:
        obj["id"] = req_id
    if params is not None:
        obj["params"] = params
    resp = mcp_raw(client, json.dumps(obj, ensure_ascii=False), timeout=timeout)
    if not resp.ok or not resp.body:
        return resp, None
    try:
        return resp, resp.json()
    except Exception:  # noqa: BLE001
        return resp, None


def extract_tool_text(rpc_resp: dict[str, Any]) -> tuple[bool, str]:
    """Извлекает (isError, text) из результата tools/call."""
    res = rpc_resp.get("result") or {}
    is_err = bool(res.get("isError", False))
    content = res.get("content") or []
    txt = ""
    if content and isinstance(content[0], dict):
        txt = str(content[0].get("text", ""))
    return is_err, txt


def cmd_list_tools(client: DeviceHttpClient, as_json: bool) -> int:
    resp, data = mcp_rpc(client, "tools/list", req_id=1)
    if not resp.ok:
        print(f"[FAIL] {resp.error}", file=sys.stderr)
        return 1
    if resp.status != 200 or not data or "result" not in data:
        print(f"[FAIL] HTTP {resp.status}: {resp.text()[:200]}", file=sys.stderr)
        return 1

    tools = data["result"].get("tools", [])
    if as_json:
        print(json.dumps(tools, ensure_ascii=False, indent=2))
        return 0

    print(f"MCP tools ({len(tools)}) @ {client.config.base_url}/mcp:")
    for t in tools:
        name = t.get("name", "?")
        ann = t.get("annotations") or {}
        schema = t.get("inputSchema") or {}
        props = list((schema.get("properties") or {}).keys())
        req = set(schema.get("required") or [])
        flags = []
        if ann.get("destructiveHint"):
            flags.append("destructive")
        if ann.get("readOnlyHint"):
            flags.append("ro")
        params_fmt = ", ".join(f"{p}*" if p in req else p for p in props) or "-"
        flag_str = f" [{' '.join(flags)}]" if flags else ""
        print(f"  - {name}{flag_str}: {params_fmt}")
    return 0


def cmd_call_tool(client: DeviceHttpClient, tool_name: str, args_raw: str | None, as_json: bool) -> int:
    parsed_args: dict[str, Any] = {}
    if args_raw:
        try:
            loaded = json.loads(args_raw)
        except json.JSONDecodeError as exc:
            print(f"[FAIL] Некорректный JSON в --args: {exc}", file=sys.stderr)
            return 2
        if not isinstance(loaded, dict):
            print("[FAIL] --args должен быть JSON-объектом {...}", file=sys.stderr)
            return 2
        parsed_args = loaded

    resp, data = mcp_rpc(
        client,
        "tools/call",
        params={"name": tool_name, "arguments": parsed_args},
        req_id=1,
    )
    if not resp.ok:
        print(f"[FAIL] {resp.error}", file=sys.stderr)
        return 1
    if resp.status != 200 or not data:
        print(f"[FAIL] HTTP {resp.status}: {resp.text()[:250]}", file=sys.stderr)
        return 1

    if as_json:
        print(json.dumps(data, ensure_ascii=False, indent=2))
        if "error" in data:
            return 1
        is_err, _ = extract_tool_text(data)
        return 1 if is_err else 0

    if "error" in data:
        err = data["error"]
        print(f"[FAIL] JSON-RPC error {err.get('code')}: {err.get('message')}", file=sys.stderr)
        return 1

    is_err, txt = extract_tool_text(data)
    tag = "FAIL" if is_err else "OK"
    print(f"[{tag}] {tool_name}: {txt}")
    return 1 if is_err else 0


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Тестирование и CLI-вызов встроенного MCP-сервера ESP32-S3-CC-Tool (POST /mcp)."
    )
    parser.add_argument("--host", help="URL, IP или mDNS-имя платы (по умолч. из .env или esp32-cc-tool.local)")
    parser.add_argument("--user", help="Переопределить логин HTTP Basic Auth")
    parser.add_argument("--pass", dest="password", help="Переопределить пароль HTTP Basic Auth")
    parser.add_argument("--timeout", type=float, default=10.0, help="Таймаут запроса в секундах (по умолч. 10)")
    parser.add_argument("--list-tools", action="store_true", help="Вывести компактную таблицу инструментов MCP и выйти")
    parser.add_argument("--call", metavar="TOOL", help="Вызвать один инструмент MCP и выйти")
    parser.add_argument("--args", metavar="JSON", help="JSON-аргументы для --call (по умолч. '{}')")
    parser.add_argument("--readonly", action="store_true", help="Пропустить тесты записи в буфер PSRAM (firmware_upload_chunk)")
    parser.add_argument("--with-target", action="store_true", help="Включить неразрушающие MCP-тесты с подключённым CC2530/CC2531")
    parser.add_argument("--with-dump", action="store_true", help="Включить --with-target + полный цикл cc_start_dump и dump_read_chunk")
    parser.add_argument("--filter", help="Фильтр тестов по подстроке в группе или имени")
    parser.add_argument("--json", action="store_true", help="Вывести результат в формате JSON")
    parser.add_argument("-v", "--verbose", action="store_true", help="Подробный вывод каждого теста")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    project_root = find_project_root()
    cfg = load_connection_config(args.host, args.user, args.password, project_root)
    client = DeviceHttpClient(cfg, default_timeout=args.timeout)

    if args.list_tools:
        return cmd_list_tools(client, args.json)
    if args.call:
        return cmd_call_tool(client, args.call, args.args, args.json)

    log_path = project_root / "build" / "logs" / "test_mcp.log"
    runner = TestRunner(
        suite_name="MCP Server",
        target_url=f"{cfg.base_url}/mcp",
        log_path=log_path,
        verbose=args.verbose,
        filter_substr=args.filter,
    )

    with_target = args.with_target or args.with_dump

    # Начальное подключение через initialize
    server_ver = ""
    connected = False

    def test_initialize() -> str:
        nonlocal server_ver, connected
        resp, data = mcp_rpc(
            client,
            "initialize",
            params={"protocolVersion": "2025-03-26"},
            req_id=1,
        )
        check(resp.ok, resp.error or "network error")
        check(resp.status == 200, f"expected 200, got {resp.status} ({resp.text()[:120]})")
        check(data is not None and "result" in data, f"unexpected JSON-RPC response: {resp.text()[:160]}")
        res = data["result"]
        check(res.get("protocolVersion") == "2025-03-26", f"protocolVersion={res.get('protocolVersion')}")
        srv = res.get("serverInfo") or {}
        check(srv.get("name") == "esp32-s3-cc-tool", f"serverInfo={srv}")
        server_ver = str(srv.get("version", ""))
        connected = True
        return f"proto=2025-03-26 ver={server_ver}"

    runner.run("lifecycle", "initialize_2025_03_26", test_initialize)

    if not connected:
        return runner.print_report(as_json=args.json, header_info="connection failed")

    # Проверяем auth_enabled через system_info
    sys_info_data: dict[str, Any] = {}
    _, sys_rpc = mcp_rpc(client, "tools/call", params={"name": "system_info", "arguments": {}}, req_id=2)
    if sys_rpc and "result" in sys_rpc:
        _, txt = extract_tool_text(sys_rpc)
        try:
            sys_info_data = json.loads(txt)
        except Exception:  # noqa: BLE001
            pass
    auth_enabled = bool(sys_info_data.get("auth_enabled", False))

    # --- Группа transport_auth ---
    def test_get_405() -> str:
        resp = client.request("GET", "/mcp")
        check(resp.ok and resp.status == 405, f"expected 405, got {resp.status}")
        check("POST" in resp.headers.get("allow", ""), "missing Allow: POST")
        return "405 Allow: POST"

    def test_delete_405() -> str:
        resp = client.request("DELETE", "/mcp")
        check(resp.ok and resp.status == 405, f"expected 405, got {resp.status}")
        return "405 Allow: POST"

    runner.run("transport_auth", "get_405", test_get_405)
    runner.run("transport_auth", "delete_405", test_delete_405)

    if auth_enabled:
        def test_post_unauth_401() -> str:
            resp = mcp_raw(client, '{"jsonrpc":"2.0","id":1,"method":"ping"}', auth=False)
            check(resp.ok and resp.status == 401, f"expected 401, got {resp.status}")
            return "401 Unauthorized"

        runner.run("transport_auth", "post_unauth_401", test_post_unauth_401)
    else:
        runner.skip("transport_auth", "post_unauth_401", "Basic Auth отключён на устройстве (auth_enabled=false)")

    # --- Группа lifecycle ---
    def test_initialize_2024() -> str:
        resp, data = mcp_rpc(client, "initialize", params={"protocolVersion": "2024-11-05"}, req_id=3)
        check(resp.ok and resp.status == 200 and data is not None, "initialize failed")
        check(data["result"].get("protocolVersion") == "2024-11-05", f"got {data['result'].get('protocolVersion')}")
        return "proto=2024-11-05"

    def test_notification_202() -> str:
        resp, _ = mcp_rpc(client, "notifications/initialized", params={}, req_id=None)
        check(resp.ok and resp.status == 202, f"expected 202, got {resp.status}")
        return "202 Accepted"

    def test_ping() -> str:
        resp, data = mcp_rpc(client, "ping", req_id=4)
        check(resp.ok and resp.status == 200 and data is not None, "ping failed")
        check(data.get("result") == {}, f"unexpected ping result: {data}")
        return "result={}"

    runner.run("lifecycle", "initialize_2024_11_05", test_initialize_2024)
    runner.run("lifecycle", "notification_202", test_notification_202)
    runner.run("lifecycle", "ping", test_ping)

    # --- Группа tools_catalog ---
    def test_tools_list() -> str:
        resp, data = mcp_rpc(client, "tools/list", req_id=5)
        check(resp.ok and resp.status == 200 and data is not None, "tools/list failed")
        tools = data.get("result", {}).get("tools")
        check(isinstance(tools, list), "tools must be list")
        names = {t.get("name") for t in tools if isinstance(t, dict)}
        check(len(tools) == 18 and names == EXPECTED_TOOLS, f"mismatch tools: {sorted(names ^ EXPECTED_TOOLS)}")

        for t in tools:
            name = t["name"]
            check(bool(t.get("description")), f"{name}: empty description")
            schema = t.get("inputSchema")
            check(isinstance(schema, dict) and schema.get("type") == "object", f"{name}: bad inputSchema")
            ann = t.get("annotations") or {}
            if name in DESTRUCTIVE_TOOLS:
                check(ann.get("destructiveHint") is True, f"{name}: expected destructiveHint=true")
                req_fields = schema.get("required") or []
                check("confirm" in req_fields, f"{name}: 'confirm' must be required")
        return "18 tools + schemas + destructiveHints OK"

    runner.run("tools_catalog", "tools_list_18", test_tools_list)

    # --- Группа jsonrpc_errors ---
    def test_empty_body() -> str:
        resp = mcp_raw(client, b"")
        check(resp.ok and resp.status == 200, f"got status {resp.status}")
        err = resp.json().get("error") or {}
        check(err.get("code") == -32600, f"expected -32600, got {err}")
        return "-32600"

    def test_parse_error() -> str:
        resp = mcp_raw(client, b"{broken")
        check(resp.ok and resp.status == 200, f"got status {resp.status}")
        err = resp.json().get("error") or {}
        check(err.get("code") == -32700, f"expected -32700, got {err}")
        return "-32700"

    def test_array_request() -> str:
        resp = mcp_raw(client, b"[]")
        check(resp.ok and resp.status == 200, f"got status {resp.status}")
        err = resp.json().get("error") or {}
        check(err.get("code") == -32600, f"expected -32600, got {err}")
        return "-32600"

    def test_bad_jsonrpc_version() -> str:
        resp = mcp_raw(client, json.dumps({"jsonrpc": "1.0", "id": 1, "method": "ping"}))
        check(resp.ok and resp.status == 200, f"got status {resp.status}")
        err = resp.json().get("error") or {}
        check(err.get("code") == -32600, f"expected -32600, got {err}")
        return "-32600"

    def test_method_not_found() -> str:
        resp, data = mcp_rpc(client, "nonexistent/method", req_id=6)
        check(resp.ok and resp.status == 200 and data is not None, "request failed")
        err = data.get("error") or {}
        check(err.get("code") == -32601, f"expected -32601, got {err}")
        return "-32601"

    def test_tools_call_missing_name() -> str:
        resp, data = mcp_rpc(client, "tools/call", params={"arguments": {}}, req_id=7)
        check(resp.ok and resp.status == 200 and data is not None, "request failed")
        err = data.get("error") or {}
        check(err.get("code") == -32602, f"expected -32602, got {err}")
        return "-32602"

    def test_unknown_tool() -> str:
        resp, data = mcp_rpc(client, "tools/call", params={"name": "no_such_tool", "arguments": {}}, req_id=8)
        check(resp.ok and resp.status == 200 and data is not None, "request failed")
        err = data.get("error") or {}
        check(err.get("code") == -32601, f"expected -32601, got {err}")
        return "-32601"

    runner.run("jsonrpc_errors", "empty_body", test_empty_body)
    runner.run("jsonrpc_errors", "invalid_json", test_parse_error)
    runner.run("jsonrpc_errors", "array_not_object", test_array_request)
    runner.run("jsonrpc_errors", "bad_jsonrpc_version", test_bad_jsonrpc_version)
    runner.run("jsonrpc_errors", "unknown_method", test_method_not_found)
    runner.run("jsonrpc_errors", "missing_tool_name", test_tools_call_missing_name)
    runner.run("jsonrpc_errors", "unknown_tool", test_unknown_tool)

    # --- Группа readonly_tools ---
    def test_tool_system_info() -> str:
        resp, data = mcp_rpc(client, "tools/call", params={"name": "system_info", "arguments": {}}, req_id=10)
        check(resp.ok and data is not None and "result" in data, "system_info failed")
        is_err, txt = extract_tool_text(data)
        check(not is_err, f"isError=true: {txt}")
        info = json.loads(txt)
        for k in ("ip", "mode", "ota_partition", "app_version", "fw_size", "dump_size"):
            check(k in info, f"missing {k}")
        return f"mode={info['mode']} slot={info['ota_partition']}"

    def test_tool_get_pins() -> str:
        resp, data = mcp_rpc(client, "tools/call", params={"name": "get_pins", "arguments": {}}, req_id=11)
        check(resp.ok and data is not None and "result" in data, "get_pins failed")
        is_err, txt = extract_tool_text(data)
        check(not is_err, f"isError=true: {txt}")
        pins = json.loads(txt)
        check(all(k in pins for k in ("clk", "data", "rst")), f"missing pin keys: {pins}")
        return f"clk={pins['clk']} data={pins['data']} rst={pins['rst']}"

    def test_tool_cc_status() -> str:
        resp, data = mcp_rpc(client, "tools/call", params={"name": "cc_status", "arguments": {}}, req_id=12)
        check(resp.ok and data is not None and "result" in data, "cc_status failed")
        is_err, txt = extract_tool_text(data)
        check(not is_err, f"isError=true: {txt}")
        st = json.loads(txt)
        check("msg" in st and "pct" in st and "busy" in st, f"unexpected cc_status: {st}")
        return f"busy={st['busy']} msg={st['msg']!r}"

    runner.run("readonly_tools", "system_info", test_tool_system_info)
    runner.run("readonly_tools", "get_pins", test_tool_get_pins)
    runner.run("readonly_tools", "cc_status", test_tool_cc_status)

    # --- Группа safety_guards (confirm=true и валидация до NVS) ---
    destructive_cases: list[tuple[str, dict[str, Any]]] = [
        ("set_pins", {"clk": 4, "data": 5, "rst": 6, "confirm": False}),
        ("set_wifi", {"ssid": "Dummy", "pass": "DummyPass", "confirm": False}),
        ("set_web_auth", {"user": "Dummy", "pass": "DummyPass", "confirm": False}),
        ("cc_start_flash", {"preserve_mac": True, "confirm": False}),
        ("cc_erase_chip", {"confirm": False}),
        ("cc_lock_chip", {"confirm": False}),
    ]
    for idx, (t_name, t_args) in enumerate(destructive_cases, start=20):
        def _make_guard_test(tool_name: str = t_name, tool_args: dict[str, Any] = t_args, rid: int = idx):
            def _run() -> str:
                resp, data = mcp_rpc(client, "tools/call", params={"name": tool_name, "arguments": tool_args}, req_id=rid)
                check(resp.ok and data is not None and "result" in data, f"{tool_name} call failed")
                is_err, txt = extract_tool_text(data)
                check(is_err and "Confirmation required" in txt, f"expected Confirmation required, got isError={is_err} {txt!r}")
                return "blocked without confirm=true"
            return _run
        runner.run("safety_guards", f"require_confirm_{t_name}", _make_guard_test())

    def test_set_pins_unsafe_with_confirm() -> str:
        resp, data = mcp_rpc(
            client,
            "tools/call",
            params={"name": "set_pins", "arguments": {"clk": 45, "data": 5, "rst": 6, "confirm": True}},
            req_id=30,
        )
        check(resp.ok and data is not None and "result" in data, "set_pins failed")
        is_err, txt = extract_tool_text(data)
        check(is_err and "GPIO not allowed" in txt, f"unexpected response: isError={is_err} {txt!r}")
        return "rejected GPIO45 before NVS"

    def test_set_web_auth_colon_with_confirm() -> str:
        resp, data = mcp_rpc(
            client,
            "tools/call",
            params={"name": "set_web_auth", "arguments": {"user": "bad:user", "pass": "1234", "confirm": True}},
            req_id=31,
        )
        check(resp.ok and data is not None and "result" in data, "set_web_auth failed")
        is_err, txt = extract_tool_text(data)
        check(is_err and ":" in txt, f"unexpected response: isError={is_err} {txt!r}")
        return "rejected ':' before NVS"

    def test_set_wifi_empty_ssid_with_confirm() -> str:
        resp, data = mcp_rpc(
            client,
            "tools/call",
            params={"name": "set_wifi", "arguments": {"ssid": "", "pass": "12345678", "confirm": True}},
            req_id=32,
        )
        check(resp.ok and data is not None and "result" in data, "set_wifi failed")
        is_err, txt = extract_tool_text(data)
        check(is_err and "Invalid ssid" in txt, f"unexpected response: isError={is_err} {txt!r}")
        return "rejected empty ssid before NVS"

    runner.run("safety_guards", "reject_unsafe_gpio45", test_set_pins_unsafe_with_confirm)
    runner.run("safety_guards", "reject_auth_colon", test_set_web_auth_colon_with_confirm)
    runner.run("safety_guards", "reject_empty_ssid", test_set_wifi_empty_ssid_with_confirm)

    # --- Группа psram_streaming ---
    if args.readonly:
        runner.skip("psram_streaming", "firmware_upload_chunk", "Пропущено из-за --readonly")
    else:
        def test_fw_upload_single_bin() -> str:
            b64 = base64.b64encode(b"\xAA\xBB\xCC\xDD\x11\x22\x33\x44").decode("ascii")
            resp, data = mcp_rpc(
                client,
                "tools/call",
                params={"name": "firmware_upload_chunk", "arguments": {"action": "single", "format": "bin", "data_b64": b64}},
                req_id=40,
            )
            check(resp.ok and data is not None and "result" in data, "single upload failed")
            is_err, txt = extract_tool_text(data)
            check(not is_err, f"isError=true: {txt}")
            info = json.loads(txt)
            check(info.get("fw_size") == 8 and info.get("fw_format") == "bin", f"got {info}")
            return "single bin 8 B"

        def test_fw_upload_chunked_hex() -> str:
            r1, d1 = mcp_rpc(client, "tools/call", params={"name": "firmware_upload_chunk", "arguments": {"action": "begin", "format": "hex"}}, req_id=41)
            check(r1.ok and d1 is not None and not extract_tool_text(d1)[0], "begin failed")
            c1 = base64.b64encode(b":0400000001020304F2\r\n").decode("ascii")
            c2 = base64.b64encode(b":00000001FF\r\n").decode("ascii")
            r2, d2 = mcp_rpc(client, "tools/call", params={"name": "firmware_upload_chunk", "arguments": {"action": "write", "data_b64": c1}}, req_id=42)
            check(r2.ok and d2 is not None and not extract_tool_text(d2)[0], "write 1 failed")
            r3, d3 = mcp_rpc(client, "tools/call", params={"name": "firmware_upload_chunk", "arguments": {"action": "write", "data_b64": c2}}, req_id=43)
            check(r3.ok and d3 is not None and not extract_tool_text(d3)[0], "write 2 failed")
            r4, d4 = mcp_rpc(client, "tools/call", params={"name": "firmware_upload_chunk", "arguments": {"action": "finish"}}, req_id=44)
            check(r4.ok and d4 is not None, "finish failed")
            is_err, txt = extract_tool_text(d4)
            check(not is_err, f"finish error: {txt}")
            info = json.loads(txt)
            check(info.get("fw_size") == 4 and info.get("fw_format") == "hex", f"got {info}")
            return "chunked hex 4 B"

        def test_fw_upload_bad_base64() -> str:
            resp, data = mcp_rpc(
                client,
                "tools/call",
                params={"name": "firmware_upload_chunk", "arguments": {"action": "single", "format": "bin", "data_b64": "!!!not-base64!!!"}},
                req_id=45,
            )
            check(resp.ok and data is not None and "result" in data, "bad b64 request failed")
            is_err, txt = extract_tool_text(data)
            check(is_err, f"expected isError=true, got {txt!r}")
            return f"rejected ({txt})"

        def test_fw_upload_abort() -> str:
            resp, data = mcp_rpc(
                client,
                "tools/call",
                params={"name": "firmware_upload_chunk", "arguments": {"action": "abort"}},
                req_id=46,
            )
            check(resp.ok and data is not None and "result" in data, "abort failed")
            is_err, txt = extract_tool_text(data)
            check(not is_err and "aborted" in txt.lower(), f"unexpected: {txt!r}")
            return "aborted"

        runner.run("psram_streaming", "firmware_single_bin", test_fw_upload_single_bin)
        runner.run("psram_streaming", "firmware_chunked_hex", test_fw_upload_chunked_hex)
        runner.run("psram_streaming", "firmware_bad_base64", test_fw_upload_bad_base64)
        runner.run("psram_streaming", "firmware_abort", test_fw_upload_abort)

    def test_dump_read_chunk_current() -> str:
        dump_sz = int(sys_info_data.get("dump_size", 0))
        resp, data = mcp_rpc(
            client,
            "tools/call",
            params={"name": "dump_read_chunk", "arguments": {"offset": 0, "length": 64, "encoding": "base64"}},
            req_id=47,
        )
        check(resp.ok and data is not None and "result" in data, "dump_read_chunk failed")
        is_err, txt = extract_tool_text(data)
        if dump_sz == 0:
            check(is_err, f"expected error when dump_size=0, got {txt!r}")
            return "no dump in PSRAM (expected)"
        check(not is_err, f"isError=true: {txt}")
        chunk = json.loads(txt)
        raw = base64.b64decode(chunk["data"])
        check(len(raw) == min(64, dump_sz), f"decoded len mismatch: {len(raw)}")
        return f"read {len(raw)} B (total {chunk['total_size']})"

    runner.run("psram_streaming", "dump_read_chunk_state", test_dump_read_chunk_current)

    # --- Группа target_debug (только при --with-target / --with-dump) ---
    if not with_target:
        runner.skip("target_debug", "cc_and_8051_tools", "Требуется --with-target (подключённый CC2530/CC2531)")
    else:
        def test_mcp_cc_init() -> str:
            _, data = mcp_rpc(client, "tools/call", params={"name": "cc_init", "arguments": {}}, req_id=50)
            check(data is not None and "result" in data, "cc_init failed")
            is_err, txt = extract_tool_text(data)
            check(not is_err and "Init OK" in txt, f"got isError={is_err} {txt!r}")
            return "Init OK"

        def test_mcp_cc_info() -> str:
            _, data = mcp_rpc(client, "tools/call", params={"name": "cc_info", "arguments": {}}, req_id=51)
            check(data is not None and "result" in data, "cc_info failed")
            is_err, txt = extract_tool_text(data)
            check(not is_err, f"isError={is_err} {txt!r}")
            info = json.loads(txt)
            check("model" in info and "mac" in info, f"unexpected: {info}")
            return f"{info['model']} rev={info['rev']} locked={info['locked']}"

        def test_mcp_debug_control() -> str:
            _, d_st = mcp_rpc(client, "tools/call", params={"name": "debug_control", "arguments": {"action": "status"}}, req_id=52)
            is_err, txt = extract_tool_text(d_st or {})
            check(not is_err, f"status error: {txt}")
            _, d_halt = mcp_rpc(client, "tools/call", params={"name": "debug_control", "arguments": {"action": "halt"}}, req_id=53)
            is_err2, txt2 = extract_tool_text(d_halt or {})
            check(not is_err2 and "HALTED" in txt2, f"halt error: {txt2}")
            return "status + halt OK"

        def test_mcp_debug_registers() -> str:
            _, data = mcp_rpc(client, "tools/call", params={"name": "debug_registers", "arguments": {}}, req_id=54)
            is_err, txt = extract_tool_text(data or {})
            check(not is_err, f"registers error: {txt}")
            regs = json.loads(txt)
            check("PC" in regs and "DPTR" in regs and len(regs.get("R", [])) == 8, f"bad regs: {regs}")
            return f"PC={regs['PC']}"

        def test_mcp_debug_memory() -> str:
            _, d1 = mcp_rpc(
                client,
                "tools/call",
                params={"name": "debug_memory", "arguments": {"op": "xdata_read", "addr": "0x780C"}},
                req_id=55,
            )
            e1, t1 = extract_tool_text(d1 or {})
            check(not e1, f"xdata_read error: {t1}")

            _, d2 = mcp_rpc(
                client,
                "tools/call",
                params={"name": "debug_memory", "arguments": {"op": "xdata_dump", "addr": "0x780C", "len": 8}},
                req_id=56,
            )
            e2, t2 = extract_tool_text(d2 or {})
            check(not e2 and len(json.loads(t2).get("hex", "")) == 16, f"xdata_dump error: {t2}")

            _, d3 = mcp_rpc(
                client,
                "tools/call",
                params={"name": "debug_memory", "arguments": {"op": "sfr_read", "addr": "0xE0"}},
                req_id=57,
            )
            e3, t3 = extract_tool_text(d3 or {})
            check(not e3, f"sfr_read error: {t3}")

            _, d4 = mcp_rpc(
                client,
                "tools/call",
                params={"name": "debug_memory", "arguments": {"op": "sfr_read", "addr": "0x1FF"}},
                req_id=58,
            )
            e4, t4 = extract_tool_text(d4 or {})
            check(e4, f"expected error for SFR 0x1FF, got {t4}")

            _, d5 = mcp_rpc(
                client,
                "tools/call",
                params={"name": "debug_memory", "arguments": {"op": "bp_set", "addr": "0x0010"}},
                req_id=59,
            )
            e5, t5 = extract_tool_text(d5 or {})
            check(not e5 and "BP SET" in t5, f"bp_set error: {t5}")

            _, d6 = mcp_rpc(
                client,
                "tools/call",
                params={"name": "debug_memory", "arguments": {"op": "bp_clear"}},
                req_id=60,
            )
            e6, t6 = extract_tool_text(d6 or {})
            check(not e6 and "BP DISABLED" in t6, f"bp_clear error: {t6}")
            return "xdata/sfr/bp_set/bp_clear OK"

        runner.run("target_debug", "cc_init", test_mcp_cc_init)
        runner.run("target_debug", "cc_info", test_mcp_cc_info)
        runner.run("target_debug", "debug_control", test_mcp_debug_control)
        runner.run("target_debug", "debug_registers", test_mcp_debug_registers)
        runner.run("target_debug", "debug_memory", test_mcp_debug_memory)

        if args.with_dump:
            def test_mcp_dump_and_read() -> str:
                _, d_st = mcp_rpc(client, "tools/call", params={"name": "cc_start_dump", "arguments": {}}, req_id=61)
                e_st, t_st = extract_tool_text(d_st or {})
                check(not e_st and "Dump Start" in t_st, f"cc_start_dump failed: {t_st}")

                deadline = time.monotonic() + 90.0
                last_msg = ""
                while time.monotonic() < deadline:
                    _, d_poll = mcp_rpc(client, "tools/call", params={"name": "cc_status", "arguments": {}}, req_id=62)
                    _, t_poll = extract_tool_text(d_poll or {})
                    st = json.loads(t_poll)
                    last_msg = str(st.get("msg", ""))
                    if "DUMP_READY" in last_msg:
                        break
                    if any(k in last_msg.upper() for k in ("ERROR", "FAIL", "ABORT", "TIMEOUT")):
                        check(False, f"dump error: {st}")
                    time.sleep(1.0)
                else:
                    check(False, f"dump timeout: {last_msg!r}")

                _, d_b64 = mcp_rpc(
                    client,
                    "tools/call",
                    params={"name": "dump_read_chunk", "arguments": {"offset": 0, "length": 128, "encoding": "base64"}},
                    req_id=63,
                )
                e_b64, t_b64 = extract_tool_text(d_b64 or {})
                check(not e_b64, f"b64 read error: {t_b64}")
                j_b64 = json.loads(t_b64)
                raw_b64 = base64.b64decode(j_b64["data"])

                _, d_hex = mcp_rpc(
                    client,
                    "tools/call",
                    params={"name": "dump_read_chunk", "arguments": {"offset": 0, "length": 128, "encoding": "hex"}},
                    req_id=64,
                )
                e_hex, t_hex = extract_tool_text(d_hex or {})
                check(not e_hex, f"hex read error: {t_hex}")
                j_hex = json.loads(t_hex)
                raw_hex = bytes.fromhex(j_hex["hex"] if "hex" in j_hex else j_hex["data"])
                check(raw_b64 == raw_hex, "base64 and hex chunks mismatch")
                return f"DUMP_READY (total={j_b64['total_size']} B, b64==hex)"

            runner.run("target_debug", "cc_start_dump_and_read_chunk", test_mcp_dump_and_read)

    header = f"ver={server_ver} auth={auth_enabled}"
    return runner.print_report(as_json=args.json, header_info=header)


if __name__ == "__main__":
    sys.exit(main())
