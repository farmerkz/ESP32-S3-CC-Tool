#!/usr/bin/env python3
"""Общий HTTP-клиент, загрузчик конфигурации из .env и раннер тестов для ESP32-S3-CC-Tool."""

from __future__ import annotations

import base64
from dataclasses import dataclass, field
import http.client
import json
import os
from pathlib import Path
import socket
import sys
import time
from typing import Any, Callable
from urllib.parse import urlparse


def find_project_root() -> Path:
    """Возвращает корневой каталог репозитория относительно scripts/_lib/device_client.py."""
    return Path(__file__).resolve().parents[2]


def _unescape_double_quoted(raw: str) -> str:
    """Раскрывает базовые escape-последовательности внутри двойных кавычек (как в tools/gen_env_config.py)."""
    out: list[str] = []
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


def _parse_env_value(raw_val: str) -> str:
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
                return _unescape_double_quoted(inner) if quote == '"' else inner
            i += 1
        inner = val[1:]
        return _unescape_double_quoted(inner) if quote == '"' else inner

    for idx, ch in enumerate(val):
        if ch == "#" and idx > 0 and val[idx - 1] in (" ", "\t"):
            return val[:idx].rstrip()
    return val


def parse_env_file(env_path: Path) -> dict[str, str]:
    """Читает все пары ключ=значение из .env-файла (логика совместима с tools/gen_env_config.py)."""
    result: dict[str, str] = {}
    if not env_path.is_file():
        return result

    with env_path.open("r", encoding="utf-8-sig") as f:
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
            if key:
                result[key] = _parse_env_value(raw_val)
    return result


def normalize_host_url(raw_host: str) -> str:
    """Нормализует адрес устройства (добавляет http:// при отсутствии схемы, убирает хвостовой '/')."""
    host = raw_host.strip()
    if not host:
        host = "esp32-cc-tool.local"
    if "://" not in host:
        host = f"http://{host}"
    parsed = urlparse(host)
    if parsed.scheme not in ("http", "https"):
        raise ValueError(f"Неподдерживаемая схема URL: {parsed.scheme}")
    if not parsed.netloc:
        raise ValueError(f"Некорректный адрес устройства: {raw_host!r}")
    base = f"{parsed.scheme}://{parsed.netloc}"
    if parsed.path and parsed.path != "/":
        base += parsed.path.rstrip("/")
    return base


@dataclass
class ConnectionConfig:
    """Конфигурация подключения к плате ESP32-S3-CC-Tool."""

    base_url: str
    scheme: str
    hostname: str
    port: int
    base_path: str
    username: str
    password: str
    host_source: str
    auth_source: str

    @property
    def has_auth(self) -> bool:
        return bool(self.username)

    def basic_auth_header(self, user: str | None = None, password: str | None = None) -> str | None:
        u = self.username if user is None else user
        p = self.password if password is None else password
        if not u:
            return None
        token = base64.b64encode(f"{u}:{p}".encode("utf-8")).decode("ascii")
        return f"Basic {token}"


def load_connection_config(
    host_arg: str | None = None,
    user_arg: str | None = None,
    pass_arg: str | None = None,
    project_root: Path | None = None,
) -> ConnectionConfig:
    """Загружает URL и учётные данные: CLI -> переменные окружения -> .env -> значения по умолчанию."""
    root = project_root or find_project_root()
    env_map = parse_env_file(root / ".env")

    # Выбор хоста
    if host_arg:
        raw_host = host_arg
        host_source = "CLI"
    elif os.environ.get("CC_TOOL_HOST"):
        raw_host = os.environ["CC_TOOL_HOST"]
        host_source = "env:CC_TOOL_HOST"
    elif env_map.get("CC_TOOL_HOST"):
        raw_host = env_map["CC_TOOL_HOST"]
        host_source = ".env:CC_TOOL_HOST"
    else:
        raw_host = "http://esp32-cc-tool.local"
        host_source = "default"

    base_url = normalize_host_url(raw_host)
    parsed = urlparse(base_url)
    scheme = parsed.scheme
    hostname = parsed.hostname or "esp32-cc-tool.local"
    port = parsed.port or (443 if scheme == "https" else 80)
    base_path = parsed.path.rstrip("/")

    # Выбор учётных данных Basic Auth
    auth_source = "none"
    username = ""
    password = ""

    if user_arg is not None:
        username = user_arg
        auth_source = "CLI"
    elif os.environ.get("CC_TOOL_WEB_USER"):
        username = os.environ["CC_TOOL_WEB_USER"]
        auth_source = "env:CC_TOOL_WEB_USER"
    elif env_map.get("CC_TOOL_WEB_USER"):
        username = env_map["CC_TOOL_WEB_USER"]
        auth_source = ".env:CC_TOOL_WEB_USER"
    elif os.environ.get("DEFAULT_WEB_USER"):
        username = os.environ["DEFAULT_WEB_USER"]
        auth_source = "env:DEFAULT_WEB_USER"
    elif env_map.get("DEFAULT_WEB_USER"):
        username = env_map["DEFAULT_WEB_USER"]
        auth_source = ".env:DEFAULT_WEB_USER"

    if pass_arg is not None:
        password = pass_arg
    elif os.environ.get("CC_TOOL_WEB_PASS"):
        password = os.environ["CC_TOOL_WEB_PASS"]
    elif env_map.get("CC_TOOL_WEB_PASS"):
        password = env_map["CC_TOOL_WEB_PASS"]
    elif os.environ.get("DEFAULT_WEB_PASS"):
        password = os.environ["DEFAULT_WEB_PASS"]
    elif env_map.get("DEFAULT_WEB_PASS"):
        password = env_map["DEFAULT_WEB_PASS"]

    return ConnectionConfig(
        base_url=base_url,
        scheme=scheme,
        hostname=hostname,
        port=port,
        base_path=base_path,
        username=username,
        password=password,
        host_source=host_source,
        auth_source=auth_source,
    )


