#!/usr/bin/env python3
"""Генератор C++-заголовка default_env_config.h из файла .env в корне проекта."""

import os
import sys


def unescape_double_quoted(raw: str) -> str:
    """Раскрывает базовые escape-последовательности внутри двойных кавычек."""
    out = []
    i = 0
    n = len(raw)
    escapes = {
        "\\": "\\",
        '"': '"',
        "n": "\n",
        "r": "\r",
        "t": "\t",
    }
    while i < n:
        ch = raw[i]
        if ch == "\\" and i + 1 < n and raw[i + 1] in escapes:
            out.append(escapes[raw[i + 1]])
            i += 2
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def parse_env_value(raw_val: str) -> str:
    """Разбирает значение переменной из .env с поддержкой кавычек и хвостовых комментариев."""
    val = raw_val.strip()
    if not val:
        return ""

    quote = val[0]
    if quote in ('"', "'"):
        i = 1
        n = len(val)
        while i < n:
            if quote == '"' and val[i] == "\\":
                i += 2
                continue
            if val[i] == quote:
                inner = val[1:i]
                return unescape_double_quoted(inner) if quote == '"' else inner
            i += 1
        inner = val[1:]
        return unescape_double_quoted(inner) if quote == '"' else inner

    # Значение без кавычек: отрезаем хвостовой комментарий только если перед '#' есть пробел или таб
    for idx, ch in enumerate(val):
        if ch == "#" and idx > 0 and val[idx - 1] in (" ", "\t"):
            return val[:idx].rstrip()
    return val


def parse_env_file(env_path: str) -> dict[str, str]:
    """Читает .env и возвращает словарь только с целевыми ключами."""
    result = {
        "DEFAULT_WIFI_SSID": "",
        "DEFAULT_WIFI_PASS": "",
        "DEFAULT_WEB_USER": "",
        "DEFAULT_WEB_PASS": "",
    }
    if not os.path.isfile(env_path):
        return result

    with open(env_path, "r", encoding="utf-8-sig") as f:
        for raw_line in f:
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            if line.startswith("export "):
                line = line[len("export "):].lstrip()
            if "=" not in line:
                continue
            key, raw_val = line.split("=", 1)
            key = key.strip()
            if key in result:
                result[key] = parse_env_value(raw_val)
    return result


def c_escape(text: str) -> str:
    """Экранирует строку UTF-8 для безопасного помещения в C++-литерал."""
    data = text.encode("utf-8")
    out = []
    for byte in data:
        if byte == 0x5C:  # '\\'
            out.append("\\\\")
        elif byte == 0x22:  # '"'
            out.append('\\"')
        elif byte == 0x0A:  # '\n'
            out.append("\\n")
        elif byte == 0x0D:  # '\r'
            out.append("\\r")
        elif byte == 0x09:  # '\t'
            out.append("\\t")
        elif byte < 0x20 or byte == 0x7F:
            out.append(f"\\x{byte:02x}")
        else:
            out.append(chr(byte))
    return "".join(out)


def main() -> int:
    if len(sys.argv) != 3:
        print("Usage: gen_env_config.py <env_file_path> <output_header_path>", file=sys.stderr)
        return 1

    env_path = sys.argv[1]
    output_path = sys.argv[2]

    values = parse_env_file(env_path)
    wifi_ssid = values["DEFAULT_WIFI_SSID"]
    wifi_pass = values["DEFAULT_WIFI_PASS"]
    web_user = values["DEFAULT_WEB_USER"]
    web_pass = values["DEFAULT_WEB_PASS"]

    wifi_ssid_bytes = wifi_ssid.encode("utf-8")
    wifi_pass_bytes = wifi_pass.encode("utf-8")
    web_user_bytes = web_user.encode("utf-8")
    web_pass_bytes = web_pass.encode("utf-8")

    if len(wifi_ssid_bytes) > 32:
        print(
            f"Error: DEFAULT_WIFI_SSID exceeds 32 UTF-8 bytes ({len(wifi_ssid_bytes)} bytes).",
            file=sys.stderr,
        )
        return 1

    if len(wifi_pass_bytes) > 63:
        print(
            f"Error: DEFAULT_WIFI_PASS exceeds 63 UTF-8 bytes ({len(wifi_pass_bytes)} bytes).",
            file=sys.stderr,
        )
        return 1

    if 1 <= len(wifi_pass_bytes) <= 7:
        print(
            f"Warning: DEFAULT_WIFI_PASS length is {len(wifi_pass_bytes)} bytes "
            "(WPA2-PSK requires 8..63 characters).",
            file=sys.stderr,
        )

    if len(web_user_bytes) > 32:
        print(
            f"Error: DEFAULT_WEB_USER exceeds 32 UTF-8 bytes ({len(web_user_bytes)} bytes).",
            file=sys.stderr,
        )
        return 1

    if ":" in web_user:
        print(
            "Error: DEFAULT_WEB_USER cannot contain ':' (Basic Auth separator).",
            file=sys.stderr,
        )
        return 1

    if len(web_pass_bytes) > 64:
        print(
            f"Error: DEFAULT_WEB_PASS exceeds 64 UTF-8 bytes ({len(web_pass_bytes)} bytes).",
            file=sys.stderr,
        )
        return 1

    header_content = (
        "// Автогенерируемый файл из .env (не редактировать вручную)\n"
        "#pragma once\n\n"
        f'#define CC_DEFAULT_WIFI_SSID "{c_escape(wifi_ssid)}"\n'
        f'#define CC_DEFAULT_WIFI_PASS "{c_escape(wifi_pass)}"\n'
        f'#define CC_DEFAULT_WEB_USER  "{c_escape(web_user)}"\n'
        f'#define CC_DEFAULT_WEB_PASS  "{c_escape(web_pass)}"\n'
    )

    out_dir = os.path.dirname(os.path.abspath(output_path))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)

    existing = None
    if os.path.isfile(output_path):
        with open(output_path, "r", encoding="utf-8") as f:
            existing = f.read()

    if existing != header_content:
        with open(output_path, "w", encoding="utf-8") as f:
            f.write(header_content)

    wifi_status = (
        f'SSID="{wifi_ssid}" (password: {"set" if wifi_pass else "empty"})'
        if wifi_ssid
        else "not configured"
    )
    web_status = (
        f'user="{web_user}" (password: {"set" if web_pass else "empty"})'
        if web_user
        else "not configured"
    )
    print(f"Default Wi-Fi STA: {wifi_status}; Web Auth: {web_status}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
