#!/usr/bin/env python3
"""Switch a broker's persistence mode on or off, locally on the broker host."""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
import socket
import ssl
import subprocess
import sys
import time
import urllib.error
import urllib.request
from dataclasses import dataclass
from pathlib import Path
from typing import Callable, Optional


class BrokerError(Exception):
    """A runtime failure with a message naming the object and the reason."""


@dataclass
class Context:
    key: str
    display: str
    config: Path
    units: list[str]
    port: int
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


def service_is_active(unit: str) -> bool:
    if platform.system() != "Linux":
        raise BrokerError(f"service control is not implemented on {platform.system()}")
    result = subprocess.run(["systemctl", "is-active", "--quiet", unit],
                            capture_output=True)
    return result.returncode == 0


def service_action(action: str, units: list[str]) -> None:
    if platform.system() != "Linux":
        raise BrokerError(f"service control is not implemented on {platform.system()}")
    for unit in units:
        result = subprocess.run(["sudo", "-n", "systemctl", action, unit],
                                capture_output=True, text=True)
        if result.returncode != 0:
            raise BrokerError(f"service {unit}: systemctl {action} failed; {_reason(result)}")


def wait_for_port(port: int, timeout: float = 60.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1.0):
                return
        except OSError:
            time.sleep(0.5)
    raise BrokerError(f"port {port}: did not accept connections within {int(timeout)} seconds")


# --- FlashMQ ---

FLASHMQ_STORAGE_DEFAULT = "/var/lib/flashmq"
FLASHMQ_STORAGE_RE = re.compile(r"(?m)^\s*storage_dir\s+(\S+)\s*$")


def _flashmq_storage(text: str) -> Optional[Path]:
    match = FLASHMQ_STORAGE_RE.search(text)
    return Path(match.group(1)) if match else None


def read_flashmq(ctx: Context) -> bool:
    return _flashmq_storage(read_text(ctx.config)) is not None


def apply_flashmq(ctx: Context, enabled: bool) -> None:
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


def read_mosquitto(ctx: Context) -> bool:
    if not ctx.config.exists():
        return False
    text = read_text(ctx.config)
    return any(re.match(r"^\s*persistence\s+true\s*$", line) for line in text.splitlines())


def apply_mosquitto(ctx: Context, enabled: bool) -> None:
    if enabled:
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


def read_emqx(ctx: Context) -> bool:
    text = read_text(ctx.config)
    for match in EMQX_BLOCK_RE.finditer(text):
        if EMQX_ENABLE_RE.search(match.group(0)):
            return True
    return False


def apply_emqx(ctx: Context, enabled: bool) -> None:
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


def read_hivemq(ctx: Context) -> bool:
    text = read_text(ctx.config)
    match = HIVE_PERSISTENCE_RE.search(text)
    if match is None:
        raise BrokerError(f"{ctx.config}: missing persistence mode")
    return match.group(1).strip().lower() == "file"


def apply_hivemq(ctx: Context, enabled: bool) -> None:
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

XMQ_CONFIG = "/etc/xmq/xmq_server.conf"
XMQ_API = "https://127.0.0.1:18883"
XMQ_BENCH_CONNECTIONS = 2
XMQ_BENCH_QUEUED_WRITES = 1000


def _xmq_json(path: Path) -> dict:
    text = read_text(path)
    try:
        value = json.loads(text)
    except json.JSONDecodeError as error:
        raise BrokerError(f"{path}: invalid JSON: {error}") from None
    if not isinstance(value, dict):
        raise BrokerError(f"{path}: expected a JSON object")
    return value


def _xmq_file_state(config: dict) -> Optional[bool]:
    persistence = config.get("persistence")
    if isinstance(persistence, dict) and isinstance(persistence.get("enabled"), bool):
        return persistence["enabled"]
    return None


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
    token = login.get("token")
    if not isinstance(token, str) or not token:
        raise BrokerError(f"{XMQ_API}/Login: returned no token")
    response = _xmq_http("/PersistenceControl", {"action": "get"}, token)
    persistence = response.get("persistence")
    if not isinstance(persistence, dict):
        raise BrokerError(f"{XMQ_API}/PersistenceControl: returned no persistence section")
    return persistence, token


def _xmq_modified_persistence(persistence: dict, enabled: bool) -> dict:
    modified = dict(persistence)
    if enabled:
        modified["enabled"] = True
        modified["clean_start"] = True
        modified["max_redis_connections"] = XMQ_BENCH_CONNECTIONS
        modified["max_queued_writes"] = XMQ_BENCH_QUEUED_WRITES
    else:
        modified["enabled"] = False
    return modified


def read_xmq(ctx: Context, for_status: bool = False) -> bool:
    config = _xmq_json(ctx.config)
    state = _xmq_file_state(config)
    if state is not None:
        return state
    if for_status:
        try:
            if os.environ.get("XMQ_ADMIN_PASSWORD") and ctx.active_units:
                persistence, _ = _xmq_rest_persistence()
                return bool(persistence.get("enabled", False))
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
        return False
    _xmq_admin_password()
    if not ctx.active_units:
        raise BrokerError(f"{ctx.config}: persistence is in the node database and the broker is not running")
    persistence, _ = _xmq_rest_persistence()
    return bool(persistence.get("enabled", False))