def parse_ota_slot_size(project_root: Path | None = None) -> int:
    """Читает размер раздела ota_0 из partitions.csv (по умолчанию 0x1F0000)."""
    root = project_root or find_project_root()
    part_file = root / "partitions.csv"
    default_size = 0x1F0000
    if not part_file.is_file():
        return default_size

    with part_file.open("r", encoding="utf-8") as f:
        for raw in f:
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            parts = [p.strip() for p in line.split(",")]
            if len(parts) >= 5 and parts[0] == "ota_0":
                sz = parts[4].lower()
                try:
                    if sz.endswith("k"):
                        return int(sz[:-1], 0) * 1024
                    if sz.endswith("m"):
                        return int(sz[:-1], 0) * 1024 * 1024
                    return int(sz, 0)
                except ValueError:
                    pass
    return default_size


@dataclass
class HttpResponse:
    """Результат HTTP-запроса к устройству."""

    status: int
    reason: str
    headers: dict[str, str]
    body: bytes
    elapsed_ms: float
    error: str | None = None

    @property
    def ok(self) -> bool:
        return self.error is None

    def text(self) -> str:
        return self.body.decode("utf-8", errors="replace")

    def json(self) -> Any:
        return json.loads(self.body.decode("utf-8"))


class DeviceHttpClient:
    """Лёгкий HTTP-клиент без прокси с Connection: close на каждый запрос."""

    def __init__(self, config: ConnectionConfig, default_timeout: float = 10.0) -> None:
        self.config = config
        self.default_timeout = default_timeout

    def _open_connection(self, timeout: float) -> http.client.HTTPConnection:
        if self.config.scheme == "https":
            return http.client.HTTPSConnection(
                self.config.hostname, self.config.port, timeout=timeout
            )
        return http.client.HTTPConnection(
            self.config.hostname, self.config.port, timeout=timeout
        )

    def _full_path(self, path: str) -> str:
        if not path.startswith("/"):
            path = "/" + path
        return f"{self.config.base_path}{path}"

    def _format_net_error(self, exc: BaseException) -> str:
        if isinstance(exc, socket.gaierror):
            hint = ""
            if self.config.hostname.endswith(".local"):
                hint = " (проверьте питание платы, Wi-Fi и mDNS, либо передайте IP через --host)"
            return f"DNS/mDNS error resolving {self.config.hostname}: {exc}{hint}"
        if isinstance(exc, ConnectionRefusedError):
            return f"Connection refused by {self.config.hostname}:{self.config.port}"
        if isinstance(exc, (TimeoutError, socket.timeout)):
            return f"Request timeout ({self.config.hostname}:{self.config.port})"
        return f"{type(exc).__name__}: {exc}"

    def request(
        self,
        method: str,
        path: str,
        body: bytes | str | None = None,
        headers: dict[str, str] | None = None,
        auth: bool = True,
        auth_override: tuple[str, str] | None = None,
        timeout: float | None = None,
    ) -> HttpResponse:
        """Выполняет одиночный HTTP-запрос с закрытием соединения после ответа."""
        t0 = time.monotonic()
        req_timeout = self.default_timeout if timeout is None else timeout
        req_headers: dict[str, str] = {"Connection": "close"}
        if headers:
            req_headers.update(headers)

        if auth_override is not None:
            hdr = self.config.basic_auth_header(auth_override[0], auth_override[1])
            if hdr:
                req_headers["Authorization"] = hdr
        elif auth:
            hdr = self.config.basic_auth_header()
            if hdr:
                req_headers["Authorization"] = hdr

        payload: bytes | None
        if isinstance(body, str):
            payload = body.encode("utf-8")
        else:
            payload = body

        conn: http.client.HTTPConnection | None = None
        try:
            conn = self._open_connection(req_timeout)
            conn.request(method.upper(), self._full_path(path), body=payload, headers=req_headers)
            resp = conn.getresponse()
            data = resp.read()
            resp_headers = {k.lower(): v for k, v in resp.getheaders()}
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            return HttpResponse(
                status=resp.status,
                reason=resp.reason,
                headers=resp_headers,
                body=data,
                elapsed_ms=elapsed_ms,
                error=None,
            )
        except Exception as exc:  # noqa: BLE001
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            return HttpResponse(
                status=0,
                reason="",
                headers={},
                body=b"",
                elapsed_ms=elapsed_ms,
                error=self._format_net_error(exc),
            )
        finally:
            if conn is not None:
                try:
                    conn.close()
                except Exception:  # noqa: BLE001
                    pass

    def stream_file(
        self,
        method: str,
        path: str,
        file_path: Path,
        content_type: str = "application/octet-stream",
        chunk_size: int = 4096,
        timeout: float = 60.0,
        auth: bool = True,
        on_progress: Callable[[int, int], None] | None = None,
    ) -> HttpResponse:
        """Потоково отправляет содержимое файла с явным Content-Length и Connection: close."""
        t0 = time.monotonic()
        total_size = file_path.stat().st_size
        req_headers: dict[str, str] = {
            "Connection": "close",
            "Content-Type": content_type,
            "Content-Length": str(total_size),
        }
        if auth:
            hdr = self.config.basic_auth_header()
            if hdr:
                req_headers["Authorization"] = hdr

        conn: http.client.HTTPConnection | None = None
        try:
            conn = self._open_connection(timeout)
            conn.putrequest(method.upper(), self._full_path(path))
            for k, v in req_headers.items():
                conn.putheader(k, v)
            conn.endheaders()

            sent = 0
            with file_path.open("rb") as f:
                while True:
                    chunk = f.read(chunk_size)
                    if not chunk:
                        break
                    conn.send(chunk)
                    sent += len(chunk)
                    if on_progress is not None:
                        on_progress(sent, total_size)

            resp = conn.getresponse()
            data = resp.read()
            resp_headers = {k.lower(): v for k, v in resp.getheaders()}
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            return HttpResponse(
                status=resp.status,
                reason=resp.reason,
                headers=resp_headers,
                body=data,
                elapsed_ms=elapsed_ms,
                error=None,
            )
        except Exception as exc:  # noqa: BLE001
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            return HttpResponse(
                status=0,
                reason="",
                headers={},
                body=b"",
                elapsed_ms=elapsed_ms,
                error=self._format_net_error(exc),
            )
        finally:
            if conn is not None:
                try:
                    conn.close()
                except Exception:  # noqa: BLE001
                    pass


