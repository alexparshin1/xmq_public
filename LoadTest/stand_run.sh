#!/usr/bin/env bash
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
#   ./stand_run.sh --version 1.1.2
#   ./stand_run.sh --version 1.1.2 --file
#   ./stand_run.sh --version 1.1.2 --dry-run
#   ./stand_run.sh --version 1.1.2 --bench-dir bench-1.1.2-smoke   # profile not named after it
#
# It runs the whole set (Scenario-Set-Bench.txt by default), restarts the broker before every
# scenario, waits for it to carry a message, samples its CPU and RSS, watches the client NIC,
# writes a record, and - with --file - files the record into results/Bench/<version>/.
#
# It does not decide whether the numbers are good. Read the summary it prints at the end and
# compare with results/Bench/<previous version>/ before filing by hand; --file is there for the
# case where that comparison has already been made.
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

version=""
broker=""
bench_dir=""
set_file="$SCRIPT_DIR/Scenario-Set-Bench.txt"
server="thinker11"
nic="enp86s0"
subnet="10.1.1"
first_octet="150"
count="29"
systemd_unit=""
# Process whose /proc CPU and RSS the sampler reads on the server; empty means "derive it from the
# broker name or the systemd unit". Only --stats-process sets it directly.
stats_process=""
user="user"
password="Secret#123"
out_dir=""
results_dir="$SCRIPT_DIR/results"
# Bench (home stand) or AWS: the two are different instruments, and a record must say which.
environment="Bench"
server_note=""
client_note=""
setup_cmd=""
file_results=0
dry_run=0
skip_preflight=0
skip_readiness=0
stop_other_brokers=1
existing_broker=1
declare -a notes=()

usage() {
    cat <<EOF
Usage: $(basename "$0") --version V [options]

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
  --set FILE             Scenario set to run (default: Scenario-Set-Bench.txt next to this script).
  --server HOST          Server host (default: thinker11).
  --nic IFACE            Client NIC to watch for drops (default: enp86s0).
  --subnet NET           Client source subnet (default: 10.1.1).
  --first OCTET          First host octet in that subnet (default: 150).
  --count N              Number of source addresses (default: 29).
  --user NAME            Broker account (default: user).
  --password PASS        Broker password (default: Secret#123).
  --stats-process NAME   Process whose CPU and RSS are sampled on the server. Default is derived:
                         xmq_server for XMQ, flashmq, mosquitto, beam.smp for EMQX, java for HiveMQ,
                         and the systemd unit name when one is restarted. Name it for a broker not
                         in that list; without it such a run records no CPU or RSS.
  --out DIR              Per-scenario log directory (default: results/raw/<date-time>-xmq<V>-bench).
  --server-note TEXT     Record's Host: line. Default describes the version and profile; pass the
                         previous record's Host line to keep a series comparable.
  --client-note TEXT     Record's Client: line. Default: this host, the bound-address count, xmq_scn.
  --setup-cmd CMD        Passed to run_scenario_set.sh --setup-cmd, with \$XMQ_SCENARIO set.
  --note TEXT            Free-text line for the record; repeatable.
  --results-dir DIR      Results root for default raw logs and filed Bench results.
  --env NAME             Bench (default) or AWS: names the environment in the raw path and in filing.
  --file                 File the record with file_results.py --env \${environment} when the set succeeds.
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
EOF
}

die() { echo "stand_run: $*" >&2; exit 1; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --version)     version="$2"; shift 2 ;;
        --broker)      broker="$2"; shift 2 ;;
        --bench-dir)   bench_dir="$2"; shift 2 ;;
        --systemd-unit) systemd_unit="$2"; shift 2 ;;
        --set)         set_file="$2"; shift 2 ;;
        --server)      server="$2"; shift 2 ;;
        --nic)         nic="$2"; shift 2 ;;
        --subnet)      subnet="$2"; shift 2 ;;
        --first)       first_octet="$2"; shift 2 ;;
        --count)       count="$2"; shift 2 ;;
        --user)        user="$2"; shift 2 ;;
        --password)    password="$2"; shift 2 ;;
        --stats-process) stats_process="$2"; shift 2 ;;
        --out)         out_dir="$2"; shift 2 ;;
        --results-dir) results_dir="$2"; shift 2 ;;
        --env)         environment="$2"; shift 2 ;;
        --server-note) server_note="$2"; shift 2 ;;
        --client-note) client_note="$2"; shift 2 ;;
        --setup-cmd)   setup_cmd="$2"; shift 2 ;;
        --note)        notes+=("$2"); shift 2 ;;
        --file)        file_results=1; shift ;;
        --skip-preflight) skip_preflight=1; shift ;;
        --skip-readiness) skip_readiness=1; shift ;;
        --stop-other-brokers) stop_other_brokers=1; shift ;;
        --keep-other-brokers) stop_other_brokers=0; shift ;;
        --existing-broker) existing_broker=1; shift ;;
        --managed-profile) existing_broker=0; shift ;;
        --dry-run)     dry_run=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             echo "stand_run: unknown option $1" >&2; usage >&2; exit 2 ;;
    esac
