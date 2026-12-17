#!/usr/bin/env python3
# Full client-side load test pipeline, safe to run right after login on a
# client box VM: checks the server is reachable, optionally applies client OS
# tuning, brings up the secondary bind IPs, then runs xmq_scn. Assumes
# xmq_server is already running on the server host (see 1M-Connection-Test-Plan.md).
#
# The server host and port can be optionally defined by the environment variables
# XMQ_SERVER_HOST, XMQ_SERVER_PORT and XMQ_SERVER_TLS_PORT that change the script defaults.
#
# The creation of the extra IP addresses can be optionally defined by the environment variables
# XMQ_CLIENT_SUBNET, XMQ_CLIENT_FIRST, and XMQ_CLIENT_COUNT.
#
# The example environment setup is init_environment_aws.sh.
# It can be customized per clients's server host so the scenario files don't require
# any changes.

import json
import os
import sys
import socket
import subprocess
import platform


def usage(stream=None):
    if stream is None:
        stream = sys.stdout
    script_name = os.path.basename(sys.argv[0])
    subnet_env = os.environ.get("XMQ_CLIENT_SUBNET", "172.31.14")
    first_env = os.environ.get("XMQ_CLIENT_FIRST", "150")
    count_env = os.environ.get("XMQ_CLIENT_COUNT", "29")
    server_host = os.environ.get("XMQ_SERVER_HOST", "")
    server_port = os.environ.get("XMQ_SERVER_PORT", "1883")
    user = os.environ.get("XMQ_CLIENT_USER", "")
    password = os.environ.get("XMQ_CLIENT_PASSWORD", "")
    text = (
        "Usage: {script} [options] <scenario file.json>\n"
        "\n"
        "Client identity / scenario:\n"
        "  --id-prefix PREFIX        xmq_scn --id-prefix, e.g. vm1- or vm2- (default: vm1-).\n"
        "  --scenario FILE           Scenario JSON, relative to to this directory or absolute path.\n"
        "\n"
        "Secondary-IP setup (passed through to make_ip_addresses.py):\n"
        "  --iface IFACE             Interface to bind to, default: autodetect.\n"
        "  --subnet SUBNET           Subnet to bind to, default: 172.31.14 or {subnet}.\n"
        "  --prefix-len LEN          Subnet prefix length, default: 24.\n"
        "  --first OCTET             Subnet bind first IP address octet, default: 150 or {first}.\n"
        "  --count N                 The number of IP addresses to bind to, default: 29 or {count}.\n"
        "  --skip-ip-setup           Don't run make_ip_addresses.py (e.g. already done this session).\n"
        "\n"
        "OS tuning:\n"
        "  --apply-sysctl            Apply client sysctl tuning (default: skipped, assumed already done).\n"
        "\n"
        "Output:\n"
        "  -R, --progress            Show progress bar(s) (default).\n"
        "      --no-progress         Hide progress bar(s).\n"
        "      --output MODE         Passed to xmq_scn: 'runner' writes one INTERVAL line per closed\n"
        "                            interval instead of the bar (implies no progress bar), 'terminal'\n"
        "                            draws the bar. 'runner' and --progress are refused together.\n"
        "  -v, --verbose             Print more details.\n"
        "\n"
        "Scenario overrides (passed through to xmq_scn; omit to use the scenario file's own values):\n"
        "  -h, --host N              Override server host (default: {server_host}).\n"
        "  -p, --port N              Override server port (default: the scenario's server.port, or\n"
        "                            1883; overrides the TLS port too unless --tls-port is given).\n"
        "      --tls-port N          Override the server port of scenarios marked encrypted\n"
        "                            (default: XMQ_SERVER_TLS_PORT, otherwise --port, otherwise\n"
        "                            the scenario's own server.port).\n"
        "  -u, --user <username>     Username for the server (default: {user}).\n"
        "  -P, --password <password> Password for the server (default: {password}).\n"
        "  -r, --connection-rate N   Client connection rate.\n"
        "  -q, --qos N               Client connection QOS.\n"
        "  -x, --payload-size N      Client PUBLISH message payload size.\n"
        "  -k, --keep-alive SECONDS  Client keep alive, seconds.\n"
        "  --duration SECONDS        Limit test duration to, seconds.\n"
        "  --max-inflight N          Cap each client's un-acked QoS1/2 messages (throttles publishers against\n"
        "                            their own ack latency instead of a broker that can't keep up)\n"
        "\n"
        "  -h, --help                Show this help.\n"
    ).format(
        script=script_name,
        subnet=subnet_env,
        first=first_env,
        count=count_env,
        server_host=server_host,
        server_port=server_port,
        user=user,
        password=password,
    )
    stream.write(text)