@dataclass
class TestCaseResult:
    """Результат выполнения одного тест-кейса."""

    group: str
    name: str
    status: str  # PASS | FAIL | SKIP
    elapsed_ms: float
    detail: str = ""


class TestCheckFailure(AssertionError):
    """Исключение провала проверки внутри тест-кейса."""


def check(condition: bool, message: str) -> None:
    """Проверяет условие и выбрасывает TestCheckFailure при невыполнении."""
    if not condition:
        raise TestCheckFailure(message)


@dataclass
class TestRunner:
    """Компактный раннер тестов с записью полного отчёта в build/logs/."""

    suite_name: str
    target_url: str
    log_path: Path
    verbose: bool = False
    filter_substr: str | None = None
    results: list[TestCaseResult] = field(default_factory=list)
    _start_time: float = field(default_factory=time.monotonic)

    def should_run(self, group: str, name: str) -> bool:
        if not self.filter_substr:
            return True
        needle = self.filter_substr.lower()
        return needle in group.lower() or needle in name.lower()

    def run(self, group: str, name: str, fn: Callable[[], str | None]) -> bool:
        """Запускает один тест-кейс; возвращает True, если тест не провален."""
        if not self.should_run(group, name):
            return True

        t0 = time.monotonic()
        try:
            detail = fn() or ""
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            self.results.append(TestCaseResult(group, name, "PASS", elapsed_ms, detail))
            return True
        except TestCheckFailure as exc:
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            self.results.append(TestCaseResult(group, name, "FAIL", elapsed_ms, str(exc)))
            return False
        except Exception as exc:  # noqa: BLE001
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            self.results.append(
                TestCaseResult(group, name, "FAIL", elapsed_ms, f"{type(exc).__name__}: {exc}")
            )
            return False

    def skip(self, group: str, name: str, reason: str) -> None:
        """Регистрирует пропущенный тест-кейс."""
        if not self.should_run(group, name):
            return
        self.results.append(TestCaseResult(group, name, "SKIP", 0.0, reason))

    @property
    def passed_count(self) -> int:
        return sum(1 for r in self.results if r.status == "PASS")

    @property
    def failed_count(self) -> int:
        return sum(1 for r in self.results if r.status == "FAIL")

    @property
    def skipped_count(self) -> int:
        return sum(1 for r in self.results if r.status == "SKIP")

    @property
    def total_elapsed_s(self) -> float:
        return time.monotonic() - self._start_time

    def write_log(self, extra_lines: list[str] | None = None) -> None:
        """Сохраняет полный отчёт прогона в файл лога (без секретов)."""
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        lines: list[str] = [
            f"Suite: {self.suite_name}",
            f"Target: {self.target_url}",
            f"Summary: {self.passed_count} passed, {self.failed_count} failed, {self.skipped_count} skipped ({self.total_elapsed_s:.2f}s)",
        ]
        if extra_lines:
            lines.extend(extra_lines)
        lines.append("-" * 60)
        for r in self.results:
            detail_part = f" | {r.detail}" if r.detail else ""
            lines.append(f"[{r.status}] {r.group}/{r.name} ({r.elapsed_ms:.0f}ms){detail_part}")
        self.log_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

    def to_json_dict(self, extra: dict[str, Any] | None = None) -> dict[str, Any]:
        payload: dict[str, Any] = {
            "suite": self.suite_name,
            "target": self.target_url,
            "ok": self.failed_count == 0,
            "passed": self.passed_count,
            "failed": self.failed_count,
            "skipped": self.skipped_count,
            "elapsed_s": round(self.total_elapsed_s, 2),
            "log": str(self.log_path),
            "tests": [
                {
                    "group": r.group,
                    "name": r.name,
                    "status": r.status,
                    "elapsed_ms": round(r.elapsed_ms, 1),
                    "detail": r.detail,
                }
                for r in self.results
            ],
        }
        if extra:
            payload.update(extra)
        return payload

    def print_report(self, as_json: bool = False, header_info: str = "", extra_json: dict[str, Any] | None = None) -> int:
        """Печатает компактный или подробный отчёт и возвращает код выхода (0 или 1)."""
        self.write_log([header_info] if header_info else None)

        if as_json:
            print(json.dumps(self.to_json_dict(extra_json), ensure_ascii=False))
            return 0 if self.failed_count == 0 else 1

        verdict = "OK" if self.failed_count == 0 else "FAIL"
        head = f"[{verdict}] {self.suite_name}: {self.target_url}"
        if header_info:
            head += f" ({header_info})"
        print(head)

        if self.verbose:
            for r in self.results:
                detail = f" — {r.detail}" if r.detail else ""
                print(f"  [{r.status}] {r.group}/{r.name} ({r.elapsed_ms:.0f}ms){detail}")
        else:
            # Компактная сводка по группам
            groups_order: list[str] = []
            group_stats: dict[str, dict[str, int]] = {}
            for r in self.results:
                if r.group not in group_stats:
                    groups_order.append(r.group)
                    group_stats[r.group] = {"PASS": 0, "FAIL": 0, "SKIP": 0}
                group_stats[r.group][r.status] += 1

            parts = []
            for g in groups_order:
                st = group_stats[g]
                tot = st["PASS"] + st["FAIL"] + st["SKIP"]
                if st["FAIL"] > 0:
                    parts.append(f"{g} {st['PASS']}/{tot} FAIL:{st['FAIL']}")
                elif st["SKIP"] > 0:
                    parts.append(f"{g} {st['PASS']}/{tot}(skip:{st['SKIP']})")
                else:
                    parts.append(f"{g} {st['PASS']}/{tot}")
            if parts:
                print("  Groups: " + " | ".join(parts))

            for r in self.results:
                if r.status == "FAIL":
                    print(f"  [FAIL] {r.group}/{r.name}: {r.detail}")
                elif r.status == "SKIP":
                    print(f"  [SKIP] {r.group}/{r.name}: {r.detail}")

        print(
            f"Summary: {self.passed_count} passed, {self.failed_count} failed, "
            f"{self.skipped_count} skipped ({self.total_elapsed_s:.1f}s) | log: {self.log_path}"
        )
        return 0 if self.failed_count == 0 else 1
