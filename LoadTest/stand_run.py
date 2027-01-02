#!/usr/bin/env python3
# One bench run, from the client host: the client drives, the broker host serves.
#
# Why this exists: the bench procedure is a dozen decisions - which systemd unit is the broker on
# the server, which restart command, which interface the client binds from, where the record goes,
# which version string it claims. Every one of them has been got wrong by hand at least once, and
# a record that names the wrong version or the wrong broker is worse than no record: it is
# comparable-looking and wrong. This script makes those decisions once, in one place: the version is
# the one thing a caller normally supplies, and the systemd unit is found by the broker name on the
# server unless --systemd-unit says otherwise.
#
#   ./stand_run.py --version 1.1.2
#   ./stand_run.py --version 1.1.2 --file
#   ./stand_run.py --version 1.1.2 --dry-run
#   ./stand_run.py --version 1.1.2 --systemd-unit xmq_server
#
# It runs the scenarios named by the run file (or the standard six when --set is omitted),
# restarts the broker before every scenario when asked, waits for it to carry a message, samples
# its CPU and RSS, watches the client NIC, writes a record, and - with --file - files it under
# ~/xmq_runner/results/<XMQ_ENV>, raw logs under ~/xmq_runner/results/raw/<XMQ_ENV>. Broker URI, credentials, client NIC and source addresses come
# from ~/.config/xmq/xmq_runner/xmq_scn.settings.
#
# It does not decide whether the numbers are good. Read the summary it prints at the end and
# compare with results/Bench/<previous version>/ before filing by hand; --file is there for the
# case where that comparison has already been made.

import os
import re
import socket
import subprocess
import sys
import tempfile
import time

import scenario_settings


SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))

DEFAULT_SCENARIOS = [
    "Fan-In-50K-500-50K-50K",
    "Point-To-Point-50K-50K-50K-100K",
    "500K-Connections-5000-rate",
    "Point-To-Point-TLS-50K-50K-50K-100K",
    "Fan-Out-5-1000-5-250K-5min",
    "500K-Subscriptions-5000-rate",
]

version = ""
broker = ""
# --set holds scenario names without extensions, separated by '|'.
set_arg = None
scenario_names = []
server = None
ssh_host = None
broker_port = None
nic = None
subnet = None
first_octet = None
count = None
systemd_unit = ""
# Process whose /proc CPU and RSS the sampler reads on the server; empty means "derive it from the
# broker name or the systemd unit". Only --stats-process sets it directly.
stats_process = ""
user = None
password = None
tls_port = None
out_dir = ""
settle_seconds = 0
results_dir = ""
# Environment name from XMQ_ENV (Bench when unset): names the results root.
environment = ""
server_note = ""
client_note = ""
setup_cmd = ""
file_results = 0
dry_run = 0
skip_preflight = 0
skip_readiness = 0
stop_other_brokers = 1
existing_broker = 1
notes = []

SSH_OPTIONS = ["-o", "BatchMode=yes"]
SSH_TIMEOUT_OPTIONS = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]