done

# Naming a unit is the whole statement that the broker is to be restarted before each scenario:
# the endpoint is then managed, not an already-running one, and it must not fall back to the
# existing-broker path just because that is the default.
[[ -n "$systemd_unit" ]] && existing_broker=0

[[ -n "$version" ]]   || { usage >&2; die "--version is required"; }
[[ -n "$broker" ]] || broker="XMQ"
[[ "$broker" != */* && "$broker" != *..* ]] || die "invalid broker name: $broker"
# The profile is named after the version unless told otherwise: that is the convention on the
# server, and a run that names one profile while measuring another is the mistake this script
# exists to prevent.
bench_dir_note=""
[[ -n "$bench_dir" ]] || { bench_dir="bench-$version"; bench_dir_note=" (from --version)"; }
[[ -r "$set_file" ]]  || die "cannot read set file: $set_file"
if (( existing_broker )) && [[ -n "$setup_cmd" ]]; then
    die "--setup-cmd is not supported when testing an existing broker"
fi

[[ "$(hostname -s)" == "thinker10" ]] ||
    echo "stand_run: WARNING: this is $(hostname -s), not thinker10; the client notes will say so" >&2

# A broker under systemd is restarted through its unit: there is no bench profile to check, and
# the XMQ-specific checks below (the configuration file, the extension config, the readiness pass)
# would refuse a broker that is not XMQ at all. The unit names are the ones the stand carries.
# The unit is a fact about the machine, not about the broker's name: HiveMQ's is called
# hivemq-bench on this stand and could be called anything on another, and a table of guesses in
# this script would be wrong the first time somebody renamed one. The server is asked.
if [[ -z "$systemd_unit" ]] && (( ! existing_broker )) && [[ "${broker,,}" != "xmq" ]]; then
    broker_key=$(printf '%s' "${broker,,}" | tr -cd 'a-z0-9-')
    candidate=$(ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" \
        "systemctl list-unit-files --type=service --no-legend 2>/dev/null | awk '{print \$1}' | grep -i -- '$broker_key' | head -1") || true
    systemd_unit="${candidate%.service}"
    if [[ -z "$systemd_unit" ]]; then
        echo "stand_run: no systemd unit on $server has '$broker_key' in its name" >&2
        echo "stand_run: name the unit with --systemd-unit, or pass --existing-broker for one already running" >&2
        exit 1
    fi
fi
# A unit named explicitly is used as given, xmq_server included: every broker on this stand is now
# restarted through systemd, so there is no exempt broker and no bench profile in the path.

# A broker under test needs 1883 to itself. The others are stopped through systemd rather than by
# signal: a unit with Restart=always comes back five seconds after its process is killed, and the
# clients would then be answered by a broker the record does not name. A bench xmq_server started
# by a profile's restart.sh is not under systemd, so it is stopped by name as well.
if (( ! existing_broker )) && [[ -n "$systemd_unit" ]]; then
    for unit in xmq_server mosquitto flashmq hivemq; do
        [[ "$unit" == "$systemd_unit" ]] && continue
        if ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" "systemctl is-active --quiet $unit" >/dev/null 2>&1; then
            if (( dry_run )); then
                echo "  dry run: would stop $unit"
            else
                ssh -o BatchMode=yes "$server" "sudo -n systemctl stop $unit 2>/dev/null || true" \
                    || die "could not stop $unit on $server, and it holds 1883"
                notes+=("the $unit broker on $server was stopped so the unit under test could use 1883")
            fi
        fi
    done
    # A process outside systemd can still hold 1883, but the unit's own process must not be killed
    # by name: systemd would see it die and restart it five seconds later, in the middle of the
    # scenario. If the unit is active, the systemctl stop above (or the restart before the first
    # scenario) is what moves it, and nothing here touches it.
    if ! ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" 'systemctl is-active --quiet xmq_server' >/dev/null 2>&1 &&
       ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" 'pgrep -x xmq_server' >/dev/null 2>&1; then
        if (( dry_run )); then
            echo "  dry run: would stop the bench xmq_server"
        else
            ssh -o BatchMode=yes "$server" 'pkill -TERM -x xmq_server' >/dev/null 2>&1 || true
            sleep 2
            ssh -o BatchMode=yes "$server" 'pkill -KILL -x xmq_server' >/dev/null 2>&1 || true
            notes+=("a bench xmq_server on $server was stopped so the unit under test could use 1883")
        fi
    fi
fi

# The bench profile is the only thing that decides what the server runs, so it is checked before
# anything is started rather than discovered at the first restart, twenty minutes in.
if (( ! existing_broker )) && [[ -z "$systemd_unit" ]]; then
remote_restart="~/$(basename "$bench_dir")/restart.sh"
if ! ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" "test -x $remote_restart"; then
    die "no executable $remote_restart on $server$bench_dir_note: build the profile there first (cmake . && make -j8 install, then the per-version bench directory)"
fi
if ! ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" "grep -q '^' ~/$(basename "$bench_dir")/xmq_server.conf"; then
    die "no configuration file in $bench_dir on $server"
fi

# The extensions are read from xmq_extensions.conf and xmq_extensions.d *beside the configuration
# file*, not from the installed directory. A profile that has its own xmq_server.conf but no
# extension config there has no authenticator, and with anonymous connections off it admits
# nobody: the broker answers on 1883, the port wait passes, and every scenario fails on login.
# That is silent for forty minutes, so it is refused here instead.
profile_would_authenticate=$(ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" bash -s -- \
        "$(basename "$bench_dir")" <<'EOF'
set -u
d="$HOME/$1"
if grep -q '"allow_anonymous"[[:space:]]*:[[:space:]]*true' "$d/xmq_server.conf" 2>/dev/null; then
    echo anonymous; exit 0
fi
[ -s "$d/xmq_extensions.conf" ] && { echo yes; exit 0; }
for f in "$d"/xmq_extensions.d/*.conf; do
    [ -s "$f" ] && { echo yes; exit 0; }
done
echo no
EOF
)
if [[ "$profile_would_authenticate" == "no" ]]; then
    echo "stand_run: $bench_dir on $server has no authenticator: no xmq_extensions.conf and no" >&2
    echo "stand_run: non-empty xmq_extensions.d beside its xmq_server.conf, and anonymous" >&2
    echo "stand_run: connections are off. The broker would listen and refuse every client." >&2
    die "add the node's extension config to ~/$bench_dir (see STAND-RUNBOOK.md, 'The bench profile')"
fi
fi

# A recorded figure needs the broker's CPU and memory next to it, and a run measured while
# another client was publishing measures neither. run_scenario_set.sh refuses the second of
# those on its own; this is the first.
pgrep -x xmq_scn >/dev/null && die "xmq_scn is already running - another load test is in progress"

# Port 1883 belongs to the bench broker for the duration of the run, and the profile's restart.sh
# kills xmq_server by name, so another broker there is stopped either way. What this decides is
# whether that happens deliberately and is written into the record, or happens by accident on the
# first restart. A broker that keeps 1883 - the systemd unit, or one left in ~/.local/bin - makes
# the set measure it while the record names the version in the bench directory.
if (( ! existing_broker )) && [[ -z "$systemd_unit" ]]; then
systemd_active=0
ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" 'systemctl is-active --quiet xmq_server' >/dev/null 2>&1 \
    && systemd_active=1
others=$(ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" \
    "pgrep -af xmq_server 2>/dev/null | grep -v '$(basename "$bench_dir")/' | grep -v pgrep | grep -v 'bash -c' || true")
if [[ -n "$others" ]] || (( systemd_active )); then
    if (( ! stop_other_brokers )); then
        (( systemd_active )) && echo "stand_run: the xmq_server systemd unit is active on $server" >&2
        [[ -n "$others" ]] && { echo "stand_run: another broker is running on $server and would answer on 1883:" >&2
                                echo "$others" | sed 's/^/  /' >&2; }
        echo "stand_run: drop --keep-other-brokers to stop it, or stop it yourself." >&2
        exit 1
    fi
    echo "== stopping other brokers on $server =="
    (( systemd_active )) && echo "  systemd unit xmq_server is active (Restart=always: SIGTERM alone would only delay it)"
    [[ -n "$others" ]] && echo "$others" | sed 's/^/  /'
    if (( dry_run )); then
        echo "  dry run: would stop"
    else
        # A unit with Restart=always comes back five seconds after its process is killed, so a
        # systemd-owned broker has to go through systemd; only a stray process takes a signal.
        if (( systemd_active )); then
            ssh -o BatchMode=yes "$server" \
                'sudo -n systemctl stop xmq_server 2>/dev/null || systemctl --user stop xmq_server 2>/dev/null' \
                || die "the xmq_server systemd unit is active on $server and could not be stopped"
            notes+=("the xmq_server systemd unit on $server was stopped for the run")
        fi
        ssh -o BatchMode=yes "$server" 'pkill -TERM -x xmq_server' >/dev/null 2>&1 || true
        for _ in $(seq 1 30); do
            ssh -o BatchMode=yes "$server" 'pgrep -x xmq_server' >/dev/null 2>&1 || break
            sleep 1
        done
        if ssh -o BatchMode=yes "$server" 'pgrep -x xmq_server' >/dev/null 2>&1; then
            ssh -o BatchMode=yes "$server" 'pkill -KILL -x xmq_server' >/dev/null 2>&1 || true
            sleep 2
        fi
        if ssh -o BatchMode=yes "$server" 'pgrep -x xmq_server' >/dev/null 2>&1; then
            die "still running on $server after SIGTERM and SIGKILL - stop it by hand"
        fi
        if [[ -n "$others" ]]; then
            notes+=("other brokers on $server were stopped before the run")
        fi
    fi
fi
fi

bound_addresses=$(ip -o addr show dev "$nic" 2>/dev/null | grep -c "inet $subnet\." || true)
if (( bound_addresses < count )); then
    echo "stand_run: WARNING: $bound_addresses address(es) in $subnet.x on $nic, need $count" >&2
    echo "stand_run:          run ./make_ip_addresses.sh --iface $nic --subnet $subnet --first $first_octet --count $count" >&2
fi

if (( ! existing_broker && ! skip_readiness )) && [[ -z "$systemd_unit" ]]; then
    # Unlike preflight, these refuse the run: an enabled persistence or a Debug client changes the
    # numbers by tens of percent and looks exactly like a broker regression.
    "$SCRIPT_DIR/stand_readiness.py" --server "$server" --set "$set_file" || exit 1
fi

if (( ! skip_preflight )); then
    # Preflight names the limits that silently corrupted a run before. It is reported, not
    # enforced: the two checks this stand is known to miss - 55536 source ports per address
    # on the client and cleared NOTRACK rules on the server - print as NOTE, and a NOTE is
    # never a reason to reconfigure a host or to refuse to start.
    echo "== preflight =="
    output=$("$SCRIPT_DIR/preflight.py" 2>&1)
    echo "$output" | grep -E "FAIL|NOTE|warn|===" || true
    if (( ! existing_broker )); then
        output=$("$SCRIPT_DIR/preflight.py" -H "$server" -r server 2>&1)
        echo "$output" | grep -E "FAIL|NOTE|warn|===" || true
    fi
    echo "  (NOTE = known state on this stand, run proceeds; only FAIL needs attention)"
fi

if [[ -z "$out_dir" ]]; then
    # The same shape the runner uses, with the script standing in for a run file: one directory
    # per run, named by the environment, the broker, the version and the start time.
    out_dir="$results_dir/raw/$environment/${broker//[^[:alnum:].-]/-}/$version/stand_run/$(date +%y-%m-%d-%H:%M)"
fi
mkdir -p "$out_dir" || die "cannot create $out_dir"

record="$out_dir/record.txt"
ssh_stats=0
if (( existing_broker )); then
    [[ -n "$server_note" ]] || server_note="$server:1883; $broker $version"
    # The broker is not ours to restart, but its host may still be ours to log into: /proc over ssh
    # gives the same CPU and RSS a managed run reads, whatever the broker is. Without that, XMQ
    # publishes its own figures on $SYS and run_scenario_set.sh subscribes there instead.
    if [[ -z "$stats_process" ]]; then
        case "${broker,,}" in
            xmq)       stats_process="xmq_server" ;;
            flashmq)   stats_process="flashmq" ;;
            mosquitto) stats_process="mosquitto" ;;
            emqx)      stats_process="beam.smp" ;;
            hivemq*)   stats_process="java" ;;
        esac
    fi
    if [[ -n "$stats_process" ]] && ssh -o BatchMode=yes -o ConnectTimeout=10 "$server" true 2>/dev/null; then
        ssh_stats=1
    fi
    if (( ssh_stats )); then
        notes+=("Existing broker; no restart between scenarios. CPU and RSS read from /proc of $stats_process on $server over ssh.")
    elif [[ "${broker,,}" == "xmq" ]]; then
        notes+=("Existing broker; no restart between scenarios. CPU and RSS read from its \$SYS topics.")
    else
        notes+=("Existing broker; no restart between scenarios and no CPU/RSS sampling.")
    fi
else
    if [[ -n "$systemd_unit" ]]; then
        [[ -n "$server_note" ]] || server_note="$server; $broker $version; systemd unit $systemd_unit; MQTT1883"
    else
        [[ -n "$server_note" ]] || server_note="$server; $broker $version; bench profile $bench_dir; MQTT1883"
    fi
fi
if [[ -z "$client_note" ]]; then
    # The client has its own version, and for a broker that is not XMQ it is the only version the
    # client half of the record could honestly name: the run's --version is the broker's.
    client_version=$(xmq_scn --version 2>/dev/null | head -1 | awk 'NF {print $NF}')
    [[ -n "$client_version" ]] || client_version="$version"
    client_note="$(hostname -s), $bound_addresses bound source addresses, xmq_scn $client_version"
fi

cmd=("$SCRIPT_DIR/run_scenario_set.sh" "$set_file"
      --wait-for "$server:1883"
     --nic "$nic"
     --out "$out_dir"
     --record "$record"
     --version "$version"
     --broker "$broker"
     --server-note "$server_note"
      --client-note "$client_note")
if (( existing_broker )); then
    cmd+=(--allow-no-stats)
    if (( ssh_stats )); then
        cmd+=(--stats-host "$server" --stats-process "$stats_process")
    fi
else
    if [[ -n "$systemd_unit" ]]; then
        restart_cmd="ssh -o BatchMode=yes $server sudo -n systemctl restart $systemd_unit"
        # The sampler reads /proc for the broker's CPU and RSS, and the default name is the XMQ
        # binary: without this a Mosquitto run records "no process named xmq_server" instead of the
        # figures the record exists to carry.
        if [[ -z "$stats_process" ]]; then
            case "$systemd_unit" in
                hivemq*) stats_process="java" ;;
                *)       stats_process="$systemd_unit" ;;
            esac
        fi
    else
        restart_cmd="ssh -o BatchMode=yes $server $remote_restart"
    fi
    cmd+=(--restart-cmd "$restart_cmd" --stats-host "$server")
    [[ -n "$stats_process" ]] && cmd+=(--stats-process "$stats_process")
fi
[[ -n "$setup_cmd" ]] && cmd+=(--setup-cmd "$setup_cmd")
for note in "${notes[@]+"${notes[@]}"}"; do cmd+=(--note "$note"); done
cmd+=(-- --skip-ip-setup --subnet "$subnet" --first "$first_octet" --count "$count"
      -h "$server" -u "$user" -P "$password")

echo "== run =="
echo "  version    : $version"
echo "  broker     : $broker"
if (( existing_broker )); then
    echo "  endpoint   : $server:1883 (already running)"
else
    if [[ -n "$systemd_unit" ]]; then
        echo "  unit       : $systemd_unit on $server"
    else
        echo "  profile    : $bench_dir on $server"
    fi
    echo "  restart    : $restart_cmd"
fi
echo "  set        : $set_file"
echo "  logs       : $out_dir"
echo "  record     : $record"

if (( dry_run )); then
    echo "== dry run, not starting =="
    printf '  %q ' "${cmd[@]:0:${#cmd[@]}-1}" '<redacted>'
    echo
    exit 0
fi

started=$(date +%s)
"${cmd[@]}"
status=$?
elapsed=$(( $(date +%s) - started ))

if (( status != 0 )); then
    echo "stand_run: the set failed after $((elapsed / 60))m$((elapsed % 60))s; logs are in $out_dir" >&2
    [[ -r "$record" ]] && tail -20 "$record" >&2
    exit "$status"
fi
[[ -r "$record" ]] || die "the set reported success but wrote no record at $record"

echo "== result ($((elapsed / 60))m$((elapsed % 60))s) =="
sed -n '/^Summary/,$p' "$record" | head -20
echo "  record: $record"

if (( file_results )); then
    "$SCRIPT_DIR/file_results.py" --env "$environment" --results-dir "$results_dir" "$record" || die "file_results.py refused the record"
fi
