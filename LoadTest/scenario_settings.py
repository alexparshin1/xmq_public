#!/usr/bin/env python3
"""Shared reader for ~/.config/xmq/xmq_runner/xmq_scn.settings
(or $XMQ_SCN_SETTINGS_FILE, when it names a plain file).

The settings file holds named profiles, one of which is "current_profile". A script may select
a profile with --profile NAME, else $XMQ_SCN_PROFILE, else the file's current_profile. The old
flat JSON object format is not accepted.

The environment name and therefore the results root come only from XMQ_ENV (Bench when it is
not set):

    ~/xmq_runner/results/<XMQ_ENV>        filed results for the environment
    ~/xmq_runner/results/raw/<XMQ_ENV>    raw per-run logs

This module is imported by the Python scripts and can also be run with --shell [--profile NAME]
to emit the values as shell assignments for the campaign scripts.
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


def results_root():
    return os.path.join(os.path.expanduser("~"), "xmq_runner", "results")


def results_dir(env=None):
    name = env if env is not None else environment()
    return os.path.join(results_root(), name)


def raw_dir(env=None):
    name = env if env is not None else environment()
    return os.path.join(results_root(), "raw", name)


def set_profile(name):
    """Select a profile for this process and the scripts/broker it starts."""
    if name:
        os.environ["XMQ_SCN_PROFILE"] = name
    else:
        os.environ.pop("XMQ_SCN_PROFILE", None)


def requested_profile(profile=None):
    value = profile if profile is not None else os.environ.get("XMQ_SCN_PROFILE", "")
    value = (value or "").strip()
    return value or None


def take_profile_option(argv):
    """Remove --profile NAME / --profile=NAME from argv and select it for this and child runs."""
    result = []
    index = 0
    while index < len(argv):
        arg = argv[index]
        if arg == "--profile":
            if index + 1 >= len(argv):
                raise ValueError("--profile needs a profile name")
            set_profile(argv[index + 1])
            index += 2
        elif arg.startswith("--profile="):
            value = arg.split("=", 1)[1]
            if not value:
                raise ValueError("--profile needs a profile name")
            set_profile(value)
            index += 1
        else:
            result.append(arg)
            index += 1
    return result


def load_profiles(path=None):
    path = path or settings_path()
    if not os.path.exists(path):
        return {"current_profile": "Default", "profiles": [{"name": "Default", "values": {}}]}
    try:
        with open(path, encoding="utf-8") as stream:
            text = stream.read()
    except OSError as error:
        raise ValueError("{0}: cannot read file: {1}".format(path, error.strerror))
    if not text.strip():
        return {"current_profile": "Default", "profiles": [{"name": "Default", "values": {}}]}
    try:
        data = json.loads(text)
    except ValueError as error:
        raise ValueError("{0}: {1}".format(path, error))
    if not isinstance(data, dict):
        raise ValueError("{0}: expected a JSON object with a profiles array.".format(path))
    profiles_value = data.get("profiles")
    if not isinstance(profiles_value, list):
        raise ValueError("{0}: old flat settings format or missing profiles array; expected the profiles format (save settings in xmq_runner).".format(path))
    current = data.get("current_profile", "Default")
    if not isinstance(current, str):
        raise ValueError("{0}: current_profile is not a string.".format(path))
    profiles = []
    seen = set()
    for index, entry in enumerate(profiles_value, 1):
        where = "profile {0}".format(index)
        if not isinstance(entry, dict):
            raise ValueError("{0}: {1} is not an object.".format(path, where))
        name = entry.get("name")
        if not isinstance(name, str) or not name:
            raise ValueError("{0}: {1}: name is missing or empty.".format(path, where))
        if name in seen:
            raise ValueError("{0}: {1}: duplicate profile name \"{2}\".".format(path, where, name))
        seen.add(name)
        values = {}
        for key, value in entry.items():
            if key == "name":
                continue
            if not isinstance(value, str):
                raise ValueError("{0}: {1} ({2}): {3} is not a string.".format(path, where, name, key))
            values[key] = value
        profiles.append({"name": name, "values": values})
    if not profiles:
        raise ValueError("{0}: profiles is an empty array; a Default profile is required.".format(path))
    if not any(item["name"] == "Default" for item in profiles):
        raise ValueError("{0}: Default profile is missing.".format(path))
    if current not in seen:
        current = "Default"
    return {"current_profile": current, "profiles": profiles}


def load_settings(profile=None):
    path = settings_path()
    wanted = requested_profile(profile)
    if not os.path.exists(path):
        if wanted:
            raise ValueError("{0}: settings file not found for profile \"{1}\".".format(path, wanted))
        return {}
    data = load_profiles(path)
    selected = wanted or data["current_profile"]
    for item in data["profiles"]:
        if item["name"] == selected:
            return item["values"]
    raise ValueError("{0}: profile \"{1}\" is not found.".format(path, selected))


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


def target(settings=None, profile=None):
    if settings is None:
        settings = load_settings(profile)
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


def shell_values(profile=None):
    values = target(profile=profile)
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
        "XMQ_RESULTS_DIR": results_root(),
        "XMQ_ENV_RESULTS_DIR": results_dir(env_name),
    }


def main(argv):
    profile = None
    shell = False
    index = 1
    while index < len(argv):
        arg = argv[index]
        if arg == "--shell":
            shell = True
            index += 1
        elif arg == "--profile":
            if index + 1 >= len(argv):
                sys.stderr.write("scenario_settings: --profile needs a name\n")
                return 2
            profile = argv[index + 1]
            index += 2
        else:
            sys.stderr.write("Usage: {0} --shell [--profile NAME]\n".format(os.path.basename(argv[0])))
            return 2
    if shell:
        if profile:
            set_profile(profile)
        for name, value in shell_values().items():
            sys.stdout.write("{0}={1}\n".format(name, shlex.quote(value)))
        return 0
    sys.stderr.write("Usage: {0} --shell [--profile NAME]\n".format(os.path.basename(argv[0])))
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except ValueError as error:
        sys.stderr.write("scenario_settings: {0}\n".format(error))
        sys.exit(1)