def usage(stream=None):
    if stream is None:
        stream = sys.stdout
    text = """Usage: {script} --version V [options]

  --version V            Broker version this run measures, e.g. 1.1.2. Required: it goes into the
                         record header and names the results directory under results/<broker>/.
  --broker NAME          Broker under test, e.g. FlashMQ (default: XMQ).Together with --version it
                         decides where File Results files the record.
  --systemd-unit NAME    Restart this systemd unit before each scenario. By default the unit is
                         discovered on the server by the broker name (for example xmq_server for
                         XMQ, flashmq for FlashMQ).

Options:
  --profile NAME         Settings profile from xmq_scn.settings (default: XMQ_SCN_PROFILE or current_profile).
  --existing-broker      Test the running MQTT endpoint without SSH, setup, or broker restarts (default).
  --managed-profile      Restart the broker's systemd unit before each scenario.
  --set SET              Scenarios to run, without extensions and separated by '|', e.g.
                         Fan-Out-5-1000-5-250K-5min|500K-Connections-5000-rate. Each name is
                         resolved in ~/.config/xmq/xmq_runner first and then next to this script.
                         Without --set the standard six shipped scenarios run.
  --server HOST          Override the server host from PRIMARY_BROKER in xmq_scn.settings.
  --nic IFACE            Override CLIENT_NIC from xmq_scn.settings.
  --subnet NET           Override CLIENT_SUBNET from xmq_scn.settings.
  --first OCTET          Override CLIENT_FIRST from xmq_scn.settings.
  --count N              Override CLIENT_COUNT from xmq_scn.settings.
  --user NAME            Override the PRIMARY_BROKER account.
  --password PASS        Override the PRIMARY_BROKER password.
  --tls-port PORT        Override PRIMARY_BROKER_TLS's port for encrypted scenarios.
  --stats-process NAME   Process whose CPU and RSS are sampled on the server. Default is derived:
                         xmq_server for XMQ, flashmq, mosquitto, beam.smp for EMQX, java for HiveMQ,
                         and the systemd unit name when one is restarted. Name it for a broker not
                         in that list; without it such a run records no CPU or RSS.
  --out DIR              Per-scenario log directory (default: ~/xmq_runner/results/raw/<XMQ_ENV>/...).
  --server-note TEXT     Record's Host: line. Default names the host and the systemd unit; pass
                         the previous record's Host line to keep a series comparable.
  --client-note TEXT     Record's Client: line. Default: this host, the bound-address count, xmq_scn.
  --setup-cmd CMD        Passed to run_scenario_set.py --setup-cmd, with $XMQ_SCENARIO set.
  --settle SECONDS       Wait this long after each scenario before the next (not after the last),
                         so client sockets from the previous scenario leave TIME_WAIT (default: 0).
  --note TEXT            Free-text line for the record; repeatable.
  --file                 File the record under ~/xmq_runner/results/<XMQ_ENV> when the set succeeds.
  --skip-preflight       Do not run preflight.py on either host.
  --skip-readiness       Do not run stand_readiness.py (persistence off, Release builds). Use only
                         for an intentionally different configuration, never for a published set.
  --keep-other-brokers   Refuse to start if any broker on the server is not the unit under test.
                         By default such a broker - another systemd unit, or a stray process left
                         in ~/.local/bin - is stopped first, so one that keeps the broker port is not measured
                         while the record names another broker. A systemd unit is stopped through
                         systemd, because Restart=always would bring it back.
  --stop-other-brokers   Accepted for compatibility; this is the default.
  --dry-run              Print what would run and exit; nothing is started.
  -h, --help             This.

Exit status: 0 only if the set ran to the end, wrote a record and every scenario produced a
result. A failed scenario, an unreachable server or a missing systemd unit exits non-zero.
""".format(script=os.path.basename(sys.argv[0]))
    stream.write(text)


def die(message):
    sys.stderr.write("stand_run: " + message + "\n")
    sys.exit(1)


def parse_args(argv):
    global version, broker, systemd_unit, server, nic, subnet
    global first_octet, count, user, password, tls_port, stats_process, out_dir
    global server_note, client_note, setup_cmd, notes, file_results
    global dry_run, skip_preflight, skip_readiness, stop_other_brokers, existing_broker

    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg in ("-h", "--help"):
            usage()
            sys.exit(0)
        value_options = {
            "--version": lambda v: _set("version", v),
            "--broker": lambda v: _set("broker", v),
            "--systemd-unit": lambda v: _set("systemd_unit", v),
            "--set": lambda v: _set("set_arg", v),
            "--server": lambda v: _set("server", v),
            "--nic": lambda v: _set("nic", v),
            "--subnet": lambda v: _set("subnet", v),
            "--first": lambda v: _set("first_octet", v),
            "--count": lambda v: _set("count", v),
            "--user": lambda v: _set("user", v),
            "--password": lambda v: _set("password", v),
            "--tls-port": lambda v: _set("tls_port", v),
            "--stats-process": lambda v: _set("stats_process", v),
            "--out": lambda v: _set("out_dir", v),
            "--server-note": lambda v: _set("server_note", v),
            "--client-note": lambda v: _set("client_note", v),
            "--setup-cmd": lambda v: _set("setup_cmd", v),
            "--settle": lambda v: _set("settle_seconds", v),
            "--note": lambda v: notes.append(v),
        }
        if arg in value_options:
            if i + 1 >= len(argv):
                sys.stderr.write("stand_run: unknown option {0}\n".format(arg))
                usage(sys.stderr)
                sys.exit(2)
            value_options[arg](argv[i + 1])
            i += 2
            continue
        if arg == "--file":
            file_results = 1
        elif arg == "--skip-preflight":
            skip_preflight = 1
        elif arg == "--skip-readiness":
            skip_readiness = 1
        elif arg == "--stop-other-brokers":
            stop_other_brokers = 1
        elif arg == "--keep-other-brokers":
            stop_other_brokers = 0
        elif arg == "--existing-broker":
            existing_broker = 1
        elif arg == "--managed-profile":
            existing_broker = 0
        elif arg == "--dry-run":
            dry_run = 1
        else:
            sys.stderr.write("stand_run: unknown option {0}\n".format(arg))
            usage(sys.stderr)
            sys.exit(2)
        i += 1


