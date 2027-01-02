#!/usr/bin/env python3
# One command: check the stand, run the whole bench set, file it, and compare with the 1.1.2
# baseline. The optional argument is the XMQ version under test; with no argument the version is
# read from the source checkout on thinker10 (XMQ_SOURCE_DIR overrides its path).
#
#   ./regression.py            # version from ~/workspace/xmq_public/VERSION.txt
#   ./regression.py 1.2.0      # explicit version
#
# The broker is the installed XMQ systemd unit on the stand host, set up by initial setup; there
# is no per-version bench profile.

import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

import scenario_settings


SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
SERVER = os.environ.get("XMQ_SERVER") or ""
BASELINE = os.environ.get("BASELINE_VERSION") or "1.1.2"


def die(message):
    sys.stderr.write("regression: " + message + "\n")
    sys.exit(1)


def compare(old_version, new_version):
    root = pathlib.Path(scenario_settings.results_dir()) / "XMQ"

    def read(version):
        out = {}
        for path in sorted((root / version).glob("*.txt")):
            text = path.read_text(encoding="utf-8", errors="replace")
            median = re.search(r"^Median\s+(\d+)us", text, re.M)
            p99 = re.search(r"^p99\s+(\d+)us", text, re.M)
            cpu = re.search(r"server CPU\s+mean (\d+)%", text)
            if median:
                out[path.stem] = (int(median.group(1)),
                                  int(p99.group(1)) if p99 else 0,
                                  int(cpu.group(1)) if cpu else 0)
        return out

    old, new = read(old_version), read(new_version)
    if not old or not new:
        print("  missing results in Bench/{0} or Bench/{1}".format(old_version, new_version))
        return 1

    # The published per-version files are single runs. This stand's run-to-run spread on P2P is about
    # 10% (1.1.2 itself measured 207-231us on different days), so a small delta here is not evidence
    # of a regression: confirm it with a same-day A/B using one client and one configuration.
    print("  NOTE: published files are single runs; ~10% run-to-run spread is normal on this stand.")
    print("        Confirm any small delta with a same-day A/B (one client, one config).")
    print()
    print("  {0:40} {1:>8} {2:>8} {3:>9} {4:>9} {5:>9} {6:>8} {7:>8}".format(
        "Scenario", "old", "new", "delta", "p99 old", "p99 new", "cpu old", "cpu new"))
    missing = False
    for name in old:
        if name not in new:
            print("  {0:40} {1:>8} {2:>8}".format(name, "-", "MISSING"))
            missing = True
            continue
        a, b = old[name], new[name]
        pct = (b[0] - a[0]) * 100.0 / a[0] if a[0] else 0.0
        print("  {0:40} {1:7}us {2:7}us {3:+8.1f}% {4:8}us {5:8}us {6:7}% {7:7}%".format(
            name, a[0], b[0], pct, a[1], b[1], a[2], b[2]))
    return 1 if missing else 0


