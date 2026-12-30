#!/usr/bin/env python3
"""Shared reader for ~/.config/xmq/xmq_runner/xmq_scn.settings
(or $XMQ_SCN_SETTINGS_FILE, when it names a plain file).

The settings file is the single source of truth for the broker URI, credentials and the client
source-address parameters used by stand_run.py and the other load-test scripts. The environment
name and therefore the results root come only from XMQ_ENV (Bench when it is not set):

    ~/xmq_runner/<XMQ_ENV>/results

This module is imported by the Python scripts and can also be run with --shell to emit the
values as shell assignments for the campaign scripts.
"""

import json
import os
import shlex
import sys


def user_directory():
    xdg = os.environ.get("XDG_CONFIG_HOME")
    base = xdg if xdg else os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base, "xmq", "xmq_runner")


def settings_file_name():
    # XMQ_SCN_SETTINGS_FILE names the settings file next to the scenarios; a plain file name
    # only - empty or a path is not a name and falls back to the default.
    name = os.environ.get("XMQ_SCN_SETTINGS_FILE", "").strip()
    if not name or name in (".", "..") or "/" in name or "\\" in name:
        return "xmq_scn.settings"
    return name


def settings_path():
    return os.path.join(user_directory(), settings_file_name())


def environment():
    value = os.environ.get("XMQ_ENV", "").strip()
    return value if value else "Bench"


def results_dir(env=None):
    name = env if env is not None else environment()
    return os.path.join(os.path.expanduser("~"), "xmq_runner", name, "results")


def load_settings():
    path = settings_path()
    if not os.path.exists(path):
        return {}
    try:
        with open(path, encoding="utf-8") as stream:
            text = stream.read()
    except OSError as error:
        raise ValueError("{0}: cannot read file: {1}".format(path, error.strerror))
    if not text.strip():
        return {}
    try:
        data = json.loads(text)
    except ValueError as error:
        raise ValueError("{0}: {1}".format(path, error))
    if not isinstance(data, dict):
        raise ValueError("{0}: expected a JSON object of variable names to values.".format(path))
    result = {}
    for name, value in data.items():
        if not isinstance(value, str):
            raise ValueError("{0}: {1} is not a string.".format(path, name))
        result[name] = value
    return result


def require(settings, name):
    if name not in settings:
        raise ValueError("{0}: {1} is missing; set it in xmq_runner (F6 Settings)".format(
            settings_path(), name))
    return settings[name]


def parse_server_uri(uri):
    """Mirror ServerSettings::parseServerUri: [user:password@]host:port."""
    last_at = uri.rfind("@")
    credentials = "" if last_at < 0 else uri[:last_at]
    host_part = uri if last_at < 0 else uri[last_at + 1:]
    last_colon = host_part.rfind(":")
    if last_colon <= 0 or last_colon + 1 == len(host_part):
        raise ValueError("cannot parse \"{0}\"; expected [user:password@]host:port.".format(uri))
    port_text = host_part[last_colon + 1:]
    if not port_text.isdigit() or not 1 <= int(port_text) <= 65535:
        raise ValueError("cannot parse \"{0}\"; expected [user:password@]host:port.".format(uri))
    host = host_part[:last_colon]
    if not host:
        raise ValueError("cannot parse \"{0}\"; expected [user:password@]host:port.".format(uri))
    first_colon = credentials.find(":")
    if first_colon < 0:
        username, password = credentials, ""
    else:
        username, password = credentials[:first_colon], credentials[first_colon + 1:]
    return {
        "hostname": host,
        "port": int(port_text),
        "username": username,
        "password": password,
    }


def target(settings=None):
    if settings is None:
        settings = load_settings()
    try:
        primary = parse_server_uri(require(settings, "PRIMARY_BROKER"))
    except ValueError as error:
        raise ValueError("{0}: PRIMARY_BROKER: {1}".format(settings_path(), error))
    try:
        tls = parse_server_uri(require(settings, "PRIMARY_BROKER_TLS"))
    except ValueError as error:
        raise ValueError("{0}: PRIMARY_BROKER_TLS: {1}".format(settings_path(), error))
    return {
        "server": primary["hostname"],
        # PRIMARY_SSH_USER, when set, is the account ssh logs in as; empty means the current
        # account, exactly as before the variable existed.
        "ssh_user": settings.get("PRIMARY_SSH_USER", ""),
        "port": primary["port"],
        "username": primary["username"],
        "password": primary["password"],
        "tls_host": tls["hostname"],
        "tls_port": tls["port"],
        "nic": require(settings, "CLIENT_NIC"),
        "subnet": require(settings, "CLIENT_SUBNET"),
        "first": require(settings, "CLIENT_FIRST"),
        "count": require(settings, "CLIENT_COUNT"),
    }


def scenario_candidates(name):
    filename = name if name.endswith(".scn") else name + ".scn"
    return filename


def resolve_scenario(name, script_dir):
    """Resolve a scenario name: the user copy shadows the package copy next to script_dir."""
    if os.path.isabs(name):
        return name
    filename = scenario_candidates(name)
    user_path = os.path.join(user_directory(), filename)
    if os.path.isfile(user_path) and os.access(user_path, os.R_OK):
        return user_path
    package_path = os.path.join(script_dir, filename)
    if os.path.isfile(package_path) and os.access(package_path, os.R_OK):
        return package_path
    return package_path


def shell_values():
    values = target()
    env_name = environment()
    return {
        "XMQ_SERVER_HOST": values["server"],
        "XMQ_SERVER_PORT": str(values["port"]),
        "XMQ_SERVER_TLS_PORT": str(values["tls_port"]),
        "XMQ_SERVER_TLS_HOST": values["tls_host"],
        "XMQ_BROKER_USER": values["username"],
        "XMQ_BROKER_PASSWORD": values["password"],
        "XMQ_NIC": values["nic"],
        "XMQ_SUBNET": values["subnet"],
        "XMQ_FIRST": values["first"],
        "XMQ_COUNT": values["count"],
        "XMQ_ENV_NAME": env_name,
        "XMQ_RESULTS_DIR": results_dir(env_name),
    }


def main(argv):
    if argv[1:2] == ["--shell"]:
        for name, value in shell_values().items():
            sys.stdout.write("{0}={1}\n".format(name, shlex.quote(value)))
        return 0
    sys.stderr.write("Usage: {0} --shell\n".format(os.path.basename(argv[0])))
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except ValueError as error:
        sys.stderr.write("scenario_settings: {0}\n".format(error))
        sys.exit(1)