def _set(name, value):
    globals()[name] = value


def bash_quote(value):
    """Bash's printf %q, for the dry-run line."""
    if value == "":
        return "''"
    special = set(' !"$&\'()*,;<>?[\\]^`{|}')
    start_special = special | set('#~')
    out = []
    for index, character in enumerate(value):
        if character in (start_special if index == 0 else special):
            out.append("\\" + character)
        else:
            out.append(character)
    return "".join(out)


def ssh(arguments, remote, capture=False, stdin_text=None):
    command = ["ssh"] + arguments + [ssh_host, remote]
    try:
        if capture and os.name == "nt":
            # Windows OpenSSH hangs when stdout is an anonymous pipe; capture through a file.
            with tempfile.TemporaryFile() as output:
                result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=output,
                                        stderr=subprocess.DEVNULL)
                output.seek(0)
                return subprocess.CompletedProcess(command, result.returncode, output.read(), b"")
        return subprocess.run(command,
                              input=None if stdin_text is None else stdin_text.encode(),
                              stdin=subprocess.DEVNULL if stdin_text is None else None,
                              stdout=subprocess.PIPE if capture else subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL)
    except OSError:
        return None


def ssh_out(arguments, remote, stdin_text=None):
    result = ssh(arguments, remote, capture=True, stdin_text=stdin_text)
    if result is None:
        return ""
    return result.stdout.decode("utf-8", "replace").rstrip("\n")


def ssh_ok(arguments, remote):
    result = ssh(arguments, remote)
    return result is not None and result.returncode == 0


