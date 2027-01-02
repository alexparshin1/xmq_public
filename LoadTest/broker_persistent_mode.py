#!/usr/bin/env python3
"""Switch a broker's persistence mode (off, on or durable), locally on the broker host."""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
import ssl
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Optional


SERVICE = shutil.which("service") or "/usr/sbin/service"


class BrokerError(Exception):
    """A runtime failure with a message naming the object and the reason."""


@dataclass
class Context:
    key: str
    display: str
    config: Path
    units: list[str]
    active_units: list[str]


def _reason(result: subprocess.CompletedProcess[str]) -> str:
    text = (result.stderr or result.stdout or "").strip()
    if not text:
        return f"exit status {result.returncode}"
    return text.splitlines()[-1]


def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except FileNotFoundError:
        raise BrokerError(f"{path}: file not found") from None
    except PermissionError:
        result = subprocess.run(["sudo", "-n", "cat", str(path)],
                                capture_output=True, text=True)
        if result.returncode != 0:
            raise BrokerError(f"{path}: file is not readable; {_reason(result)}") from None
        return result.stdout
    except OSError as error:
        raise BrokerError(f"{path}: cannot read; {error}") from None


def write_text(path: Path, text: str) -> None:
    try:
        path.write_text(text, encoding="utf-8")
        return
    except PermissionError:
        pass
    except FileNotFoundError:
        raise BrokerError(f"{path}: file not found") from None
    except OSError as error:
        raise BrokerError(f"{path}: cannot write; {error}") from None
    result = subprocess.run(["sudo", "-n", "tee", str(path)],
                            input=text, capture_output=True, text=True)
    if result.returncode != 0:
        raise BrokerError(f"{path}: cannot write; {_reason(result)}")


