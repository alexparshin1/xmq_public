#!/usr/bin/env python3
"""Find the process a broker name refers to, for CPU and RSS monitoring.

A broker's name is not necessarily its process name: XMQ is xmq_server, HiveMQ
is a java process whose command line carries hivemq.jar, LavinMQ is lavinmq,
and EMQX is beam.smp.  Instead of relying on one pgrep pattern, try several
independent signals, strongest first:

  explicit   --process NAME (or a numeric PID)
  port       the process listening on the broker's MQTT port (ss, sudo fallback)
  systemd    MainPID of a matching active systemd service
  comm       exact process name from the broker profile
  cmdline    executable path or command line carrying a broker token
  scan       generic broker-name token in executable path or command line

The command is pure standard-library Python so the same file can be sent over
ssh and run on the broker host without installing anything there:

  ssh host 'python3 - --broker EMQX --port 1883' < broker_process.py

Output is one line per field: pid=..., name=..., method=...  Exit status is 0
when a process was found, 1 otherwise.  --pid-only prints just the PID.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import subprocess
import sys

PROFILES = {
    "xmq": {
        "aliases": ("xmq",),
        "exact_processes": ("xmq_server", "xmq_server_core"),
        "ambiguous_processes": (),
        "tokens": ("xmq_server", "xmqserver"),
        "unit_tokens": ("xmq",),
        "units": ("xmq_server.service", "xmq.service"),
    },
    "hivemq": {
        "aliases": ("hivemq",),
        "exact_processes": (),
        "ambiguous_processes": ("java",),
        "tokens": ("hivemq", "hivemq.jar", "com.hivemq"),
        "unit_tokens": ("hivemq",),
        "units": ("hivemq.service", "hivemq-bench.service", "hivemq-ce.service"),
    },
    "lavinmq": {
        "aliases": ("lavinmq", "lavin-mq"),
        "exact_processes": ("lavinmq", "lavinmq_server", "lavinmq-server"),
        "ambiguous_processes": (),
        "tokens": ("lavinmq", "lavin-mq"),
        "unit_tokens": ("lavinmq",),
        "units": ("lavinmq.service", "lavinmq-server.service"),
    },
    "emqx": {
        "aliases": ("emqx",),
        "exact_processes": (),
        "ambiguous_processes": ("beam.smp",),
        "tokens": ("emqx",),
        "unit_tokens": ("emqx",),
        "units": ("emqx.service",),
    },
    "mosquitto": {
        "aliases": ("mosquitto",),
        "exact_processes": ("mosquitto",),
        "ambiguous_processes": (),
        "tokens": ("mosquitto",),
        "unit_tokens": ("mosquitto",),
        "units": ("mosquitto.service",),
    },
    "flashmq": {
        "aliases": ("flashmq",),
        "exact_processes": ("flashmq",),
        "ambiguous_processes": (),
        "tokens": ("flashmq",),
        "unit_tokens": ("flashmq",),
        "units": ("flashmq.service",),
    },
    "nanomq": {
        "aliases": ("nanomq",),
        "exact_processes": ("nanomq",),
        "ambiguous_processes": (),
        "tokens": ("nanomq",),
        "unit_tokens": ("nanomq",),
        "units": ("nanomq.service",),
    },
}

GENERIC_BROKER_WORDS = {"broker", "server", "service", "ce", "community", "enterprise", "mq"}
IGNORED_HELPER_COMMS = {
    "sh", "bash", "dash", "zsh", "ssh", "sshd", "sudo", "systemctl",
    "journalctl", "pgrep", "pkill", "ps", "grep", "tail", "less",
    "vim", "nano", "tmux", "screen", "python", "python3", "perl", "ruby",
}


def normalize(text: str) -> str:
    return re.sub(r"[^a-z0-9]", "", text.lower())


def profile_for(broker: str):
    key = normalize(broker)
    if not key:
        return None
    matches = []
    for profile in PROFILES.values():
        for alias in profile["aliases"]:
            normalized = normalize(alias)
            if key == normalized or key.startswith(normalized):
                matches.append((len(normalized), profile))
                break
    if not matches:
        return None
    matches.sort(key=lambda item: item[0], reverse=True)
    return matches[0][1]


def broker_tokens(broker: str, profile) -> list[str]:
    if profile is not None:
        return list(profile["tokens"])
    tokens: list[str] = []
    for word in re.findall(r"[A-Za-z0-9][A-Za-z0-9_.-]*", broker.lower()):
        if len(word) >= 3 and word not in GENERIC_BROKER_WORDS:
            tokens.append(word)
    whole = normalize(broker)
    if len(whole) >= 3 and whole not in tokens and whole not in GENERIC_BROKER_WORDS:
        tokens.append(whole)
    return tokens


def read_text(path: str) -> str:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as source:
            return source.read()
    except OSError:
        return ""


def read_proc(pid: int):
    if pid <= 0:
        return None
    base = f"/proc/{pid}"
    comm = read_text(base + "/comm").strip()
    if not comm:
        return None
    stat = read_text(base + "/stat")
    closing = stat.rfind(")")
    if closing == -1:
        return None
    fields = stat[closing + 2:].split()
    if not fields or fields[0] in ("Z", "X"):
        return None
    try:
        with open(base + "/cmdline", "rb") as source:
            raw = source.read()
        cmdline = [part.decode("utf-8", "replace") for part in raw.split(b"\0") if part]
    except OSError:
        cmdline = []
    try:
        exe = os.readlink(base + "/exe")
    except OSError:
        exe = cmdline[0] if cmdline else ""
    return {"pid": pid, "comm": comm, "cmdline": cmdline, "exe": exe}


def self_and_ancestors() -> set[int]:
    pids: set[int] = set()
    pid = os.getpid()
    for _ in range(32):
        if pid <= 1 or pid in pids:
            break
        pids.add(pid)
        status = read_text(f"/proc/{pid}/status")
        match = re.search(r"^PPid:\s+(\d+)", status, re.M)
        if not match:
            break
        pid = int(match.group(1))
    return pids


def all_processes() -> list[dict]:
    skip = self_and_ancestors()
    result = []
    try:
        entries = os.listdir("/proc")
    except OSError:
        return result
    for entry in sorted(entries, key=lambda value: int(value) if value.isdigit() else 0):
        if not entry.isdigit():
            continue
        pid = int(entry)
        if pid in skip:
            continue
        info = read_proc(pid)
        if info is not None:
            result.append(info)
    return result


def token_score(info: dict, tokens: list[str]) -> int:
    if not tokens:
        return 0
    comm = info["comm"].lower()
    exe_name = os.path.basename(info["exe"]).lower()
    argv0 = os.path.basename(info["cmdline"][0]).lower() if info["cmdline"] else ""
    cmdline = " ".join(info["cmdline"]).lower()
    best = 0
    for token in tokens:
        token = token.lower()
        if token in comm or token in exe_name or token in argv0:
            best = max(best, 2)
        elif token in cmdline:
            best = max(best, 1)
    return best


def matches_profile(info: dict, profile, tokens: list[str]) -> bool:
    if profile is None:
        return token_score(info, tokens) > 0
    comm = info["comm"].lower()
    if comm in profile["exact_processes"]:
        return True
    if comm in profile["ambiguous_processes"]:
        return token_score(info, tokens) > 0
    return token_score(info, tokens) > 0


def find_explicit(process: str, profile, tokens: list[str]):
    value = process.strip()
    if not value:
        return None
    if value.isdigit():
        info = read_proc(int(value))
        return (info, "explicit:pid") if info else None
    name = value.lower()
    matches = []
    for info in all_processes():
        comm = info["comm"].lower()
        exe_name = os.path.basename(info["exe"]).lower()
        argv0 = os.path.basename(info["cmdline"][0]).lower() if info["cmdline"] else ""
        if name == comm or name == exe_name or name == argv0:
            score = token_score(info, tokens)
            matches.append((score, info))
    if not matches:
        # A hint may be a path or a substring of the command line rather than a comm.
        for info in all_processes():
            if info["comm"].lower() in IGNORED_HELPER_COMMS:
                continue
            if name in os.path.basename(info["exe"]).lower() or name in " ".join(info["cmdline"]).lower():
                matches.append((token_score(info, tokens), info))
    if not matches:
        return None
    matches.sort(key=lambda item: (-item[0], item[1]["pid"]))
    return matches[0][1], "explicit:" + value


def listening_pids(ports: list[int]) -> list[int]:
    pids: list[int] = []
    outputs = []
    for command in (["ss", "-ltnp"], ["sudo", "-n", "ss", "-ltnp"]):
        try:
            result = subprocess.run(command, capture_output=True, text=True, timeout=3)
        except (OSError, subprocess.TimeoutExpired):
            continue
        if result.returncode == 0 and result.stdout:
            outputs.append(result.stdout)
            if re.search(r"\bpid=\d+", result.stdout):
                break
    for output in outputs:
        for line in output.splitlines():
            fields = line.split()
            if len(fields) < 4:
                continue
            local = fields[3]
            if not any(local.endswith(f":{port}") for port in ports):
                continue
            for match in re.finditer(r"\bpid=(\d+)", line):
                pid = int(match.group(1))
                if pid not in pids:
                    pids.append(pid)
    return pids


def find_by_port(ports: list[int], profile, tokens: list[str]):
    for pid in listening_pids(ports):
        info = read_proc(pid)
        if info is None:
            continue
        if profile is None or matches_profile(info, profile, tokens):
            return info, f"port:{','.join(str(port) for port in ports)}"
    return None


def unit_name(value: str) -> str:
    value = value.strip()
    if value and "." not in value:
        return value + ".service"
    return value


def active_units() -> list[str]:
    try:
        result = subprocess.run(
            ["systemctl", "list-units", "--type=service", "--state=running",
             "--no-legend", "--plain", "--no-pager"],
            capture_output=True, text=True, timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return []
    units = []
    for line in result.stdout.splitlines():
        fields = line.split()
        if fields and fields[0].endswith(".service"):
            units.append(fields[0])
    return units


def find_by_systemd(unit: str, profile, tokens: list[str]):
    candidates: list[str] = []
    if unit:
        candidates.append(unit_name(unit))
    if profile is not None:
        candidates.extend(profile["units"])
    known = set(candidates)
    unit_tokens = list(profile["unit_tokens"]) if profile is not None else tokens
    for candidate in active_units():
        if candidate in known:
            continue
        normalized = normalize(candidate.rsplit(".", 1)[0])
        if any(normalize(token) and normalize(token) in normalized for token in unit_tokens):
            candidates.append(candidate)
    seen: set[str] = set()
    for candidate in candidates:
        if candidate in seen:
            continue
        seen.add(candidate)
        try:
            result = subprocess.run(
                ["systemctl", "show", "-p", "MainPID", "--value", candidate],
                capture_output=True, text=True, timeout=3)
        except (OSError, subprocess.TimeoutExpired):
            continue
        try:
            pid = int(result.stdout.strip() or "0")
        except ValueError:
            continue
        if pid <= 0:
            continue
        info = read_proc(pid)
        if info is None:
            continue
        if candidate in known and profile is not None and candidate in profile["units"]:
            return info, f"systemd:{candidate}"
        if matches_profile(info, profile, tokens):
            return info, f"systemd:{candidate}"
    return None


def find_by_comm(profile, tokens: list[str], explicit_process: str):
    if profile is None:
        names = [explicit_process.lower()] if explicit_process else []
    else:
        names = list(profile["exact_processes"])
        if explicit_process:
            names.append(explicit_process.lower())
    if not names:
        return None
    matches = []
    for info in all_processes():
        if info["comm"].lower() not in names:
            continue
        score = token_score(info, tokens)
        if profile is not None and info["comm"].lower() in profile["ambiguous_processes"] and score == 0:
            continue
        matches.append((score, info))
    if not matches:
        return None
    matches.sort(key=lambda item: (-item[0], item[1]["pid"]))
    return matches[0][1], "comm:" + matches[0][1]["comm"]


def find_by_command_line(profile, tokens: list[str]):
    if not tokens:
        return None
    matches = []
    for info in all_processes():
        if info["comm"].lower() in IGNORED_HELPER_COMMS:
            continue
        score = token_score(info, tokens)
        if score > 0:
            if profile is not None and not matches_profile(info, profile, tokens):
                continue
            matches.append((score, info))
    if not matches:
        return None
    matches.sort(key=lambda item: (-item[0], item[1]["pid"]))
    info = matches[0][1]
    return info, "cmdline:" + info["comm"]


def find_process(broker: str, ports: list[int], unit: str = "", process: str = ""):
    profile = profile_for(broker)
    tokens = broker_tokens(broker, profile)

    if process:
        found = find_explicit(process, profile, tokens)
        if found:
            return found

    found = find_by_port(ports, profile, tokens)
    if found:
        return found

    found = find_by_systemd(unit, profile, tokens)
    if found:
        return found

    found = find_by_comm(profile, tokens, process)
    if found:
        return found

    if profile is not None:
        found = find_by_command_line(profile, tokens)
        if found:
            return found

    # Last resort: a generic token from the broker name in executable/command line.
    if profile is None and tokens:
        matches = []
        for info in all_processes():
            if info["comm"].lower() in IGNORED_HELPER_COMMS:
                continue
            score = token_score(info, tokens)
            if score > 0:
                matches.append((score, info))
        if matches:
            matches.sort(key=lambda item: (-item[0], item[1]["pid"]))
            info = matches[0][1]
            return info, "scan:" + info["comm"]
    return None


def parse_ports(values: list[str]) -> list[int]:
    ports: list[int] = []
    for value in values:
        try:
            port = int(value)
        except ValueError:
            continue
        if 0 < port < 65536 and port not in ports:
            ports.append(port)
    return ports or [1883, 8883]


def format_result(info: dict, method: str, args) -> str:
    if args.pid_only:
        return str(info["pid"])
    if args.json:
        return json.dumps({"pid": info["pid"], "name": info["comm"], "method": method})
    return f"pid={info['pid']}\nname={info['comm']}\nmethod={method}\n"


def resolve_remote(host: str, broker: str, port: int = 1883, process: str = "",
                   unit: str = "", timeout: int = 10):
    """Run this script on host over ssh and return {pid, name, method} or None."""
    if not host:
        return None
    args = ["python3", "-", "--broker", broker, "--port", str(port)]
    if process:
        args += ["--process", process]
    if unit:
        args += ["--unit", unit]
    command = " ".join(shlex.quote(part) for part in args)
    try:
        with open(__file__, "rb") as script:
            source = script.read()
        result = subprocess.run(
            ["ssh", "-o", "BatchMode=yes", "-o", f"ConnectTimeout={timeout}", host, command],
            input=source, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=timeout + 5)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if result.returncode != 0:
        return None
    text = result.stdout.decode("utf-8", "replace")
    values = {}
    for line in text.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            values[key.strip()] = value.strip()
    try:
        pid = int(values.get("pid", "0"))
    except ValueError:
        return None
    if pid <= 0:
        return None
    return {"pid": pid, "name": values.get("name", ""), "method": values.get("method", "")}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--broker", default="", help="Broker product name, e.g. XMQ, HiveMQ, LavinMQ")
    parser.add_argument("--port", action="append", default=[],
                        help="MQTT listener port to match (repeatable; default 1883, 8883)")
    parser.add_argument("--unit", default="", help="Systemd unit hint")
    parser.add_argument("--process", default="", help="Explicit process name or PID hint")
    parser.add_argument("--pid-only", action="store_true", help="Print only the PID")
    parser.add_argument("--json", action="store_true", help="Print one JSON object")
    args = parser.parse_args(argv)

    ports = parse_ports(args.port)
    found = find_process(args.broker, ports, args.unit, args.process)
    if not found:
        return 1
    info, method = found
    sys.stdout.write(format_result(info, method, args))
    return 0


if __name__ == "__main__":
    sys.exit(main())