def _die_unknown(option):
    sys.stderr.write("Unknown option: {0}\n".format(option))
    usage()
    sys.exit(1)


def parse_args(argv):
    id_prefix = os.environ.get("XMQ_CLIENT_PREFIX", "vm1-")
    scenario = "100K-Connections-2500-rate.json"
    iface = ""
    subnet = os.environ.get("XMQ_CLIENT_SUBNET", "172.31.14")
    prefix_len = 24
    first = os.environ.get("XMQ_CLIENT_FIRST", "150")
    count = os.environ.get("XMQ_CLIENT_COUNT", "29")
    skip_ip_setup = False
    apply_sysctl = False
    progress = True
    output = ""
    verbose = False
    server_host = os.environ.get("XMQ_SERVER_HOST", "")
    server_port = os.environ.get("XMQ_SERVER_PORT", "")
    tls_port = os.environ.get("XMQ_SERVER_TLS_PORT", "")
    user = os.environ.get("XMQ_CLIENT_USER", "")
    password = os.environ.get("XMQ_CLIENT_PASSWORD", "")
    connection_rate = ""
    qos = "1"
    payload_size = ""
    keep_alive = ""
    duration = ""
    max_inflight = ""

    i = 0
    n = len(argv)
    while i < n:
        arg = argv[i]
        if arg == "--help":
            usage()
            sys.exit(0)
        elif arg in ("-i", "--id-prefix"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            id_prefix = argv[i]
        elif arg in ("-s", "--scenario"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            scenario = argv[i]
        elif arg == "--iface":
            i += 1
            if i >= n:
                _die_unknown(arg)
            iface = argv[i]
        elif arg == "--subnet":
            i += 1
            if i >= n:
                _die_unknown(arg)
            subnet = argv[i]
        elif arg == "--prefix-len":
            i += 1
            if i >= n:
                _die_unknown(arg)
            prefix_len = argv[i]
        elif arg == "--first":
            i += 1
            if i >= n:
                _die_unknown(arg)
            first = argv[i]
        elif arg == "--count":
            i += 1
            if i >= n:
                _die_unknown(arg)
            count = argv[i]
        elif arg == "--skip-ip-setup":
            skip_ip_setup = True
        elif arg == "--apply-sysctl":
            apply_sysctl = True
        elif arg in ("-h", "--host"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            server_host = argv[i]
        elif arg in ("-p", "--port"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            server_port = argv[i]
        elif arg == "--tls-port":
            i += 1
            if i >= n:
                _die_unknown(arg)
            tls_port = argv[i]
        elif arg in ("-r", "--connection-rate"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            connection_rate = argv[i]
        elif arg in ("-q", "--qos"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            qos = argv[i]
        elif arg in ("-x", "--payload-size"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            payload_size = argv[i]
        elif arg in ("-k", "--keep-alive"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            keep_alive = argv[i]
        elif arg in ("-d", "--duration"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            duration = argv[i]
        elif arg in ("-v", "--verbose"):
            verbose = True
        elif arg in ("-u", "--user"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            user = argv[i]
        elif arg in ("-P", "--password"):
            i += 1
            if i >= n:
                _die_unknown(arg)
            password = argv[i]
        elif arg in ("-R", "--progress"):
            progress = True
        elif arg == "--no-progress":
            progress = False
        elif arg == "--output":
            i += 1
            if i >= n:
                _die_unknown(arg)
            output = argv[i]
        elif arg == "--max-inflight":
            i += 1
            if i >= n:
                _die_unknown(arg)
            max_inflight = argv[i]
        elif arg.endswith(".json"):
            scenario = arg
        else:
            _die_unknown(arg)
        i += 1

    return {
        "id_prefix": id_prefix,
        "scenario": scenario,
        "iface": iface,
        "subnet": subnet,
        "prefix_len": prefix_len,
        "first": first,
        "count": count,
        "skip_ip_setup": skip_ip_setup,
        "apply_sysctl": apply_sysctl,
        "progress": progress,
        "output": output,
        "verbose": verbose,
        "server_host": server_host,
        "server_port": server_port,
        "tls_port": tls_port,
        "user": user,
        "password": password,
        "connection_rate": connection_rate,
        "qos": qos,
        "payload_size": payload_size,
        "keep_alive": keep_alive,
        "duration": duration,
        "max_inflight": max_inflight,
    }


def main():
    # run.log and the runner's screen are files: without this the lines below sit in a buffer and
    # appear in chunks, where bash wrote each one as it happened.
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except (AttributeError, ValueError):
        pass

    args = parse_args(sys.argv[1:])
    script_dir = os.path.dirname(os.path.abspath(__file__))

    scenario = args["scenario"]
    scenario_path = scenario

    # 1. Server host must be set (by -h or XMQ_SERVER_HOST).
    if not args["server_host"]:
        sys.stderr.write("Could not read server hostname from {0}\n".format(scenario_path))
        sys.exit(1)

    server_host = args["server_host"]

    # How a scenario connects belongs to the scenario file: "encrypted": true selects TLS and the
    # scenario's server.port is the listener to use. A port given on the command line (or by
    # XMQ_SERVER_PORT) still overrides it, as it always did; --tls-port overrides the port of an
    # encrypted scenario without touching the plain scenarios running beside it in the same set.
    scenario_encrypted = False
    scenario_port = ""
    for candidate in (scenario_path, os.path.join(script_dir, scenario_path)):
        try:
            with open(candidate, encoding='utf-8') as f:
                scenario_data = json.load(f)
            if isinstance(scenario_data, dict):
                scenario_encrypted = bool(scenario_data.get("encrypted", False))
                server_data = scenario_data.get("server")
                if isinstance(server_data, dict) and server_data.get("port") is not None:
                    scenario_port = str(server_data["port"])
            break
        except (OSError, ValueError):
            continue

    port_override = ""
    if scenario_encrypted and args["tls_port"]:
        port_override = args["tls_port"]
    elif args["server_port"]:
        port_override = args["server_port"]
    server_port = port_override or scenario_port or "1883"

    # 2. TCP reachability check. A port that is not a number cannot be reached either, and the
    # message is the one bash printed for it.
    try:
        port_number = int(server_port)
    except ValueError:
        port_number = None
    reachable = False
    if port_number is not None:
        try:
            socket.create_connection((server_host, port_number), timeout=5).close()
            reachable = True
        except OSError:
            reachable = False
    if not reachable:
        sys.stderr.write(
            "Cannot reach {0}:{1} \u2014 is xmq_server running on the server host?\n".format(
                server_host, server_port))
        sys.exit(1)

    if platform.system() == "Linux":
        import resource

        # 3. Sysctl tuning (--apply-sysctl).
        if args["apply_sysctl"]:
            prefix = [] if os.geteuid() == 0 else ["sudo"]
            for kv in ("net.ipv4.ip_local_port_range=1024 65535",
                       "net.ipv4.tcp_tw_reuse=1",
                       "net.ipv4.tcp_max_tw_buckets=2000000",
                       "fs.nr_open=2000000"):
                try:
                    result = subprocess.run(prefix + ["sysctl", "-w", kv],
                                            capture_output=True, text=True)
                except OSError as error:
                    sys.stderr.write("{0}: command not found\n".format(
                        getattr(error, "filename", None) or prefix[0] or "sysctl"))
                    sys.exit(127)
                if result.stdout:
                    sys.stdout.write(result.stdout)
                if result.stderr:
                    sys.stderr.write(result.stderr)
                if result.returncode != 0:
                    sys.exit(result.returncode)

        # 4. Raise the open-file limit.
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        if soft < 2000000:
            try:
                resource.setrlimit(resource.RLIMIT_NOFILE, (2000000, 2000000))
            except (ValueError, OSError):
                try:
                    resource.setrlimit(resource.RLIMIT_NOFILE, (2000000, hard))
                except (ValueError, OSError):
                    sys.stderr.write(
                        "   warning: could not raise ulimit -n to 2000000 (current: {0}); "
                        "set LimitNOFILE in a systemd unit or /etc/security/limits.conf\n".format(soft))
    else:
        if args["apply_sysctl"]:
            sys.stderr.write(
                "sysctl tuning is not supported on this platform; skipping.\n")

    # 5. Secondary IP setup.
    if not args["skip_ip_setup"]:
        if args["verbose"]:
            print("Setting up secondary IP addresses:")
        ip_cmd = [sys.executable, os.path.join(script_dir, "make_ip_addresses.py"),
                  "-s", args["subnet"],
                  "-p", str(args["prefix_len"]),
                  "-f", args["first"],
                  "-c", args["count"]]
        if args["iface"]:
            ip_cmd += ["-i", args["iface"]]
        if args["verbose"]:
            ip_cmd += ["-v"]
        # Inherited output: make_ip_addresses.py prints each address as it adds it, and that is
        # the only sign of progress on a hundred-address setup.
        ip_result = subprocess.run(ip_cmd)
        if ip_result.returncode != 0:
            sys.exit(ip_result.returncode)
    elif platform.system() == "Linux":
        # Skipped, so the addresses had better be there already. Without them
        # xmq_scn binds what is left - one address, about 28,000 ports - and
        # every run past that many connections fails with "Server not available",
        # which reads like the broker's fault. Two whole bench sets were lost
        # that way.
        sys.path.insert(0, script_dir)
        from make_ip_addresses import existing_addresses
        existing = existing_addresses(subnet=args["subnet"])
        missing = 0
        try:
            first_int = int(args["first"])
        except ValueError:
            # bash died here with "abc: unbound variable" from the arithmetic; name the option.
            sys.stderr.write("run_load_test: --first {0!r} is not a number\n".format(args["first"]))
            sys.exit(1)
        try:
            count_int = int(args["count"])
        except ValueError:
            sys.stderr.write("run_load_test: --count {0!r} is not a number\n".format(args["count"]))
            sys.exit(1)
        last = first_int + count_int - 1
        for i in range(first_int, last + 1):
            if "{0}.{1}".format(args["subnet"], i) not in existing:
                missing += 1
        if missing > 0:
            sys.stderr.write(
                "{0} of the {1} source addresses {2}.{3}-{4} are not configured; "
                "drop --skip-ip-setup or run make_ip_addresses.py first\n".format(
                    missing, count_int, args["subnet"], args["first"], last))
            sys.exit(1)

    # 6. Build the xmq_scn argument list (same order as the original script).
    bind_mask = "{0}.{1}/{2}".format(args["subnet"], args["first"], args["prefix_len"])
    xmq_scn_args = ["--scenario", scenario_path,
                    "--bind-to-interfaces", bind_mask,
                    "--id-prefix", args["id_prefix"]]
    if args["server_host"]:
        xmq_scn_args += ["-h", args["server_host"]]
    if port_override:
        xmq_scn_args += ["-p", port_override]
    if args["user"]:
        xmq_scn_args += ["-u", args["user"]]
    if args["password"]:
        xmq_scn_args += ["-P", args["password"]]
    if args["connection_rate"]:
        xmq_scn_args += ["--connection-rate", args["connection_rate"]]
    if args["qos"]:
        xmq_scn_args += ["--qos", args["qos"]]
    if args["payload_size"]:
        xmq_scn_args += ["--payload-size", args["payload_size"]]
    if args["keep_alive"]:
        xmq_scn_args += ["--keep-alive", args["keep_alive"]]
    if args["duration"]:
        xmq_scn_args += ["--duration", args["duration"]]
    if args["output"]:
        xmq_scn_args += ["--output", args["output"]]
    if args["progress"] and args["output"] != "runner":
        xmq_scn_args.append("--progress")
    if args["max_inflight"]:
        xmq_scn_args += ["--max-inflight", args["max_inflight"]]
    if args["verbose"]:
        xmq_scn_args.append("--verbose")

    # 7. XMQ_SCN_EXTRA: whitespace-split, appended verbatim (no shlex).
    extra = os.environ.get("XMQ_SCN_EXTRA", "")
    if extra:
        xmq_scn_args += extra.split()

    # 8. Run xmq_scn; its exit code is this script's exit code. Its stdout and stderr are
    # inherited, not captured: a set runs for forty minutes, and the progress bar, the interval
    # lines and whatever the client warns about have to appear while it runs, in run.log and on
    # the runner's screen. Capturing them showed a silent run and a burst at the end.
    print("Executing:  xmq_scn {0}".format(" ".join(xmq_scn_args)))
    try:
        result = subprocess.run(["xmq_scn"] + xmq_scn_args)
    except OSError as error:
        sys.stderr.write("{0}: command not found\n".format(
            getattr(error, "filename", None) or "xmq_scn"))
        sys.exit(127)
    sys.exit(result.returncode)


if __name__ == "__main__":
    main()