def xmq_scn_running():
    # pgrep exists on Linux and FreeBSD; /proc is optional on FreeBSD.
    if os.name == "nt":
        try:
            result = subprocess.run(["tasklist", "/FI", "IMAGENAME eq xmq_scn.exe", "/NH"],
                                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        except OSError:
            return False
        return "xmq_scn.exe" in result.stdout.decode("utf-8", "replace").lower()
    try:
        result = subprocess.run(["pgrep", "-x", "xmq_scn"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return result.returncode == 0
    except OSError:
        return False


def resolve_set():
    """Turns --set (or its default) into the scenario name list.

    Names are separated by '|', without extensions, and are resolved in the user scenario
    directory first, then next to this script.
    """
    global scenario_names
    arg = set_arg if set_arg is not None else "|".join(DEFAULT_SCENARIOS)
    if not arg:
        die("--set is empty")
    for raw in arg.split("|"):
        name = raw.strip()
        if not name:
            die("empty scenario name in --set: " + arg)
        if name.endswith(".scn"):
            name = name[:-4]
        scenario_path = scenario_settings.resolve_scenario(name, SCRIPT_DIR)
        if not os.path.isfile(scenario_path) or not os.access(scenario_path, os.R_OK):
            die("no scenario {0} (looked for {1} and {2})".format(
                name, os.path.join(scenario_settings.user_directory(), name + ".scn"),
                os.path.join(SCRIPT_DIR, name + ".scn")))
        scenario_names.append(name)
    if not scenario_names:
        die("empty scenario list in --set")


def process_pgrep(process):
    """pgrep command for a --stats-process name: java is HiveMQ, not any JVM."""
    if process == "java":
        return "pgrep -f '^java .*hivemq\\.jar'"
    return "pgrep -x '{0}'".format(process)


def main():
    global version, broker, systemd_unit, existing_broker
    global server, ssh_host, broker_port, nic, subnet, first_octet, count, user, password, tls_port, stats_process
    global out_dir, results_dir, environment, server_note, client_note, setup_cmd
    global notes, file_results, dry_run, skip_preflight, skip_readiness, stop_other_brokers

    # xmq_runner reads run.log line by line to drive its screen, and agent_run redirects it to a
    # file: without this the messages arrive in blocks, later than they were printed.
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
    parse_args(argv)

    # The settings file is the single source of truth for the broker endpoint, credentials and
    # client source addresses; XMQ_ENV alone selects the results environment.
    try:
        target = scenario_settings.target()
    except ValueError as error:
        die(str(error))
    server = server if server is not None else target["server"]
    ssh_user = target.get("ssh_user", "").strip()
    ssh_host = "{0}@{1}".format(ssh_user, server) if ssh_user else server
    broker_port = target["port"]
    nic = nic if nic is not None else target["nic"]
    subnet = subnet if subnet is not None else target["subnet"]
    first_octet = first_octet if first_octet is not None else target["first"]
    count = count if count is not None else target["count"]
    user = user if user is not None else target["username"]
    password = password if password is not None else target["password"]
    tls_port = tls_port if tls_port is not None else str(target["tls_port"])
    environment = scenario_settings.environment()
    results_dir = scenario_settings.results_dir(environment)

    # Naming a unit is the whole statement that the broker is to be restarted before each scenario:
    # the endpoint is then managed, not an already-running one, and it must not fall back to the
    # existing-broker path just because that is the default.
    if systemd_unit:
        existing_broker = 0

    if not version:
        usage(sys.stderr)
        die("--version is required")
    if not broker:
        broker = "XMQ"
    if "/" in broker or ".." in broker:
        die("invalid broker name: " + broker)
    resolve_set()
    if existing_broker and setup_cmd:
        die("--setup-cmd is not supported when testing an existing broker")

    # A managed broker is restarted through its systemd unit. The unit is a fact about the machine,
    # not about the broker's name: HiveMQ's is called hivemq-bench on this stand and could be called
    # anything on another, and a table of guesses in this script would be wrong the first time
    # somebody renamed one. The server is asked.
    remote_os = "Linux"
    if not existing_broker:
        remote_os = ssh_out(SSH_TIMEOUT_OPTIONS, "uname -s").strip() or "Linux"
    if not systemd_unit and not existing_broker:
        broker_key = re.sub(r"[^a-z0-9-]", "", broker.lower())
        if remote_os == "FreeBSD":
            remote = "service -l 2>/dev/null | grep -i -- '{0}' || true".format(broker_key)
            candidates = [line.strip() for line in ssh_out(SSH_TIMEOUT_OPTIONS, remote).splitlines()
                          if line.strip()]
            preferred = [broker_key, broker_key + "_server", broker_key + "_bench"]
        else:
            remote = ("systemctl list-unit-files --type=service --no-legend 2>/dev/null | "
                      "awk '{{print $1}}' | grep -i -- '{0}' && true").format(broker_key)
            candidates = [line.strip() for line in ssh_out(SSH_TIMEOUT_OPTIONS, remote).splitlines()
                          if line.strip()]
            # Prefer the obvious unit names when the host has unrelated services matching the
            # broker's short name (for example xmq-bench-cpufreq beside xmq_server).
            preferred = [broker_key + ".service", broker_key + "_server.service"]
        chosen = next((name for name in preferred if name in candidates), "")
        if not chosen and candidates:
            chosen = candidates[0]
        systemd_unit = chosen[:-8] if chosen.endswith(".service") else chosen
        if not systemd_unit:
            kind = "service" if remote_os == "FreeBSD" else "systemd unit"
            sys.stderr.write("stand_run: no {0} on {1} has '{2}' in its name\n".format(kind, server, broker_key))
            sys.stderr.write("stand_run: name the unit with --systemd-unit, or pass --existing-broker for one already running\n")
            sys.exit(1)
    # A unit named explicitly is used as given, xmq_server included: every broker on this stand is
    # restarted through systemd.

    # A broker under test needs its port to itself. The others are stopped through systemd rather than by
    # signal: a unit with Restart=always comes back five seconds after its process is killed, and the
    # clients would then be answered by a broker the record does not name. A stray xmq_server left
    # outside systemd is stopped by name as well.
    if not existing_broker:
        def unit_active(unit):
            if remote_os == "FreeBSD":
                return ssh_ok(SSH_TIMEOUT_OPTIONS, "service {0} status >/dev/null 2>&1".format(unit))
            return ssh_ok(SSH_TIMEOUT_OPTIONS, "systemctl is-active --quiet {0}".format(unit))

        def unit_stop_command(unit):
            if remote_os == "FreeBSD":
                return "sudo -n service {0} stop 2>/dev/null || true".format(unit)
            return "sudo -n systemctl stop {0} 2>/dev/null || true".format(unit)

        for unit in ("xmq_server", "mosquitto", "flashmq", "hivemq"):
            if unit == systemd_unit:
                continue
            if unit_active(unit):
                if dry_run:
                    print("  dry run: would stop {0}".format(unit))
                else:
                    if not ssh_ok(SSH_OPTIONS, unit_stop_command(unit)):
                        die("could not stop {0} on {1}, and it holds the broker port".format(unit, server))
                    notes.append("the {0} broker on {1} was stopped so the unit under test could use the broker port".format(unit, server))
        # A process outside the service manager can still hold the broker port, but the unit's own
        # process must not be killed by name: systemd/daemon would see it die and restart it five
        # seconds later, in the middle of the scenario. If the unit is active, the stop above (or the
        # restart before the first scenario) is what moves it, and nothing here touches it.
        if (not unit_active("xmq_server")
                and ssh_ok(SSH_TIMEOUT_OPTIONS, "pgrep -x xmq_server")):
            if dry_run:
                print("  dry run: would stop a stray xmq_server")
            else:
                ssh(SSH_OPTIONS, "pkill -TERM -x xmq_server")
                time.sleep(2)
                ssh(SSH_OPTIONS, "pkill -KILL -x xmq_server")
                notes.append("a stray xmq_server on {0} was stopped so the unit under test could use the broker port".format(server))

    # A recorded figure needs the broker's CPU and memory next to it, and a run measured while
    # another client was publishing measures neither. run_scenario_set.py refuses the second of
    # those on its own; this is the first.
    if xmq_scn_running():
        die("xmq_scn is already running - another load test is in progress")

    bound_addresses = 0
    try:
        sys.path.insert(0, SCRIPT_DIR)
        from make_ip_addresses import existing_addresses
        bound_addresses = len(existing_addresses(iface=nic, subnet=subnet))
    except (OSError, ImportError):
        pass
    if bound_addresses < int(count):
        sys.stderr.write("stand_run: WARNING: {0} address(es) in {1}.x on {2}, need {3}\n".format(
            bound_addresses, subnet, nic, count))
        sys.stderr.write("stand_run:          run ./make_ip_addresses.py --iface {0} --subnet {1} --first {2} --count {3}\n".format(
            nic, subnet, first_octet, count))

    if not existing_broker and not skip_readiness and broker.lower() == "xmq":
        # Unlike preflight, these refuse the run: an enabled persistence or a Debug client changes the
        # numbers by tens of percent and looks exactly like a broker regression. A persistence
        # scenario is the only one allowed to run with persistence enabled.
        readiness = [sys.executable, os.path.join(SCRIPT_DIR, "stand_readiness.py"), "--server", ssh_host]
        if any("persist" in name.lower() for name in scenario_names):
            readiness.append("--persistent")
        result = subprocess.call(readiness)
        if result != 0:
            sys.exit(1)

    if not skip_preflight:
        # Preflight names the limits that silently corrupted a run before. It is reported, not
        # enforced: the two checks this stand is known to miss - 55536 source ports per address
        # on the client and cleared NOTRACK rules on the server - print as NOTE, and a NOTE is
        # never a reason to reconfigure a host or to refuse to start.
        print("== preflight ==")
        output = run_captured([sys.executable, os.path.join(SCRIPT_DIR, "preflight.py")])
        for line in output.split("\n"):
            if re.search(r"FAIL|NOTE|warn|===", line):
                print(line)
        if not existing_broker:
            output = run_captured([sys.executable, os.path.join(SCRIPT_DIR, "preflight.py"), "-H", ssh_host, "-r", "server"])
            for line in output.split("\n"):
                if re.search(r"FAIL|NOTE|warn|===", line):
                    print(line)
        print("  (NOTE = known state on this stand, run proceeds; only FAIL needs attention)")

    if not out_dir:
        # The same shape the runner uses, with the script standing in for a run file: one directory
        # per run, named by the environment, the broker, the version and the start time.
        out_dir = os.path.join(scenario_settings.raw_dir(environment),
                               re.sub(r"[^A-Za-z0-9.\-]", "-", broker), version, "stand_run",
                               time.strftime("%y-%m-%d-%H-%M" if os.name == "nt" else "%y-%m-%d-%H:%M"))
    try:
        os.makedirs(out_dir, exist_ok=True)
    except OSError:
        die("cannot create " + out_dir)

    record = os.path.join(out_dir, "record.txt")
    ssh_stats = False
    if existing_broker:
        if not server_note:
            server_note = server + ":" + str(broker_port)
        # The broker is not ours to restart, but its host may still be ours to log into: /proc over ssh
        # gives the same CPU and RSS a managed run reads, whatever the broker is.
        if not stats_process:
            key = broker.lower()
            if key == "xmq":
                stats_process = "xmq_server"
            elif key == "flashmq":
                stats_process = "flashmq"
            elif key == "mosquitto":
                stats_process = "mosquitto"
            elif key == "emqx":
                stats_process = "beam.smp"
            elif key.startswith("hivemq"):
                stats_process = "java"
        # Reachable is not the same as sampled: the process must be there, or the record would promise
        # figures it never gets - a run labelled XMQ against a FlashMQ host looked for xmq_server and
        # said "read from /proc" while every column stayed empty.
        if stats_process and ssh_ok(SSH_TIMEOUT_OPTIONS, process_pgrep(stats_process) + " >/dev/null"):
            ssh_stats = True
        if ssh_stats:
            notes.append("Existing broker; no restart between scenarios. CPU and RSS read from /proc of {0} on {1} over ssh.".format(stats_process, server))
        else:
            notes.append("Existing broker; no restart between scenarios and no CPU/RSS sampling.")
    else:
        if not server_note:
            service_kind = "service" if remote_os == "FreeBSD" else "systemd unit"
            server_note = "{0}; {1} {2}; MQTT{3}".format(server, service_kind, systemd_unit, broker_port)
    if not client_note:
        # The client has its own version, and for a broker that is not XMQ it is the only version the
        # client half of the record could honestly name: the run's --version is the broker's.
        client_version = ""
        try:
            result = subprocess.run(["xmq_scn", "--version"], stdout=subprocess.PIPE,
                                    stderr=subprocess.DEVNULL)
            first = result.stdout.decode("utf-8", "replace").split("\n")[0]
            fields = first.split()
            if fields:
                client_version = fields[-1]
        except OSError:
            pass
        if not client_version:
            client_version = version
        client_note = "{0}, {1} bound source addresses, xmq_scn {2}".format(
            socket.gethostname().split(".")[0], bound_addresses, client_version)

    cmd = [sys.executable, os.path.join(SCRIPT_DIR, "run_scenario_set.py")]
    for name in scenario_names:
        cmd += ["--scenario", name]
    cmd += ["--wait-for", "{0}:{1}".format(server, broker_port),
           "--nic", nic,
           "--out", out_dir,
           "--record", record,
           "--version", version,
           "--broker", broker,
           "--server-note", server_note,
           "--client-note", client_note]
    restart_cmd = ""
    if existing_broker:
        cmd.append("--allow-no-stats")
        if ssh_stats:
            cmd += ["--stats-host", ssh_host, "--stats-process", stats_process]
    else:
        if remote_os == "FreeBSD":
            restart_cmd = "ssh -o BatchMode=yes {0} sudo -n service {1} restart".format(ssh_host, systemd_unit)
        else:
            restart_cmd = "ssh -o BatchMode=yes {0} sudo -n systemctl restart {1}".format(ssh_host, systemd_unit)
        # The sampler reads /proc for the broker's CPU and RSS, and the default name is the XMQ
        # binary: without this a Mosquitto run records "no process named xmq_server" instead of the
        # figures the record exists to carry.
        if not stats_process:
            if systemd_unit.startswith("hivemq"):
                stats_process = "java"
            else:
                stats_process = systemd_unit
        cmd += ["--restart-cmd", restart_cmd, "--stats-host", ssh_host]
        if stats_process:
            cmd += ["--stats-process", stats_process]
    if setup_cmd:
        cmd += ["--setup-cmd", setup_cmd]
    if str(settle_seconds) not in ("", "0"):
        try:
            if int(settle_seconds) < 0:
                raise ValueError
        except ValueError:
            die("--settle needs a non-negative number of seconds")
        cmd += ["--settle", str(settle_seconds)]
    for note in notes:
        cmd += ["--note", note]
    cmd += ["--", "--skip-ip-setup", "--subnet", subnet, "--first", first_octet, "--count", count,
            "-h", server, "-u", user, "-P", password]
    if tls_port:
        cmd += ["--tls-port", tls_port]

    print("== run ==")
    print("  version    : {0}".format(version))
    print("  broker     : {0}".format(broker))
    if existing_broker:
        print("  endpoint   : {0}:{1} (already running)".format(server, broker_port))
    else:
        print("  unit       : {0} on {1}".format(systemd_unit, server))
        print("  restart    : {0}".format(restart_cmd))
    if tls_port:
        print("  TLS port   : {0}".format(tls_port))
    print("  scenarios  : {0}".format(", ".join(name + ".scn" for name in scenario_names)))
    print("  logs       : {0}".format(out_dir))
    print("  record     : {0}".format(record))

    if dry_run:
        print("== dry run, not starting ==")
        redacted = []
        for index, argument in enumerate(cmd):
            if index > 0 and cmd[index - 1] in ("-P", "--password"):
                redacted.append("<redacted>")
            else:
                redacted.append(argument)
        sys.stdout.write("".join("  {0} ".format(bash_quote(a)) for a in redacted))
        print()
        return 0

    started = int(time.time())
    status = subprocess.call(cmd)
    elapsed = int(time.time()) - started

    if status != 0:
        sys.stderr.write("stand_run: the set failed after {0}m{1}s; logs are in {2}\n".format(
            elapsed // 60, elapsed % 60, out_dir))
        if os.path.isfile(record) and os.access(record, os.R_OK):
            for line in read_lines(record)[-20:]:
                sys.stderr.write(line + "\n")
        return status
    if not (os.path.isfile(record) and os.access(record, os.R_OK)):
        die("the set reported success but wrote no record at " + record)

    print("== result ({0}m{1}s) ==".format(elapsed // 60, elapsed % 60))
    summary = read_lines(record)
    start = None
    for index, line in enumerate(summary):
        if line.startswith("Summary"):
            start = index
            break
    if start is not None:
        for line in summary[start:start + 20]:
            print(line)
    print("  record: {0}".format(record))

    if file_results:
        if subprocess.call([sys.executable, os.path.join(SCRIPT_DIR, "file_results.py"), record]) != 0:
            die("file_results.py refused the record")
    return 0


def run_captured(arguments):
    try:
        result = subprocess.run(arguments, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        return result.stdout.decode("utf-8", "replace").rstrip("\n")
    except OSError:
        return ""


def read_lines(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        return f.read().splitlines()


if __name__ == "__main__":
    sys.exit(main())