def apply_xmq(ctx: Context, enabled: bool) -> None:
    config = _xmq_json(ctx.config)
    persistence = config.get("persistence")
    if not isinstance(persistence, dict):
        persistence = {}
    if enabled:
        persistence["enabled"] = True
        persistence["clean_start"] = True
        persistence["max_redis_connections"] = XMQ_BENCH_CONNECTIONS
        persistence["max_queued_writes"] = XMQ_BENCH_QUEUED_WRITES
    else:
        persistence["enabled"] = False
    config["persistence"] = persistence
    write_text(ctx.config, json.dumps(config, indent=2) + "\n")


def apply_xmq_database(ctx: Context, enabled: bool) -> None:
    persistence, token = _xmq_rest_persistence()
    modified = _xmq_modified_persistence(persistence, enabled)
    _xmq_http("/PersistenceControl", {"action": "set", "persistence": modified}, token)
    service_action("stop", ctx.active_units)
    service_action("start", ctx.active_units)
    wait_for_port(ctx.port)
    after, _ = _xmq_rest_persistence()
    if bool(after.get("enabled", False)) != enabled:
        raise BrokerError(
            f"{ctx.config}: persistence is {'on' if after.get('enabled') else 'off'}, "
            f"asked for {'on' if enabled else 'off'} - the broker overwrote it")


# --- Registry ---

@dataclass(frozen=True)
class Adapter:
    key: str
    display: str
    aliases: tuple[str, ...]
    default_config: str
    units: tuple[str, ...]
    default_port: int
    read_state: Callable[[Context], bool]
    apply_state: Callable[[Context, bool], None]
    status_reader: Optional[Callable[[Context], bool]] = None


ADAPTERS = (
    Adapter(
        "xmq", "XMQ", ("xmq",), XMQ_CONFIG, ("xmq_server",), 1883,
        read_xmq, apply_xmq, lambda ctx: read_xmq(ctx, for_status=True)),
    Adapter(
        "mosquitto", "Mosquitto", ("mosquitto",), MOSQUITTO_CONFIG, ("mosquitto",), 1883,
        read_mosquitto, apply_mosquitto),
    Adapter(
        "flashmq", "FlashMQ", ("flashmq",), "/etc/flashmq/flashmq.conf", ("flashmq",), 1885,
        read_flashmq, apply_flashmq),
    Adapter(
        "hivemq", "HiveMQ", ("hivemq", "hivemq-ce", "hivemq_ce"),
        "/opt/hivemq-ce-*/conf/config.xml", ("hivemq", "hivemq-bench"), 1883,
        read_hivemq, apply_hivemq),
    Adapter(
        "emqx", "EMQX", ("emqx",), "/etc/emqx/emqx.conf", ("emqx",), 1883,
        read_emqx, apply_emqx),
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
        usage="%(prog)s <broker> <on|off> [--force-restart] [--config PATH] "
              "[--service NAME] [--port N] [--status]",
        description="Switch broker persistence on or off on the broker host.")
    parser.add_argument("broker", help="Broker name: " + KNOWN_BROKERS)
    parser.add_argument("mode", nargs="?", choices=("on", "off"), help="Persistence mode to apply")
    parser.add_argument("--force-restart", action="store_true",
                        help="Restart a running broker even when the mode is unchanged")
    parser.add_argument("--config", metavar="PATH", help="Broker configuration file")
    parser.add_argument("--service", metavar="NAME", help="Systemd unit name")
    parser.add_argument("--port", type=int, metavar="N", help="Port to wait for after start")
    parser.add_argument("--status", action="store_true",
                        help="Print the current mode (on or off) and exit")
    return parser


def _active_units(units: list[str]) -> list[str]:
    return [unit for unit in units if service_is_active(unit)]


def _verify_state(ctx: Context, adapter: Adapter, enabled: bool) -> None:
    actual = adapter.read_state(ctx)
    if actual != enabled:
        requested = "on" if enabled else "off"
        actual_text = "on" if actual else "off"
        raise BrokerError(
            f"{ctx.config}: persistence is {actual_text}, asked for {requested} - "
            "the broker overwrote it")


def main(argv: Optional[list[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if not args.status and args.mode is None:
        parser.error("say on, off, or --status")

    adapter = resolve_adapter(args.broker)
    if adapter is None:
        print(f"Unknown broker '{args.broker}'; known brokers: {KNOWN_BROKERS}", file=sys.stderr)
        return 2

    try:
        config = resolve_config(adapter, args.config)
        units = [args.service] if args.service else list(adapter.units)
        port = args.port if args.port is not None else adapter.default_port
        if port <= 0:
            raise BrokerError(f"port {port}: must be a positive port number")
        active_units = _active_units(units) if platform.system() == "Linux" else []
        ctx = Context(adapter.key, adapter.display, config, units, port, active_units)

        if args.status:
            reader = adapter.status_reader or adapter.read_state
            print("on" if reader(ctx) else "off")
            return 0

        enabled = args.mode == "on"
        current = adapter.read_state(ctx)

        if current == enabled:
            if args.force_restart and active_units:
                service_action("stop", active_units)
                service_action("start", active_units)
                wait_for_port(port)
                _verify_state(ctx, adapter, enabled)
            return 0

        if adapter.key == "xmq" and _xmq_file_state(_xmq_json(config)) is None:
            apply_xmq_database(ctx, enabled)
            _verify_state(ctx, adapter, enabled)
            return 0

        running = bool(active_units)
        if running:
            service_action("stop", active_units)
        adapter.apply_state(ctx, enabled)
        if running:
            service_action("start", active_units)
            wait_for_port(port)
        _verify_state(ctx, adapter, enabled)
        return 0
    except BrokerError as error:
        print(f"{adapter.display}: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