def main():
    # The regression log is a file: line-buffer so the set's progress is readable while it runs.
    try:
        stream_options = {"line_buffering": True}
        if os.name == "nt":
            # Redirected stdout uses the ANSI code page on Windows, which cannot encode the
            # record's box-drawing separator; write UTF-8 instead.
            stream_options["encoding"] = "utf-8"
            stream_options["errors"] = "replace"
        sys.stdout.reconfigure(**stream_options)
        if os.name == "nt":
            sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except (AttributeError, ValueError):
        pass
    try:
        argv = scenario_settings.take_profile_option(sys.argv[1:])
    except ValueError as error:
        die(str(error))
    if argv[:1] == ["-h"] or argv[:1] == ["--help"]:
        print("""Usage: {0} [XMQ_VERSION]

  Run the full home-stand bench set for XMQ_VERSION and compare it with {1}.
  --profile NAME  Settings profile from xmq_scn.settings (default: XMQ_SCN_PROFILE or current_profile).
  With no argument the version is read from ~/workspace/xmq_public/VERSION.txt.
  Checks readiness (persistence off, Release builds) before starting.""".format(
            os.path.basename(sys.argv[0]), BASELINE))
        return 0
    global SERVER
    ssh_target = SERVER
    if not SERVER:
        try:
            target = scenario_settings.target()
        except ValueError as error:
            die(str(error))
        SERVER = target["server"]
        ssh_user = target.get("ssh_user", "").strip()
        ssh_target = "{0}@{1}".format(ssh_user, SERVER) if ssh_user else SERVER
    elif "@" not in SERVER:
        try:
            ssh_user = scenario_settings.target().get("ssh_user", "").strip()
        except ValueError:
            ssh_user = ""
        if ssh_user:
            ssh_target = "{0}@{1}".format(ssh_user, SERVER)
    if len(argv) > 1:
        die("at most one argument: XMQ_VERSION")
    version = argv[0] if argv else ""
    if not version:
        source_dir = os.environ.get("XMQ_SOURCE_DIR") or os.path.join(
            os.path.expanduser("~"), "workspace", "xmq_public")
        version_file = os.path.join(source_dir, "VERSION.txt")
        if os.path.isfile(version_file):
            version = open(version_file, encoding="utf-8", errors="replace").readline().strip()
            print("version from {0}: {1}".format(version_file, version))
        elif os.name == "nt":
            # A Windows installation ships no VERSION.txt; ask the client that will run the set.
            try:
                result = subprocess.run(["xmq_scn", "--version"], stdout=subprocess.PIPE,
                                        stderr=subprocess.DEVNULL)
                version = result.stdout.decode("utf-8", "replace").split("\n")[0].strip()
            except OSError:
                version = ""
            if not version:
                die("no {0} and xmq_scn --version failed - pass XMQ_VERSION or set XMQ_SOURCE_DIR".format(version_file))
            print("version from xmq_scn: {0}".format(version))
        else:
            die("no {0} - pass XMQ_VERSION or set XMQ_SOURCE_DIR".format(version_file))
    if not re.match(r"^[0-9]+\.[0-9]+\.[0-9]+$", version):
        die("'{0}' is not an X.Y.Z version".format(version))

    # A mismatched client changes measured latency by ~60us without touching the broker: that is what
    # the Debug-build episode was. Refuse to mix versions instead of publishing a bogus comparison.
    client_version = ""
    try:
        result = subprocess.run(["xmq_scn", "--version"], stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL)
        client_version = result.stdout.decode("utf-8", "replace").split("\n")[0]
    except OSError:
        client_version = ""
    if client_version != version:
        die("client xmq_scn is '{0}', need '{1}'".format(client_version, version))
    server_version = ""
    try:
        arguments = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", ssh_target,
                     "PATH=$HOME/.local/bin:/usr/local/bin:$PATH xmq_server --version 2>/dev/null | head -1"]
        if os.name == "nt":
            with tempfile.TemporaryFile() as output:
                result = subprocess.run(arguments, stdin=subprocess.DEVNULL, stdout=output,
                                        stderr=subprocess.DEVNULL)
                output.seek(0)
                server_version = output.read().decode("utf-8", "replace").rstrip("\n")
        else:
            result = subprocess.run(arguments, stdin=subprocess.DEVNULL,
                                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            server_version = result.stdout.decode("utf-8", "replace").rstrip("\n")
    except OSError:
        server_version = ""
    if server_version != version:
        die("broker on {0} is '{1}', need '{2}'".format(SERVER, server_version, version))

    # Persistence and both build types must be right before forty minutes are spent.
    if subprocess.call([sys.executable, os.path.join(SCRIPT_DIR, "stand_readiness.py"), "--server", ssh_target]) != 0:
        return 1

    stamp = time.strftime("%Y-%m-%d-%H%M")
    log = os.path.join(scenario_settings.raw_dir(),
                       "regression-{0}-xmq{1}.log".format(stamp, version))
    log_dir = os.path.dirname(log)
    if log_dir:
        try:
            os.makedirs(log_dir, exist_ok=True)
        except OSError:
            die("cannot create " + log_dir)

    print("== bench set: XMQ {0} on {1} ==".format(version, SERVER))
    # Readiness was checked above; --skip-readiness keeps stand_run.py from repeating it.
    code = subprocess.call([sys.executable, os.path.join(SCRIPT_DIR, "agent_run.py"), "--wait", "--skip-readiness",
                            "--log", log, "--version", version, "--file"])
    if code != 0:
        sys.stderr.write("regression: the set failed - last lines of {0}:\n".format(log))
        if os.path.isfile(log):
            with open(log, encoding="utf-8", errors="replace") as f:
                lines = f.read().splitlines()
            for line in lines[-15:]:
                sys.stderr.write(line + "\n")
        return code

    if version == BASELINE:
        print("== {0} is the baseline; no comparison printed ==".format(version))
        return 0

    print()
    print("== comparison: {0} -> {1} (interval medians) ==".format(BASELINE, version))
    return compare(BASELINE, version)


if __name__ == "__main__":
    sys.exit(main())
