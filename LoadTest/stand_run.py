#!/usr/bin/env python3
# One bench run on the home stand, from the client host: thinker10 drives, thinker11 serves.
#
# Why this exists: the bench procedure is a dozen decisions - which bench profile is installed on
# the server, which restart command, which interface the client binds from, where the record goes,
# which version string it claims. Every one of them has been got wrong by hand at least once, and
# a record that names the wrong version or the wrong profile is worse than no record: it is
# comparable-looking and wrong. This script makes those decisions once, in one place: the version is
# the one thing a caller normally supplies, and the bench profile is taken to be bench-<version> on
# the server unless --bench-dir says otherwise.
#
#   ./stand_run.py --version 1.1.2
#   ./stand_run.py --version 1.1.2 --file
#   ./stand_run.py --version 1.1.2 --dry-run
#   ./stand_run.py --version 1.1.2 --bench-dir bench-1.1.2-smoke   # profile not named after it
#
# It runs the whole set (Scenario-Set-Bench.txt by default), restarts the broker before every
# scenario, waits for it to carry a message, samples its CPU and RSS, watches the client NIC,
# writes a record, and - with --file - files the record into results/Bench/<version>/.
#
# It does not decide whether the numbers are good. Read the summary it prints at the end and
# compare with results/Bench/<previous version>/ before filing by hand; --file is there for the
# case where that comparison has already been made.

import os
import re
import socket
import subprocess
import sys
import time


SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))

version = ""
broker = ""
bench_dir = ""
# --set holds either a set file (Scenario-Set-*.txt) or scenario names without extensions,
# separated by '|'. resolve_set() turns it into one of the two in main().
set_arg = None
set_file = os.path.join(SCRIPT_DIR, "Scenario-Set-Bench.txt")
scenario_names = []
server = "thinker11"
nic = "enp86s0"
subnet = "10.1.1"
first_octet = "150"
count = "29"
systemd_unit = ""
# Process whose /proc CPU and RSS the sampler reads on the server; empty means "derive it from the
# broker name or the systemd unit". Only --stats-process sets it directly.
stats_process = ""
user = "user"
password = "Secret#123"
tls_port = ""
out_dir = ""
results_dir = os.path.join(SCRIPT_DIR, "results")
# Bench (home stand) or AWS: the two are different instruments, and a record must say which.
environment = "Bench"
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
  --systemd-unit NAME    Restart this systemd unit before each scenario instead of a bench
                         profile. For a broker that runs under systemd, which is how the
                         non-XMQ brokers are tested: no restart.sh and no profile directory.
  --bench-dir DIR        Bench profile directory on the server that holds restart.sh and
                         xmq_server.conf (default: bench-<version>, e.g. bench-1.1.2). It decides
                         what the server actually runs, and nothing on the client can see that, so
                         pass it whenever the profile is not named after the version.