def remove_path(path: Path) -> None:
    try:
        if path.is_dir() and not path.is_symlink():
            shutil.rmtree(path)
        else:
            path.unlink()
        return
    except FileNotFoundError:
        return
    except PermissionError:
        pass
    except OSError as error:
        raise BrokerError(f"{path}: cannot remove; {error}") from None
    result = subprocess.run(["sudo", "-n", "rm", "-rf", "--", str(path)],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise BrokerError(f"{path}: cannot remove; {_reason(result)}")


def wipe_dir_contents(path: Path) -> None:
    try:
        if not path.exists():
            return
        children = list(path.iterdir())
    except FileNotFoundError:
        return
    except PermissionError:
        result = subprocess.run(
            ["sudo", "-n", "find", str(path), "-mindepth", "1", "-maxdepth", "1",
             "-exec", "rm", "-rf", "--", "{}", "+"],
            capture_output=True, text=True)
        if result.returncode != 0:
            raise BrokerError(f"{path}: cannot wipe; {_reason(result)}") from None
        return
    except OSError as error:
        raise BrokerError(f"{path}: cannot wipe; {error}") from None
    for child in children:
        remove_path(child)


def wipe_storage(path: Path) -> None:
    try:
        is_dir = path.is_dir() and not path.is_symlink()
    except OSError:
        is_dir = False
    if is_dir:
        wipe_dir_contents(path)
    else:
        remove_path(path)


def _privileged(command: list[str]) -> list[str]:
    try:
        if os.geteuid() == 0:
            return command
    except AttributeError:
        pass
    return ["sudo", "-n"] + command


def service_is_active(unit: str) -> bool:
    system = platform.system()
    if system == "Linux":
        result = subprocess.run(["systemctl", "is-active", "--quiet", unit],
                                capture_output=True)
        return result.returncode == 0
    if system == "FreeBSD":
        result = subprocess.run(_privileged([SERVICE, unit, "status"]),
                                capture_output=True)
        return result.returncode == 0
    raise BrokerError(f"service control is not implemented on {system}")


def service_action(action: str, units: list[str]) -> None:
    system = platform.system()
    if system not in ("Linux", "FreeBSD"):
        raise BrokerError(f"service control is not implemented on {system}")
    for unit in units:
        if system == "Linux":
            result = subprocess.run(_privileged(["systemctl", action, unit]),
                                    capture_output=True, text=True)
            failed = f"systemctl {action} failed"
        else:
            result = subprocess.run(_privileged([SERVICE, unit, action]),
                                    capture_output=True, text=True)
            failed = f"service {unit} {action} failed"
        if result.returncode != 0:
            raise BrokerError(f"service {unit}: {failed}; {_reason(result)}")


def wait_for_services(units: list[str], timeout: float = 60.0) -> None:
    deadline = time.monotonic() + timeout
    pending = list(units)
    while pending and time.monotonic() < deadline:
        still = []
        for unit in pending:
            if platform.system() == "Linux":
                result = subprocess.run(["systemctl", "status", "--no-pager", "--lines=0", unit],
                                        capture_output=True, text=True)
                active = result.returncode == 0
            elif platform.system() == "FreeBSD":
                active = service_is_active(unit)
            else:
                active = False
            if not active:
                still.append(unit)
        pending = still
        if pending:
            time.sleep(0.5)
    if pending:
        how = "systemctl status" if platform.system() == "Linux" else "service status"
        raise BrokerError(
            f"service {', '.join(pending)}: {how} did not report active within {int(timeout)} seconds")


def wait_for_ready(unit: str, phrases: list[str], timeout: float = 60.0,
                   since: Optional[str] = None) -> None:
    """Wait until the unit's journal shows one of the readiness phrases.

    A Type=simple unit is active as soon as the process is forked, which for a JVM broker is
    seconds before its listeners are up; the run launches its scenario the moment this script
    returns. The phrase each broker prints once its listeners are bound is the readiness signal.

    `since` is a journal --since expression captured before the restart. Without it the journal
    still holds the phrase from the previous start of the unit, the wait returns the instant it
    is called, and the run's probe connects while the listener is still closed.
    """
    if not phrases:
        return
    if platform.system() == "FreeBSD":
        # FreeBSD has no systemd journal. The XMQ package keeps its log at the default path;
        # tail it for the readiness phrase. When the log cannot be read, let the caller proceed
        # after a short pause rather than refusing a broker that may already be serving.
        if unit != "xmq_server":
            return
        log_path = Path("/var/log/xmq/xmq_server.log")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            result = subprocess.run(_privileged(["tail", "-n", "200", str(log_path)]),
                                    capture_output=True, text=True)
            if result.returncode != 0:
                time.sleep(1.0)
                return
            for phrase in phrases:
                if phrase in result.stdout:
                    return
            time.sleep(0.5)
        raise BrokerError(
            f"service {unit}: none of {phrases} appeared in {log_path} within {int(timeout)} seconds")
    deadline = time.monotonic() + timeout
    command = ["journalctl", "-u", unit, "--no-pager"]
    if since is not None:
        command += ["--since", since]
    command += ["-n", "200"]
    while time.monotonic() < deadline:
        result = subprocess.run(command, capture_output=True, text=True)
        for phrase in phrases:
            if phrase in result.stdout:
                return
        time.sleep(0.5)
    raise BrokerError(
        f"service {unit}: none of {phrases} appeared in the journal within {int(timeout)} seconds")


# --- FlashMQ ---

FLASHMQ_STORAGE_DEFAULT = "/var/lib/flashmq"
FLASHMQ_STORAGE_RE = re.compile(r"(?m)^\s*storage_dir\s+(\S+)\s*$")


def _flashmq_storage(text: str) -> Optional[Path]:
    match = FLASHMQ_STORAGE_RE.search(text)
    return Path(match.group(1)) if match else None


def read_flashmq(ctx: Context) -> str:
    return "on" if _flashmq_storage(read_text(ctx.config)) is not None else "off"


def apply_flashmq(ctx: Context, mode: str) -> None:
    enabled = mode != "off"
    text = read_text(ctx.config)
    storage = _flashmq_storage(text)
    if enabled:
        if storage is None:
            storage = Path(FLASHMQ_STORAGE_DEFAULT)
            if text and not text.endswith("\n"):
                text += "\n"
            text += f"storage_dir {storage}\n"
            write_text(ctx.config, text)
    else:
        if storage is not None:
            kept = [line for line in text.splitlines(keepends=True)
                    if not FLASHMQ_STORAGE_RE.match(line)]
            write_text(ctx.config, "".join(kept))
    if storage is not None:
        wipe_storage(storage)


# --- Mosquitto ---

MOSQUITTO_CONFIG = "/etc/mosquitto/conf.d/zz-loadtest-persistence.conf"
MOSQUITTO_DB = Path("/var/lib/mosquitto/mosquitto.db")


def read_mosquitto(ctx: Context) -> str:
    if not ctx.config.exists():
        return "off"
    text = read_text(ctx.config)
    enabled = any(re.match(r"^\s*persistence\s+true\s*$", line) for line in text.splitlines())
    return "on" if enabled else "off"


def apply_mosquitto(ctx: Context, mode: str) -> None:
    if mode != "off":
        write_text(ctx.config, "persistence true\npersistence_location /var/lib/mosquitto/\n")
    else:
        remove_path(ctx.config)
    remove_path(MOSQUITTO_DB)


# --- EMQX ---

EMQX_BEGIN = "## Load-test durable sessions"
EMQX_END = "## end durable sessions"
EMQX_BLOCK_RE = re.compile(
    r"(?ms)^## Load-test durable sessions\n.*?^## end durable sessions\n?")
EMQX_ENABLE_RE = re.compile(r"durable_sessions\s*\{[^}]*\benable\s*=\s*true\b", re.S)
EMQX_DATA_RE = re.compile(r'(?m)^\s*data_dir\s*=\s*"([^"]+)"')


def read_emqx(ctx: Context) -> str:
    text = read_text(ctx.config)
    for match in EMQX_BLOCK_RE.finditer(text):
        if EMQX_ENABLE_RE.search(match.group(0)):
            return "on"
    return "off"


def apply_emqx(ctx: Context, mode: str) -> None:
    enabled = mode != "off"
    text = read_text(ctx.config)
    value = "true" if enabled else "false"
    block = f"{EMQX_BEGIN}\ndurable_sessions {{ enable = {value} }}\n{EMQX_END}\n"
    cleaned = EMQX_BLOCK_RE.sub("", text)
    if cleaned and not cleaned.endswith("\n"):
        cleaned += "\n"
    write_text(ctx.config, cleaned + block)
    match = EMQX_DATA_RE.search(text)
    data_dir = Path(match.group(1)) if match else Path("/var/lib/emqx")
    remove_path(data_dir / "ds")
    remove_path(data_dir / "mnesia")


# --- HiveMQ ---

HIVE_PERSISTENCE_RE = re.compile(r"<persistence>\s*<mode>\s*([^<\s]+)\s*</mode>", re.S)


def read_hivemq(ctx: Context) -> str:
    text = read_text(ctx.config)
    match = HIVE_PERSISTENCE_RE.search(text)
    if match is None:
        raise BrokerError(f"{ctx.config}: missing persistence mode")
    return "on" if match.group(1).strip().lower() == "file" else "off"


def apply_hivemq(ctx: Context, mode: str) -> None:
    enabled = mode != "off"
    template = ctx.config.parent / ("config.file.xml" if enabled else "config.in-memory.xml")
    if not template.exists():
        raise BrokerError(f"{template}: file not found")
    write_text(ctx.config, read_text(template))
    result = subprocess.run(["sudo", "-n", "chown", "hivemq:hivemq", str(ctx.config)],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise BrokerError(f"{ctx.config}: cannot set owner hivemq:hivemq; {_reason(result)}")
    hive_root = ctx.config.parent.parent if ctx.config.parent.name == "conf" else ctx.config.parent
    wipe_dir_contents(hive_root / "data")


# --- XMQ ---

XMQ_CONFIG = ("/usr/local/etc/xmq/xmq_server.conf" if platform.system() == "FreeBSD"
              else "/etc/xmq/xmq_server.conf")
XMQ_API = "https://127.0.0.1:18883"
XMQ_BENCH_CONNECTIONS = 2
XMQ_BENCH_QUEUED_WRITES = 1000
XMQ_BACKEND_SCHEMES = ("redis", "rediss", "postgresql", "postgres", "mysql", "mariadb", "sqlite3", "sqlite")


def parse_backend_uri(value: str) -> tuple[str, str]:
    """Return (scheme, uri), where 'none' disables persistence.

    Only the scheme is named in errors: a URI may carry a password, and this script is run over
    ssh by the harness, so its messages must not echo the argument.
    """
    text = value.strip()
    if not text:
        raise BrokerError("backend URI is empty; use none or a redis://, rediss://, postgresql://, "
                          "mysql:// or sqlite3:// URI")
    if text.lower() in ("none", "off"):
        return "none", ""
    scheme = urllib.parse.urlparse(text).scheme.lower()
    if not scheme:
        raise BrokerError("backend URI has no scheme; use none or a redis://, rediss://, postgresql://, "
                          "mysql:// or sqlite3:// URI")
    if scheme not in XMQ_BACKEND_SCHEMES:
        raise BrokerError(f"backend URI scheme '{scheme}' is not supported; "
                          "use none, redis, rediss, postgresql, mysql or sqlite3")
    parsed = urllib.parse.urlparse(text)
    if scheme in ("sqlite3", "sqlite"):
        if not (parsed.path or parsed.netloc):
            raise BrokerError("sqlite3 backend URI needs a database path")
    elif not parsed.hostname:
        raise BrokerError(f"{scheme} backend URI needs a server host")
    return scheme, text


def _xmq_json(path: Path) -> dict:
    text = read_text(path)
    try:
        value = json.loads(text)
    except json.JSONDecodeError as error:
        raise BrokerError(f"{path}: invalid JSON: {error}") from None
    if not isinstance(value, dict):
        raise BrokerError(f"{path}: expected a JSON object")
    return value


def _xmq_persistence_mode(persistence: dict) -> str:
    if not bool(persistence.get("enabled", False)):
        return "off"
    return "durable" if bool(persistence.get("ack_after_store", False)) else "on"


def _xmq_file_state(config: dict) -> Optional[str]:
    persistence = config.get("persistence")
    if isinstance(persistence, dict) and isinstance(persistence.get("enabled"), bool):
        return _xmq_persistence_mode(persistence)
    return None


def _xmq_check_result(response: dict, path: str) -> None:
    result = response.get("result")
    if isinstance(result, dict) and result.get("success") is False:
        description = result.get("description") or "request failed"
        raise BrokerError(f"{XMQ_API}{path}: {description}")


def _xmq_http(path: str, payload: dict, token: Optional[str] = None) -> dict:
    url = XMQ_API + path
    headers = {"Content-Type": "application/json"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    request = urllib.request.Request(
        url, data=json.dumps(payload).encode("utf-8"), headers=headers, method="POST")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    try:
        with urllib.request.urlopen(request, context=context, timeout=10) as response:
            raw = response.read()
    except urllib.error.HTTPError as error:
        raise BrokerError(f"{url}: HTTP {error.code} {error.reason}") from None
    except (urllib.error.URLError, OSError, TimeoutError) as error:
        reason = getattr(error, "reason", error)
        raise BrokerError(f"{url}: {reason}") from None
    try:
        value = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise BrokerError(f"{url}: invalid JSON response: {error}") from None
    if not isinstance(value, dict):
        raise BrokerError(f"{url}: expected a JSON object")
    return value


def _xmq_admin_password() -> str:
    password = os.environ.get("XMQ_ADMIN_PASSWORD", "")
    if not password:
        raise BrokerError("persistence is stored in the node database; XMQ_ADMIN_PASSWORD is not set")
    return password


def _xmq_rest_persistence() -> tuple[dict, str]:
    user = os.environ.get("XMQ_ADMIN_USER", "admin")
    login = _xmq_http("/Login", {"username": user, "password": _xmq_admin_password()})
    _xmq_check_result(login, "/Login")
    token = login.get("token")
    if not isinstance(token, str) or not token:
        raise BrokerError(f"{XMQ_API}/Login: returned no token")
    response = _xmq_http("/PersistenceControl", {"action": "get"}, token)
    _xmq_check_result(response, "/PersistenceControl")
    persistence = response.get("persistence")
    if not isinstance(persistence, dict):
        raise BrokerError(f"{XMQ_API}/PersistenceControl: returned no persistence section")
    return persistence, token


def _xmq_modified_persistence(persistence: dict, mode: str,
                              backend: Optional[tuple[str, str]] = None) -> dict:
    modified = dict(persistence)
    if mode == "durable":
        modified["enabled"] = True
        modified["clean_start"] = False
        modified["max_redis_connections"] = XMQ_BENCH_CONNECTIONS
        modified["max_queued_writes"] = 0
        modified["ack_after_store"] = True
    elif mode == "on":
        modified["enabled"] = True
        modified["clean_start"] = True
        modified["max_redis_connections"] = XMQ_BENCH_CONNECTIONS
        modified["max_queued_writes"] = XMQ_BENCH_QUEUED_WRITES
        modified["ack_after_store"] = False
    else:
        modified["enabled"] = False
        modified["ack_after_store"] = False
    if backend is not None:
        scheme, uri = backend
        if scheme == "none":
            return modified
        # A build that answers with persistence.uri takes the generic key; the alias stays
        # empty so the broker never sees two URIs at once. Older builds only know redis_uri.
        if "uri" in persistence:
            modified["uri"] = uri
            modified["redis_uri"] = ""
        else:
            if scheme != "redis":
                raise BrokerError(f"this XMQ build has no persistence.uri; the {scheme} backend "
                                  "requires the 1.2.4 storage-backend configuration")
            modified["redis_uri"] = uri
    return modified


def _xmq_backend_key(persistence: dict) -> str:
    return "uri" if "uri" in persistence else "redis_uri"


def _xmq_verify_backend(persistence: dict, backend: Optional[tuple[str, str]],
                        key: Optional[str] = None) -> None:
    if backend is None or backend[0] == "none":
        return
    expected_key = key or _xmq_backend_key(persistence)
    if expected_key not in persistence:
        # The build accepted the URI but does not echo that field; there is nothing to compare.
        return
    if not str(persistence.get(expected_key, "")):
        raise BrokerError(f"persistence.{expected_key} is empty after applying the backend URI")


def read_xmq(ctx: Context, for_status: bool = False) -> str:
    config = _xmq_json(ctx.config)
    state = _xmq_file_state(config)
    if state is not None:
        return state
    if for_status:
        try:
            if os.environ.get("XMQ_ADMIN_PASSWORD") and ctx.active_units:
                persistence, _ = _xmq_rest_persistence()
                return _xmq_persistence_mode(persistence)
        except BrokerError:
            pass
        lastgood = Path(str(ctx.config) + ".lastgood")
        try:
            previous = _xmq_json(lastgood)
            previous_state = _xmq_file_state(previous)
            if previous_state is not None:
                return previous_state
        except BrokerError:
            pass
        return "off"
    _xmq_admin_password()
    if not ctx.active_units:
        raise BrokerError(f"{ctx.config}: persistence is in the node database and the broker is not running")
    persistence, _ = _xmq_rest_persistence()
    return _xmq_persistence_mode(persistence)


def apply_xmq(ctx: Context, mode: str, backend: Optional[tuple[str, str]] = None) -> None:
    config = _xmq_json(ctx.config)
    persistence = config.get("persistence")
    if not isinstance(persistence, dict):
        persistence = {}
    config["persistence"] = _xmq_modified_persistence(persistence, mode, backend)
    write_text(ctx.config, json.dumps(config, indent=2) + "\n")


def _wait_for_xmq_apply(token: str, response: dict, timeout: float = 120.0) -> dict:
    deadline = time.monotonic() + timeout
    while response.get("pending") is True and time.monotonic() < deadline:
        time.sleep(0.5)
        response = _xmq_http("/PersistenceControl", {"action": "get"}, token)
        _xmq_check_result(response, "/PersistenceControl")
    if response.get("pending") is True:
        raise BrokerError(f"{XMQ_API}/PersistenceControl: apply did not complete within {int(timeout)} seconds")
    message = response.get("message")
    if isinstance(message, str) and message.startswith("Persistence mode was not applied"):
        raise BrokerError(f"{XMQ_API}/PersistenceControl: {message}")
    return response


def apply_xmq_database(ctx: Context, mode: str,
                       backend: Optional[tuple[str, str]] = None) -> None:
    persistence, token = _xmq_rest_persistence()
    current = _xmq_persistence_mode(persistence)
    backend_key = _xmq_backend_key(persistence)
    modified = _xmq_modified_persistence(persistence, mode, backend)
    if mode == "durable" or current == "durable":
        # Transitioning to or from durable requires apply: it configures Redis AOF and
        # restarts MQTT safely. set is refused while ack_after_store is set on either side.
        response = _xmq_http("/PersistenceControl", {"action": "apply", "persistence": modified}, token)
        _xmq_check_result(response, "/PersistenceControl")
        _wait_for_xmq_apply(token, response)
    else:
        response = _xmq_http("/PersistenceControl", {"action": "set", "persistence": modified}, token)
        _xmq_check_result(response, "/PersistenceControl")
    service_action("restart", ctx.active_units)
    wait_for_services(ctx.active_units)
    actual_persistence = _xmq_rest_persistence()[0]
    actual = _xmq_persistence_mode(actual_persistence)
    if actual != mode:
        raise BrokerError(
            f"{ctx.config}: persistence is {actual}, asked for {mode} - the broker overwrote it")
    _xmq_verify_backend(actual_persistence, backend, backend_key)


def apply_xmq_backend(ctx: Context, mode: str, backend: tuple[str, str],
                      force_restart: bool = False) -> None:
    """Apply a backend URI through whichever XMQ configuration path this node uses."""
    scheme, uri = backend
    config_persistence = _xmq_json(ctx.config).get("persistence", {})
    if _xmq_file_state(config_persistence) is not None:
        key = _xmq_backend_key(config_persistence)
        if _xmq_persistence_mode(config_persistence) == mode and str(config_persistence.get(key, "")) == uri:
            if force_restart and ctx.active_units:
                service_action("restart", ctx.active_units)
                wait_for_services(ctx.active_units)
            return
    if _xmq_file_state(_xmq_json(ctx.config)) is None:
        apply_xmq_database(ctx, mode, backend)
        return
    key = _xmq_backend_key(config_persistence)
    running = bool(ctx.active_units)
    if running:
        service_action("stop", ctx.active_units)
    apply_xmq(ctx, mode, backend)
    if running:
        service_action("restart", ctx.active_units)
        wait_for_services(ctx.active_units)
    actual = read_xmq(ctx)
    if actual != mode:
        raise BrokerError(f"{ctx.config}: persistence is {actual}, asked for {mode}")
    _xmq_verify_backend(_xmq_json(ctx.config).get("persistence", {}), backend, key)


# --- Registry ---

@dataclass(frozen=True)
class Adapter:
    key: str
    display: str
    aliases: tuple[str, ...]
    default_config: str
    units: tuple[str, ...]
    read_state: Callable[[Context], str]
    apply_state: Callable[[Context, str], None]
    status_reader: Optional[Callable[[Context], str]] = None
    # The journal phrase the broker prints once its MQTT listeners are bound; a Type=simple
    # unit is active long before that, and the run's probe connects the moment this script
    # returns. Empty means no phrase is known: the unit state alone is the signal.
    ready_phrases: tuple[str, ...] = ()


ADAPTERS = (
    Adapter(
        "xmq", "XMQ", ("xmq",), XMQ_CONFIG, ("xmq_server",),
        read_xmq, apply_xmq, lambda ctx: read_xmq(ctx, for_status=True),
        ("Server started.",)),
    Adapter(
        "mosquitto", "Mosquitto", ("mosquitto",), MOSQUITTO_CONFIG, ("mosquitto",),
        read_mosquitto, apply_mosquitto),
    Adapter(
        "flashmq", "FlashMQ", ("flashmq",), "/etc/flashmq/flashmq.conf", ("flashmq",),
        read_flashmq, apply_flashmq),
    Adapter(
        "hivemq", "HiveMQ", ("hivemq", "hivemq-ce", "hivemq_ce", "hivemq ce"),
        "/opt/hivemq-ce-*/conf/config.xml", ("hivemq", "hivemq-bench"),
        read_hivemq, apply_hivemq, None,
        ("Started HiveMQ",)),
    Adapter(
        "emqx", "EMQX", ("emqx",), "/etc/emqx/emqx.conf", ("emqx",),
        read_emqx, apply_emqx, None,
        ("is running now!",)),
)

BY_ALIAS = {alias: adapter for adapter in ADAPTERS for alias in adapter.aliases}
KNOWN_BROKERS = ", ".join(adapter.display for adapter in ADAPTERS)


def resolve_adapter(name: str) -> Optional[Adapter]:
    return BY_ALIAS.get(name.strip().lower())


def resolve_config(adapter: Adapter, override: Optional[str]) -> Path:
    if override:
        return Path(override)
    if adapter.key != "hivemq":
        return Path(adapter.default_config)
    roots = sorted(Path("/opt").glob("hivemq-ce-*"))
    for root in reversed(roots):
        candidate = root / "conf" / "config.xml"
        if candidate.exists():
            return candidate
    raise BrokerError(f"HiveMQ config not found: {adapter.default_config}")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog=os.path.basename(sys.argv[0]),
        usage="%(prog)s <broker> [off|on|durable] [--backend-uri URI|none] "
              "[--force-restart] [--config PATH] [--service NAME] [--status]",
        description="Switch broker persistence mode, and on XMQ select its storage backend URI.")
    parser.add_argument("broker", help="Broker name: " + KNOWN_BROKERS)
    parser.add_argument("mode", nargs="?", choices=("off", "on", "durable"),
                        help="Persistence mode to apply (off, on, durable)")
    parser.add_argument("--backend-uri", metavar="URI",
                        help="XMQ storage URI: redis://, rediss://, postgresql://, mysql://, sqlite3://, "
                             "or none to disable persistence")
    parser.add_argument("--force-restart", action="store_true",
                        help="Restart a running broker even when the mode is unchanged")
    parser.add_argument("--config", metavar="PATH", help="Broker configuration file")
    parser.add_argument("--service", metavar="NAME",
                        help="Service name (systemd unit on Linux, rc script on FreeBSD)")
    parser.add_argument("--status", action="store_true",
                        help="Print the current mode (off, on or durable) and exit")
    return parser


def _active_units(units: list[str]) -> list[str]:
    return [unit for unit in units if service_is_active(unit)]


def _verify_state(ctx: Context, adapter: Adapter, mode: str) -> None:
    actual = adapter.read_state(ctx)
    if actual != mode:
        raise BrokerError(
            f"{ctx.config}: persistence is {actual}, asked for {mode} - "
            "the broker overwrote it")


def main(argv: Optional[list[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.status and (args.mode is not None or args.backend_uri is not None):
        parser.error("--status cannot be combined with a mode or --backend-uri")
    if not args.status and args.mode is None and args.backend_uri is None:
        parser.error("say off, on, durable, --backend-uri URI, or --status")

    backend: Optional[tuple[str, str]] = None
    requested = args.mode
    backend_value = args.backend_uri.strip().lower() if args.backend_uri is not None else None
    if args.mode == "off" and backend_value not in (None, "none", "off"):
        parser.error("--backend-uri needs an enabled mode; do not pass off")

    adapter = resolve_adapter(args.broker)
    if adapter is None:
        print(f"broker '{args.broker}' is not supported for persistence/restart control; "
              f"supported brokers: {KNOWN_BROKERS}", file=sys.stderr)
        return 2

    try:
        config = resolve_config(adapter, args.config)
        units = [args.service] if args.service else list(adapter.units)
        active_units = _active_units(units) if platform.system() in ("Linux", "FreeBSD") else []
        ctx = Context(adapter.key, adapter.display, config, units, active_units)
        # Readiness is judged on the one unit that was actually restarted; both restart sites
        # below are guarded by active_units, so an empty list never reaches wait_for_ready.
        ready_unit = active_units[0] if active_units else ""

        if args.status:
            reader = adapter.status_reader or adapter.read_state
            print(reader(ctx))
            return 0

        if args.backend_uri is not None:
            if adapter.key != "xmq":
                print(f"{adapter.display}: --backend-uri is only supported by XMQ", file=sys.stderr)
                return 1
            backend = parse_backend_uri(args.backend_uri)
            scheme = backend[0]
            if scheme == "none":
                if args.mode not in (None, "off"):
                    parser.error("--backend-uri none means off; do not also pass another mode")
                requested = "off"
            else:
                requested = args.mode or "on"
                if requested == "durable" and scheme not in ("redis", "rediss"):
                    parser.error("durable mode is Redis-only; use on for a SQL backend")

        if backend is not None and backend[0] != "none":
            apply_xmq_backend(ctx, requested, backend, args.force_restart)
            return 0

        if adapter.key != "xmq" and requested == "durable":
            # The other adapters have one persistent state; durable is their strongest mode.
            requested = "on"
        current = adapter.read_state(ctx)

        if current == requested:
            if args.force_restart and active_units:
                since = time.strftime("%Y-%m-%d %H:%M:%S")
                service_action("restart", active_units)
                wait_for_services(active_units)
                wait_for_ready(ready_unit, adapter.ready_phrases, since=since)
            return 0

        if adapter.key == "xmq" and _xmq_file_state(_xmq_json(config)) is None:
            apply_xmq_database(ctx, requested)
            return 0

        running = bool(active_units)
        if running:
            service_action("stop", active_units)
        adapter.apply_state(ctx, requested)
        if running:
            since = time.strftime("%Y-%m-%d %H:%M:%S")
            service_action("restart", active_units)
            wait_for_services(active_units)
            wait_for_ready(ready_unit, adapter.ready_phrases, since=since)
        _verify_state(ctx, adapter, requested)
        return 0
    except BrokerError as error:
        print(f"{adapter.display}: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
