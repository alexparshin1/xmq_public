#!/usr/bin/env python3
# Print the version of each MQTT broker installed on this host, as "Version:" lines
# ready to paste into a results file under results/.
#
# Results files are assembled by hand from xmq_scn output plus a few meta lines, and the
# broker version belongs with them: without it a published latency figure cannot be
# reproduced later, and a re-run months on may silently compare against a different build
# (the broker install scripts here do not pin versions).
#
# Usage:
#   ./broker_versions.py                 # brokers on this host
#   ./broker_versions.py -H <host>       # brokers on a remote host, over ssh
#   ./broker_versions.py -s XMQ          # just one broker
#
# The output keys match what the web pages parse, so a line can be pasted directly
# beneath the matching "Server:" line:
#
#   Server:   EMQX
#   Version:  5.8.9

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile


class _Parser(argparse.ArgumentParser):
    # argparse phrases an unknown flag as "unrecognized arguments: -x"; the original
    # script reported it as "Unknown option: -x" followed by the whole option list.
    def error(self, message):
        if message.startswith("unrecognized arguments: "):
            message = message[len("unrecognized arguments: "):]
        sys.stderr.write("Unknown option: {0}\n".format(message))
        self.print_help(sys.stderr)
        sys.exit(1)


def parse_args(argv):
    parser = _Parser(prog=os.path.basename(argv[0]))
    parser.add_argument("-H", "--host", metavar="HOST", default="",
                        help="Query a remote host over ssh instead of this machine.")
    parser.add_argument("-s", "--server", metavar="NAME", default="",
                        help="Only report this broker (XMQ, EMQX, Mosquitto, NanoMQ).")
    return parser.parse_args(argv[1:])


def run(cmd_list, remote, merge_stderr=False):
    # Runs a command locally (as a list, no shell) or on the remote host over ssh.
    # Returns the output text to parse; a missing program is not an error, just empty.
    try:
        if remote:
            cmd_str = " ".join(cmd_list)
            if merge_stderr:
                # the version is printed to stderr; fold it into the captured stdout
                cmd_str += " 2>&1"
            # the remote shell would expand ${Version} (dpkg-query's field syntax);
            # escape it so dpkg-query receives the literal specifier
            cmd_str = cmd_str.replace("$", "\\$")
            arguments = ["ssh", "-o", "ConnectTimeout=10", "-o", "BatchMode=yes", remote, cmd_str]
            if os.name == "nt":
                # Windows OpenSSH hangs when stdout is an anonymous pipe; capture through a file.
                with tempfile.TemporaryFile() as output:
                    subprocess.run(arguments, stdin=subprocess.DEVNULL, stdout=output,
                                   stderr=subprocess.STDOUT if merge_stderr else subprocess.DEVNULL)
                    output.seek(0)
                    return output.read().decode("utf-8", "replace")
            r = subprocess.run(arguments, stdin=subprocess.DEVNULL,
                               capture_output=True, text=True, encoding="utf-8")
            return r.stdout
        else:
            r = subprocess.run(cmd_list, capture_output=True, text=True, encoding="utf-8")
            if merge_stderr:
                return r.stdout + r.stderr
            return r.stdout
    except (FileNotFoundError, OSError):
        return ""


def want(name, only):
    return only == "" or only.lower() == name.lower()


def emit(name, version):
    sys.stdout.write("Server:   {0}\nVersion:  {1}\n\n".format(name, version))


def check_xmq(remote):
    v = run(["xmq_server", "--version"], remote).strip()
    if v:
        return v
    # Builds before --version existed print the version only in the --help banner, and abort
    # on an unrecognised option rather than reporting one - so fall back to parsing that.
    out = run(["xmq_server", "--help"], remote)
    lines = out.splitlines()
    if lines:
        m = re.match(r"^XMQ Server (.*)$", lines[0])
        if m:
            return m.group(1)
    return ""


def check_emqx(remote):
    v = run(["dpkg-query", "-W", "-f=${Version}", "emqx"], remote).strip()
    if v:
        return v
    out = run(["emqx_ctl", "status"], remote)
    for line in out.splitlines():
        m = re.search(r"v([0-9][0-9.]*)", line)
        if m:
            return m.group(1)
    return ""


def check_mosquitto(remote):
    v = run(["dpkg-query", "-W", "-f=${Version}", "mosquitto"], remote).strip()
    if v:
        return v
    out = run(["mosquitto", "-h"], remote, merge_stderr=True)
    for line in out.splitlines():
        m = re.match(r"^mosquitto version ([0-9.]*)", line)
        if m:
            return m.group(1)
    return ""


def check_nanomq(remote):
    v = run(["dpkg-query", "-W", "-f=${Version}", "nanomq"], remote).strip()
    if v:
        return v
    out = run(["nanomq", "--version"], remote, merge_stderr=True)
    for line in out.splitlines():
        m = re.search(r"[0-9]+\.[0-9]+\.[0-9]+", line)
        if m:
            return m.group(0)
    return ""


def main():
    args = parse_args(sys.argv)
    remote = args.host
    only = args.server

    if remote and shutil.which("ssh") is None:
        sys.stderr.write("ssh not found; cannot query remote host {0}\n".format(remote))
        sys.exit(1)

    if want("XMQ", only):
        v = check_xmq(remote)
        if v:
            emit("XMQ", v)
    if want("EMQX", only):
        v = check_emqx(remote)
        if v:
            emit("EMQX", v)
    if want("Mosquitto", only):
        v = check_mosquitto(remote)
        if v:
            emit("Mosquitto", v)
    if want("NanoMQ", only):
        v = check_nanomq(remote)
        if v:
            emit("NanoMQ", v)

    # A broker simply not being installed is not an error, so always exit 0.
    sys.exit(0)


if __name__ == "__main__":
    main()