Options:
  --existing-broker      Test the running MQTT endpoint without SSH, setup, or broker restarts (default).
  --managed-profile      Opt in to the legacy home-stand procedure that restarts the broker.
  --set SET              Scenarios to run, without extensions and separated by '|', e.g.
                         Fan-Out-5-1000-5-250K-5min|500K-Connections-5000-rate. Each name is
                         resolved to <name>.json next to this script. A set file (default:
                         Scenario-Set-Bench.txt, one scenario per line) is still accepted.
  --server HOST          Server host (default: thinker11).
  --nic IFACE            Client NIC to watch for drops (default: enp86s0).
  --subnet NET           Client source subnet (default: 10.1.1).
  --first OCTET          First host octet in that subnet (default: 150).
  --count N              Number of source addresses (default: 29).
  --user NAME            Broker account (default: user).
  --password PASS        Broker password (default: Secret#123).
  --tls-port PORT        TLS listener port for scenarios marked encrypted (default: the
                         scenario's own server.port, e.g. 8883).
  --stats-process NAME   Process whose CPU and RSS are sampled on the server. Default is derived:
                         xmq_server for XMQ, flashmq, mosquitto, beam.smp for EMQX, java for HiveMQ,
                         and the systemd unit name when one is restarted. Name it for a broker not
                         in that list; without it such a run records no CPU or RSS.
  --out DIR              Per-scenario log directory (default: results/raw/<date-time>-xmq<V>-bench).
  --server-note TEXT     Record's Host: line. Default names the host and the profile; pass the
                         previous record's Host line to keep a series comparable.
  --client-note TEXT     Record's Client: line. Default: this host, the bound-address count, xmq_scn.
  --setup-cmd CMD        Passed to run_scenario_set.py --setup-cmd, with $XMQ_SCENARIO set.
  --note TEXT            Free-text line for the record; repeatable.
  --results-dir DIR      Results root for default raw logs and filed Bench results.
  --env NAME             Bench (default) or AWS: names the environment in the raw path and in filing.
  --file                 File the record with file_results.py --env ${{environment}} when the set succeeds.
  --skip-preflight       Do not run preflight.py on either host.
  --skip-readiness       Do not run stand_readiness.py (persistence off, Release builds). Use only
                         for an intentionally different configuration, never for a published set.
  --keep-other-brokers   Refuse to start if any broker on the server is not this bench profile.
                         By default such a broker - the systemd unit, or one left in
                         ~/.local/bin - is stopped first: the profile's restart.sh kills
                         xmq_server by name anyway, and one that keeps 1883 would be measured
                         while the record named the bench version. A systemd unit is stopped
                         through systemd, because Restart=always would bring it back.
  --stop-other-brokers   Accepted for compatibility; this is the default.
  --dry-run              Print what would run and exit; nothing is started.
  -h, --help             This.

Exit status: 0 only if the set ran to the end, wrote a record and every scenario produced a
result. A failed scenario, an unreachable server or a missing bench profile exits non-zero.
""".format(script=os.path.basename(sys.argv[0]), environment=environment)
    stream.write(text)


def die(message):
    sys.stderr.write("stand_run: " + message + "\n")
    sys.exit(1)


def parse_args(argv):
    global version, broker, bench_dir, systemd_unit, set_file, server, nic, subnet
    global first_octet, count, user, password, tls_port, stats_process, out_dir, results_dir
    global environment, server_note, client_note, setup_cmd, notes, file_results
    global dry_run, skip_preflight, skip_readiness, stop_other_brokers, existing_broker

    global _help_requested
    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg in ("-h", "--help"):
            usage()
            sys.exit(0)
        value_options = {
            "--version": lambda v: _set("version", v),
            "--broker": lambda v: _set("broker", v),
            "--bench-dir": lambda v: _set("bench_dir", v),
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
            "--results-dir": lambda v: _set("results_dir", v),
            "--env": lambda v: _set("environment", v),
            "--server-note": lambda v: _set("server_note", v),
            "--client-note": lambda v: _set("client_note", v),
            "--setup-cmd": lambda v: _set("setup_cmd", v),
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
    command = ["ssh"] + arguments + [server, remote]
    try:
        return subprocess.run(command, input=None if stdin_text is None else stdin_text.encode(),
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
    try:
        pids = [name for name in os.listdir("/proc") if name.isdigit()]
    except OSError:
        return False
    for pid in pids:
        try:
            with open("/proc/" + pid + "/comm") as f:
                if f.read().strip() == "xmq_scn":
                    return True
        except OSError:
            continue
    return False


def resolve_set():
    """Turns --set into a set file or a scenario list.

    Returns the set file when --set names one (or was omitted, leaving the default), and None
    when --set is a scenario list: names separated by '|', without extensions, each resolved to
    <name>.json next to this script.
    """
    global set_file, scenario_names
    if set_arg is None:
        return set_file
    if not set_arg:
        die("--set is empty")
    # A readable file path is a set file - the published Scenario-Set-*.txt sets and the run
    # files that name one. A scenario file (*.json) is one scenario, not a set of them.
    if not set_arg.endswith(".json"):
        for candidate in (set_arg, os.path.join(SCRIPT_DIR, set_arg)):
            if os.path.isfile(candidate) and os.access(candidate, os.R_OK):
                set_file = candidate
                return set_file
    if "|" not in set_arg and set_arg.endswith(".txt"):
        die("cannot read set file: " + set_arg)
    # Names separated by '|'; a name carries no path and no extension in the canonical form,
    # and an extension that is present is dropped rather than doubled.
    for raw in set_arg.split("|"):
        name = raw.strip()
        if not name:
            die("empty scenario name in --set: " + set_arg)
        if name.endswith(".json"):
            name = name[:-5]
        scenario_path = os.path.join(SCRIPT_DIR, name + ".json")
        if not os.path.isfile(scenario_path) or not os.access(scenario_path, os.R_OK):
            die("no scenario {0} (looked for {1})".format(name, scenario_path))
        scenario_names.append(name)
    if not scenario_names:
        die("empty scenario list in --set")
    return None


def main():
    global version, broker, bench_dir, systemd_unit, existing_broker, set_file
    global server, nic, subnet, first_octet, count, user, password, tls_port, stats_process
    global out_dir, results_dir, environment, server_note, client_note, setup_cmd
    global notes, file_results, dry_run, skip_preflight, skip_readiness, stop_other_brokers

    # xmq_runner reads run.log line by line to drive its screen, and agent_run redirects it to a
    # file: without this the messages arrive in blocks, later than they were printed.
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except (AttributeError, ValueError):
        pass

    parse_args(sys.argv[1:])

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
    # The profile is named after the version unless told otherwise: that is the convention on the
    # server, and a run that names one profile while measuring another is the mistake this script
    # exists to prevent.
    bench_dir_note = ""
    if not bench_dir:
        bench_dir = "bench-" + version
        bench_dir_note = " (from --version)"
    resolve_set()
    if not scenario_names and (not set_file or not os.path.isfile(set_file) or not os.access(set_file, os.R_OK)):
        die("cannot read set file: " + set_file)
    if existing_broker and setup_cmd:
        die("--setup-cmd is not supported when testing an existing broker")

    if socket.gethostname().split(".")[0] != "thinker10":
        sys.stderr.write("stand_run: WARNING: this is {0}, not thinker10; the client notes will say so\n".format(
            socket.gethostname().split(".")[0]))

    # A broker under systemd is restarted through its unit: there is no bench profile to check, and
    # the XMQ-specific checks below (the configuration file, the extension config, the readiness pass)
    # would refuse a broker that is not XMQ at all. The unit names are the ones the stand carries.
    # The unit is a fact about the machine, not about the broker's name: HiveMQ's is called
    # hivemq-bench on this stand and could be called anything on another, and a table of guesses in
    # this script would be wrong the first time somebody renamed one. The server is asked.
    if not systemd_unit and not existing_broker and broker.lower() != "xmq":
        broker_key = re.sub(r"[^a-z0-9-]", "", broker.lower())
        remote = ("systemctl list-unit-files --type=service --no-legend 2>/dev/null | "
                  "awk '{{print $1}}' | grep -i -- '{0}' | head -1").format(broker_key)
        candidate = ssh_out(SSH_TIMEOUT_OPTIONS, remote)
        systemd_unit = candidate[:-8] if candidate.endswith(".service") else candidate
        if not systemd_unit:
            sys.stderr.write("stand_run: no systemd unit on {0} has '{1}' in its name\n".format(server, broker_key))
            sys.stderr.write("stand_run: name the unit with --systemd-unit, or pass --existing-broker for one already running\n")
            sys.exit(1)
    # A unit named explicitly is used as given, xmq_server included: every broker on this stand is now
    # restarted through systemd, so there is no exempt broker and no bench profile in the path.

    # A broker under test needs 1883 to itself. The others are stopped through systemd rather than by
    # signal: a unit with Restart=always comes back five seconds after its process is killed, and the
    # clients would then be answered by a broker the record does not name. A bench xmq_server started
    # by a profile's restart.sh is not under systemd, so it is stopped by name as well.
    if not existing_broker and systemd_unit:
        for unit in ("xmq_server", "mosquitto", "flashmq", "hivemq"):
            if unit == systemd_unit:
                continue
            if ssh_ok(SSH_TIMEOUT_OPTIONS, "systemctl is-active --quiet {0}".format(unit)):
                if dry_run:
                    print("  dry run: would stop {0}".format(unit))
                else:
                    if not ssh_ok(SSH_OPTIONS,
                                  "sudo -n systemctl stop {0} 2>/dev/null || true".format(unit)):
                        die("could not stop {0} on {1}, and it holds 1883".format(unit, server))
                    notes.append("the {0} broker on {1} was stopped so the unit under test could use 1883".format(unit, server))
        # A process outside systemd can still hold 1883, but the unit's own process must not be killed
        # by name: systemd would see it die and restart it five seconds later, in the middle of the
        # scenario. If the unit is active, the systemctl stop above (or the restart before the first
        # scenario) is what moves it, and nothing here touches it.
        if (not ssh_ok(SSH_TIMEOUT_OPTIONS, "systemctl is-active --quiet xmq_server")
                and ssh_ok(SSH_TIMEOUT_OPTIONS, "pgrep -x xmq_server")):
            if dry_run:
                print("  dry run: would stop the bench xmq_server")
            else:
                ssh(SSH_OPTIONS, "pkill -TERM -x xmq_server")
                time.sleep(2)
                ssh(SSH_OPTIONS, "pkill -KILL -x xmq_server")
                notes.append("a bench xmq_server on {0} was stopped so the unit under test could use 1883".format(server))

    # The bench profile is the only thing that decides what the server runs, so it is checked before
    # anything is started rather than discovered at the first restart, twenty minutes in.
    remote_restart = ""
    if not existing_broker and not systemd_unit:
        remote_restart = "~/" + os.path.basename(bench_dir) + "/restart.sh"
        if not ssh_ok(SSH_TIMEOUT_OPTIONS, "test -x " + remote_restart):
            die("no executable {0} on {1}{2}: build the profile there first (cmake . && make -j8 install, then the per-version bench directory)".format(
                remote_restart, server, bench_dir_note))
        if not ssh_ok(SSH_TIMEOUT_OPTIONS, "grep -q '^' ~/{0}/xmq_server.conf".format(os.path.basename(bench_dir))):
            die("no configuration file in {0} on {1}".format(bench_dir, server))

        # The extensions are read from xmq_extensions.conf and xmq_extensions.d *beside the configuration
        # file*, not from the installed directory. A profile that has its own xmq_server.conf but no
        # extension config there has no authenticator, and with anonymous connections off it admits
        # nobody: the broker answers on 1883, the port wait passes, and every scenario fails on login.
        # That is silent for forty minutes, so it is refused here instead.
        profile_would_authenticate = ssh_out(
            SSH_TIMEOUT_OPTIONS, "bash -s -- " + os.path.basename(bench_dir),
            stdin_text="""set -u
d="$HOME/$1"
if grep -q '"allow_anonymous"[[:space:]]*:[[:space:]]*true' "$d/xmq_server.conf" 2>/dev/null; then
    echo anonymous; exit 0
fi
[ -s "$d/xmq_extensions.conf" ] && { echo yes; exit 0; }
for f in "$d"/xmq_extensions.d/*.conf; do
    [ -s "$f" ] && { echo yes; exit 0; }
done
echo no
""")
        if profile_would_authenticate == "no":
            sys.stderr.write("stand_run: {0} on {1} has no authenticator: no xmq_extensions.conf and no\n".format(bench_dir, server))
            sys.stderr.write("stand_run: non-empty xmq_extensions.d beside its xmq_server.conf, and anonymous\n")
            sys.stderr.write("stand_run: connections are off. The broker would listen and refuse every client.\n")
            die("add the node's extension config to ~/{0} (see STAND-RUNBOOK.md, 'The bench profile')".format(bench_dir))

    # A recorded figure needs the broker's CPU and memory next to it, and a run measured while
    # another client was publishing measures neither. run_scenario_set.py refuses the second of
    # those on its own; this is the first.
    if xmq_scn_running():
        die("xmq_scn is already running - another load test is in progress")

    # Port 1883 belongs to the bench broker for the duration of the run, and the profile's restart.sh
    # kills xmq_server by name, so another broker there is stopped either way. What this decides is
    # whether that happens deliberately and is written into the record, or happens by accident on the
    # first restart. A broker that keeps 1883 - the systemd unit, or one left in ~/.local/bin - makes
    # the set measure it while the record names the version in the bench directory.
    if not existing_broker and not systemd_unit:
        systemd_active = ssh_ok(SSH_TIMEOUT_OPTIONS, "systemctl is-active --quiet xmq_server")
        others = ssh_out(SSH_TIMEOUT_OPTIONS,
                         "pgrep -af xmq_server 2>/dev/null | grep -v '{0}/' | grep -v pgrep | grep -v 'bash -c' || true".format(
                             os.path.basename(bench_dir)))
        if others or systemd_active:
            if not stop_other_brokers:
                if systemd_active:
                    sys.stderr.write("stand_run: the xmq_server systemd unit is active on {0}\n".format(server))
                if others:
                    sys.stderr.write("stand_run: another broker is running on {0} and would answer on 1883:\n".format(server))
                    for line in others.split("\n"):
                        sys.stderr.write("  " + line + "\n")
                sys.stderr.write("stand_run: drop --keep-other-brokers to stop it, or stop it yourself.\n")
                sys.exit(1)
            print("== stopping other brokers on {0} ==".format(server))
            if systemd_active:
                print("  systemd unit xmq_server is active (Restart=always: SIGTERM alone would only delay it)")
            if others:
                for line in others.split("\n"):
                    print("  " + line)
            if dry_run:
                print("  dry run: would stop")
            else:
                # A unit with Restart=always comes back five seconds after its process is killed, so a
                # systemd-owned broker has to go through systemd; only a stray process takes a signal.
                if systemd_active:
                    if not ssh_ok(SSH_OPTIONS,
                                  'sudo -n systemctl stop xmq_server 2>/dev/null || systemctl --user stop xmq_server 2>/dev/null'):
                        die("the xmq_server systemd unit is active on {0} and could not be stopped".format(server))
                    notes.append("the xmq_server systemd unit on {0} was stopped for the run".format(server))
                ssh(SSH_OPTIONS, "pkill -TERM -x xmq_server")
                for _ in range(30):
                    if not ssh_ok(SSH_OPTIONS, "pgrep -x xmq_server"):
                        break
                    time.sleep(1)
                if ssh_ok(SSH_OPTIONS, "pgrep -x xmq_server"):
                    ssh(SSH_OPTIONS, "pkill -KILL -x xmq_server")
                    time.sleep(2)
                if ssh_ok(SSH_OPTIONS, "pgrep -x xmq_server"):
                    die("still running on {0} after SIGTERM and SIGKILL - stop it by hand".format(server))
                if others:
                    notes.append("other brokers on {0} were stopped before the run".format(server))

    bound_addresses = 0
    try:
        ip_result = subprocess.run(["ip", "-o", "addr", "show", "dev", nic],
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        if ip_result.returncode == 0:
            for line in ip_result.stdout.decode("utf-8", "replace").splitlines():
                if "inet {0}.".format(subnet) in line:
                    bound_addresses += 1
    except OSError:
        pass
    if bound_addresses < int(count):
        sys.stderr.write("stand_run: WARNING: {0} address(es) in {1}.x on {2}, need {3}\n".format(
            bound_addresses, subnet, nic, count))
        sys.stderr.write("stand_run:          run ./make_ip_addresses.py --iface {0} --subnet {1} --first {2} --count {3}\n".format(
            nic, subnet, first_octet, count))

    if not existing_broker and not skip_readiness and not systemd_unit:
        # Unlike preflight, these refuse the run: an enabled persistence or a Debug client changes the
        # numbers by tens of percent and looks exactly like a broker regression. stand_readiness.py
        # reads the set file's name, not its lines, for its "persist" rule: a list of names is
        # named the way a persistent set is when a chosen scenario is a persistent one.
        readiness_set = set_file
        if scenario_names:
            persistent = any("persist" in name.lower() for name in scenario_names)
            readiness_set = os.path.join(SCRIPT_DIR, "Scenario-Set-Persistent.txt" if persistent
                                                     else "Scenario-Set-List.txt")
        result = subprocess.call([os.path.join(SCRIPT_DIR, "stand_readiness.py"),
                                  "--server", server, "--set", readiness_set,
                                  "--node", os.path.basename(bench_dir)])
        if result != 0:
            sys.exit(1)

    if not skip_preflight:
        # Preflight names the limits that silently corrupted a run before. It is reported, not
        # enforced: the two checks this stand is known to miss - 55536 source ports per address
        # on the client and cleared NOTRACK rules on the server - print as NOTE, and a NOTE is
        # never a reason to reconfigure a host or to refuse to start.
        print("== preflight ==")
        output = run_captured([os.path.join(SCRIPT_DIR, "preflight.py")])
        for line in output.split("\n"):
            if re.search(r"FAIL|NOTE|warn|===", line):
                print(line)
        if not existing_broker:
            output = run_captured([os.path.join(SCRIPT_DIR, "preflight.py"), "-H", server, "-r", "server"])
            for line in output.split("\n"):
                if re.search(r"FAIL|NOTE|warn|===", line):
                    print(line)
        print("  (NOTE = known state on this stand, run proceeds; only FAIL needs attention)")

    if not out_dir:
        # The same shape the runner uses, with the script standing in for a run file: one directory
        # per run, named by the environment, the broker, the version and the start time.
        out_dir = os.path.join(results_dir, "raw", environment,
                               re.sub(r"[^A-Za-z0-9.\-]", "-", broker), version, "stand_run",
                               time.strftime("%y-%m-%d-%H:%M"))
    try:
        os.makedirs(out_dir, exist_ok=True)
    except OSError:
        die("cannot create " + out_dir)

    record = os.path.join(out_dir, "record.txt")
    ssh_stats = False
    if existing_broker:
        if not server_note:
            server_note = server + ":1883"
        # The broker is not ours to restart, but its host may still be ours to log into: /proc over ssh
        # gives the same CPU and RSS a managed run reads, whatever the broker is. Without that, XMQ
        # publishes its own figures on $SYS and run_scenario_set.py subscribes there instead.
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
        if stats_process and ssh_ok(SSH_TIMEOUT_OPTIONS, "pgrep -x '{0}' >/dev/null".format(stats_process)):
            ssh_stats = True
        if ssh_stats:
            notes.append("Existing broker; no restart between scenarios. CPU and RSS read from /proc of {0} on {1} over ssh.".format(stats_process, server))
        elif broker.lower() == "xmq":
            notes.append("Existing broker; no restart between scenarios. CPU and RSS read from its $SYS topics.")
        else:
            notes.append("Existing broker; no restart between scenarios and no CPU/RSS sampling.")
    else:
        if systemd_unit:
            if not server_note:
                server_note = "{0}; systemd unit {1}; MQTT1883".format(server, systemd_unit)
        else:
            if not server_note:
                server_note = "{0}; bench profile {1}; MQTT1883".format(server, bench_dir)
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

    cmd = [os.path.join(SCRIPT_DIR, "run_scenario_set.py")]
    if scenario_names:
        for name in scenario_names:
            cmd += ["--scenario", name]
    else:
        cmd.append(set_file)
    cmd += ["--wait-for", "{0}:1883".format(server),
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
            cmd += ["--stats-host", server, "--stats-process", stats_process]
    else:
        if systemd_unit:
            restart_cmd = "ssh -o BatchMode=yes {0} sudo -n systemctl restart {1}".format(server, systemd_unit)
            # The sampler reads /proc for the broker's CPU and RSS, and the default name is the XMQ
            # binary: without this a Mosquitto run records "no process named xmq_server" instead of the
            # figures the record exists to carry.
            if not stats_process:
                if systemd_unit.startswith("hivemq"):
                    stats_process = "java"
                else:
                    stats_process = systemd_unit
        else:
            restart_cmd = "ssh -o BatchMode=yes {0} {1}".format(server, remote_restart)
        cmd += ["--restart-cmd", restart_cmd, "--stats-host", server]
        if stats_process:
            cmd += ["--stats-process", stats_process]
    if setup_cmd:
        cmd += ["--setup-cmd", setup_cmd]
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
        print("  endpoint   : {0}:1883 (already running)".format(server))
    else:
        if systemd_unit:
            print("  unit       : {0} on {1}".format(systemd_unit, server))
        else:
            print("  profile    : {0} on {1}".format(bench_dir, server))
        print("  restart    : {0}".format(restart_cmd))
    if tls_port:
        print("  TLS port   : {0}".format(tls_port))
    if scenario_names:
        print("  scenarios  : {0}".format(", ".join(name + ".json" for name in scenario_names)))
    else:
        print("  set        : {0}".format(set_file))
    print("  logs       : {0}".format(out_dir))
    print("  record     : {0}".format(record))

    if dry_run:
        print("== dry run, not starting ==")
        sys.stdout.write("".join("  {0} ".format(bash_quote(a)) for a in cmd[:-1] + ["<redacted>"]))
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
        if subprocess.call([os.path.join(SCRIPT_DIR, "file_results.py"), "--env", environment,
                            "--results-dir", results_dir, record]) != 0:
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
